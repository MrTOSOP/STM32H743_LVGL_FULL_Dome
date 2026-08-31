/**
 * @file lcd.c
 * @brief ST7789 + SPI5 + DMA1 Stream2 非阻塞显示驱动实现。
 *
 * @details
 * 运行期固定 SPI5 8位；阶段-17 由 CubeMX 配置 DMA FIFO + 32-位 TXDR 打包。驱动把一次整帧显示拆成多个 DMA 阶段：
 * 顺序依次为：CASET 命令 -> CASET 数据 -> RASET 命令 -> RASET 数据 -> RAMWR 命令 ->
 * 多个像素数据分块。整个事务期间 PH5/CS 保持低电平，最后一块像素完成后才释放。
 *
 * 原生/诊断关闭快速链式时，IRQ 回调只写 s_irq_event，LCD_Service() 在主循环中取走事件并启动下一阶段。
 * 阶段-15 起验证的 `SPI-FAST` 在当前生产环境 LVGL 移植层中由 `LVGL_Port_Init()` 自动启用：只在 HAL 已完成
 * EOT、SPI 句柄已恢复就绪后，在回调中启动下一笔已经描述好的短 DMA 阶段；不做缓存维护、渲染、分配
 * 或 HAL re-初始化。普通业务页面不需要、也不应手工切换该策略；设置接口仅保留给内部诊断/基准测试。
 */

/**
 * @section lcd_c_reading_guide 维护者阅读 lcd.c 的推荐顺序
 *
 * 1. 先看 `s_frame_buffers[] / s_dma_busy / s_active_frame_index / s_dma_phase`：理解所有权状态；
 * 2. 看 `LCD_TryPresentFrameBuffer()` 与 `LCD_TryPresentRGB565FrameDma2D()`：前者提交 CPU 已写好的
 *    线序-顺序帧缓冲，后者先由 DMA2D 生成线序-顺序帧缓冲，再交给同一 SPI 状态机；
 * 3. 看 `lcd_start_current_phase()` 与 `lcd_advance_phase_after_completion()`：理解完整 DMA 事务；
 * 4. 看 `LCD_Service()` 与 `HAL_SPI_TxCpltCallback()`：默认由前者推进；阶段-15 快速模式由 EOT 回调
 *    直接续接下一 DMA 阶段，目的是消除 LVGL 处理函数阻塞造成的 SPI 空洞；
 * 5. 最后看 `LCD_Frame*`：这些只是 CPU帧缓冲软件绘图，不应反向耦合 DMA 状态机。
 *
 * 若修改驱动，优先保证“提交成功后帧缓冲内容不可再变”和“ISR 不运行复杂 HAL 状态机”这两个合同。
 */

/**
 * @section lcd_internal_contract LCD 内部状态机合同
 *
 * 默认发送遵循“IRQ 只报事件，主循环推进状态”的原则。阶段-15 快速模式是受控例外：H7 HAL 在
 * EOT 路径关闭上一传输、恢复 `HAL_SPI_STATE_READY` 后才调用用户发送完成回调，因此回调只做
 * 有界阶段状态维护 + `HAL_SPI_Transmit_DMA()` 续传；任何错误仍只发布错误给主循环统一中止。
 *
 * 帧缓冲内部像素采用“预先进行字节交换后的 RGB565 线序”。SPI5 的帧尺寸固定为 8 位；
 * 阶段-17 即使让 DMA 以 32-位访问写 TXDR，H7 SPI 打包仍按内存低地址到高地址依次形成 4 个
 * 8-位帧，因此预交换后的字节序不变，每个像素在 DMA 分块发送前无需再次转换。所有
 * CPU 绘图接口都通过 lcd_wire565()/lcd_unwire565() 隐藏这个细节，业务层不要直接假设
 * 帧缓冲中 uint16_t 的内存字节序等于逻辑 RGB565。
 *
 * 事务生命周期：
 *   占用帧缓冲 -> 建立 SPI DMA 可见性 -> CS 拉低 -> CASET 命令/数据 -> RASET 命令/数据
 *   -> RAMWR 命令 -> 多个像素分块 -> CS 拉高 -> 释放帧缓冲。
 * CPU 绘制路径在提交时执行整帧 D-缓存清理；DMA2D 桥接路径则在转换完成后已经让目标 RAM
 * 成为权威副本，因此只做必要的 barrier，不重复扫描整帧缓存。
 * 只有完整事务成功结束后才增加“已显示帧”计数；错误或超时会终止事务并释放
 * 所有权，避免某块缓冲永久卡死。
 *
 * 抗锯齿线只改变 CPU 写帧缓冲的方式，不改变 SPI/DMA 协议。16.16 定点计算
 * 使用乘法构造定点值而不是对负整数左移，避免 C 语言未定义行为；最终每个像素仍经过边界
 * 裁剪，因此部分位于屏外的曲线不会越界写帧缓冲。
 */

#define LCD_INTERNAL_DIAGNOSTICS 1
#include "lcd.h"
#undef LCD_INTERNAL_DIAGNOSTICS

#include "bsp_memory.h"
#include "board_assets.h"
#include "main.h"
#include "spi.h"
#include "stm32h7xx_hal.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ============================================================================
 * ST7789 显示控制器 / SPI5 总线 / DMA1 Stream2 运行期固定组合
 * ============================================================================
 * 运行期传输固定使用一套硬件配置：
 *   SPI5 主机、单线发送、8 位数据、软件 NSS、80 Mbit/s（板级长期稳定验证的超频合同）；
 *   DMA 内存端与 SPI TXDR 端都由 .ioc 配成 32-位访问；SPI DSIZE 仍为 8-位，因此 H7 SPI 会把一次
 *   32-位 TXDR DMA write 自动打包成 4 个 8-位帧。DMA FIFO + INC4 让 SDRAM 以更粗粒度预取。
 *
 * PH5 作为普通 GPIO 控制 LCD_CS。一次完整的 CASET -> RASET -> RAMWR -> 像素事务期间 CS 始终保持有效。
 * 原生/诊断关闭快速链式时，IRQ 回调只发布“完成/错误”事件，真正推进 DMA 状态机的是主循环中的 `LCD_Service()`；
 * 生产环境 LVGL 移植层默认启用阶段-15 起验证的 SPI-FAST，仅在 HAL EOT 已收尾后链式启动下一笔既定 DMA 阶段，
 * 仍禁止在中断上下文调用 `HAL_SPI_Init()`/`HAL_DMA_Init()` 等复杂初始化流程。
 * ========================================================================== */
#define LCD_SPI_HANDLE              hspi5
#define LCD_DMA_TIMEOUT_MS          250U
#define LCD_DMA2D_TIMEOUT_MS         20U
#define LCD_RETRY_BASE_MS             2U
#define LCD_RETRY_MAX_MS            128U
#define LCD_DMA_MAX_BYTES           65504U /* 在不超过 UINT16_MAX 的前提下取 32 字节对齐的最大 DMA 分块长度。 */
#define LCD_FRAME_BYTES             (LCD_PIXELS * 2UL)
#define LCD_INIT_MAX_DATA_BYTES     16U /* ST7789 初始化阶段单条寄存器有效载荷的最大长度；用于构造自然对齐的栈暂存区，安全配合 HAL 的打包轮询写法。 */

/* 阶段-17 不在 LCD BSP 复制/修复 CubeMX 时钟与 DMA 固定配置。权威硬件值只来自 .ioc；
 * BSP 仅在运行期读取 RCC/SPI/DMA 真值并输出诊断，发现漂移时由生成/Rebuild 链修正。 */

MEM_STATIC_ASSERT(LCD_DMA_MAX_BYTES <= UINT16_MAX, lcd_dma_chunk_fits_hal_size);
MEM_STATIC_ASSERT((LCD_DMA_MAX_BYTES % MEM_CACHE_LINE_SIZE) == 0U, lcd_dma_chunk_cacheline_aligned);
MEM_STATIC_ASSERT((LCD_DMA_MAX_BYTES % 16U) == 0U, lcd_dma_chunk_inc4_word_burst_aligned);
MEM_STATIC_ASSERT((LCD_FRAME_BYTES % 16U) == 0U, lcd_frame_inc4_word_burst_aligned);
MEM_STATIC_ASSERT((LCD_FRAME_BYTES % MEM_CACHE_LINE_SIZE) == 0U, lcd_frame_cacheline_multiple);
MEM_STATIC_ASSERT((LCD_WIDTH % 2U) == 0U, lcd_dma2d_byte_swap_requires_even_pixels_per_line);
MEM_STATIC_ASSERT((LCD_FRAME_BYTES * 2UL) <= MEM_SDRAM_CACHED_SIZE, lcd_double_framebuffer_fits_cached_sdram);

#define LCD_CS_LOW()        HAL_GPIO_WritePin(LCD_CS_GPIO_Port, LCD_CS_Pin, GPIO_PIN_RESET)
#define LCD_CS_HIGH()       HAL_GPIO_WritePin(LCD_CS_GPIO_Port, LCD_CS_Pin, GPIO_PIN_SET)
#define LCD_DC_COMMAND()    HAL_GPIO_WritePin(LCD_DC_GPIO_Port, LCD_DC_Pin, GPIO_PIN_RESET)
#define LCD_DC_DATA()       HAL_GPIO_WritePin(LCD_DC_GPIO_Port, LCD_DC_Pin, GPIO_PIN_SET)
#define LCD_BACKLIGHT_OFF() HAL_GPIO_WritePin(LCD_BL_GPIO_Port, LCD_BL_Pin, GPIO_PIN_RESET)
#define LCD_BACKLIGHT_ON()  HAL_GPIO_WritePin(LCD_BL_GPIO_Port, LCD_BL_Pin, GPIO_PIN_SET)

/* MADCTL 中 MY/MX 控制显存地址递增方向，ML/MH 控制面板从 GRAM 读取并刷新的物理扫描方向。
 * ST7789 故意把这两类控制分开，因此只改变 ML/MH 可以反转面板刷新遍历方向，而不会改变帧缓冲
 * 到 GRAM 的地址映射和最终画面旋转/镜像关系。 */
#define LCD_MADCTL_MY       0x80U
#define LCD_MADCTL_MX       0x40U
#define LCD_MADCTL_ML       0x10U
#define LCD_MADCTL_MH       0x04U

typedef enum {
    LCD_DMA_PHASE_IDLE = 0,
    LCD_DMA_PHASE_CASET_COMMAND,
    LCD_DMA_PHASE_CASET_DATA,
    LCD_DMA_PHASE_RASET_COMMAND,
    LCD_DMA_PHASE_RASET_DATA,
    LCD_DMA_PHASE_RAMWR_COMMAND,
    LCD_DMA_PHASE_PIXELS
} LCD_DmaPhase;

typedef enum {
    LCD_IRQ_EVENT_NONE = 0,
    LCD_IRQ_EVENT_DONE,
    LCD_IRQ_EVENT_ERROR
} LCD_IrqEvent;

/*帧缓冲内部保存的是已经转换成 SPI 线上字节顺序的 RGB565。所有绘图辅助函数接收普通逻辑
 * RGB565，并在写入内存时完成高低字节交换。Cortex-M7 为小端；阶段-17 的 32-位 DMA/TXDR 打包
 * 会按字内 byte0..byte3 的顺序形成四个 8-位 SPI 帧，所以内存低地址仍先上 MOSI，恰好保持
 * ST7789 所需的 RGB565 高字节优先线序。 */

static uint16_t s_frame_buffers[2][LCD_PIXELS] MEM_SDRAM_CACHED; /**< LCD BSP 唯一拥有的两块整屏内部帧缓冲；CPU 绘图接口把逻辑 RGB565 写成 ST7789 线序格式，生产环境线序流水线也复用这两块作 ping-pong。 */

/* 阶段-17 的 SPI TX DMA 使用 32-位 TXDR 访问和内存 INC4 突发。即使 ST7789 命令在线路上只有 1 字节，
 * DMA 仍从字-对齐源地址发起；一次完整内存突发为 4 字 = 16 字节。
 * 因此命令/窗口阶段必须使用真实存在、16-字节对齐且容量足够的底层存储块，不能侥幸依赖相邻 C 对象补足突发读取范围。
 * SPI `TSIZE` 仍只决定真正在线路上发送的字节数，不会因为底层存储块更大而多发数据。 */
#define LCD_DMA_PHASE_SOURCE_ALIGN   16U
#define LCD_DMA_WINDOW_X_OFFSET      0U
#define LCD_DMA_WINDOW_Y_OFFSET      16U
static uint8_t s_dma_command[16] MEM_SDRAM_NOCACHE; /**< ST7789 单字节命令阶段的 16-字节对齐 NC 底层存储块；实际线序长度由 SPI TSIZE 限制，额外容量只用于满足 WORD×INC4 DMA 物理读取合同。 */
static uint8_t s_dma_window[32] MEM_SDRAM_NOCACHE; /**< CASET/RASET 窗口参数阶段的 NC 底层存储块；容量/对齐覆盖 DMA 突发读取，不依赖相邻 C 对象。 */

MEM_STATIC_ASSERT(sizeof(s_dma_command) >= LCD_DMA_PHASE_SOURCE_ALIGN, lcd_dma_command_burst_backing);
MEM_STATIC_ASSERT((LCD_DMA_WINDOW_X_OFFSET % LCD_DMA_PHASE_SOURCE_ALIGN) == 0U, lcd_dma_window_x_burst_aligned);
MEM_STATIC_ASSERT((LCD_DMA_WINDOW_Y_OFFSET % LCD_DMA_PHASE_SOURCE_ALIGN) == 0U, lcd_dma_window_y_burst_aligned);
MEM_STATIC_ASSERT(sizeof(s_dma_window) >= (LCD_DMA_WINDOW_Y_OFFSET + LCD_DMA_PHASE_SOURCE_ALIGN), lcd_dma_window_burst_backing);

static volatile uint8_t s_dma_busy; /**< LCD SPI 事务所有权总开关；1 表示某帧从 CASET 到最终像素 EOT 的完整事务仍由 LCD 驱动持有。 */

static volatile uint8_t s_active_frame_index; /**< 当前 SPI 事务正在发送的内部帧缓冲编号 0/1；只有 `s_dma_busy=1` 时才有意义。 */

/* 阶段-14 单深度生产者/消费者队列：SPI5 占用一块内部线序帧缓冲发送时，DMA2D 可以并行准备另一块。
 * 一旦第二块帧缓冲被发布为已排队，在当前 SPI 事务完成并接管它之前，任何 CPU/DMA2D 路径都不得再修改其像素。 */
static volatile uint8_t s_queued_frame_valid; /**< 单深度线序流水线是否已有一帧排队；发布后已排队帧缓冲必须保持不可变，直到被启动或因错误丢弃。 */
static volatile uint8_t s_queued_frame_index; /**< 当前已排队内部帧缓冲编号 0/1；仅当 `s_queued_frame_valid=1` 时有效。 */
static volatile uint32_t s_wire_pipeline_queued_starts; /**< 累计有多少已排队帧在上一帧完成后被真正启动；用于证明生产者/消费者交接正常发生。 */
static volatile uint32_t s_wire_pipeline_queue_full; /**< 累计因单深度队列已占用而拒绝下一帧的次数；数值过高通常意味着生产者速度长期高于 SPI 消费者。 */
static volatile uint32_t s_wire_pipeline_drops; /**< 累计因活动事务 fault/中止等原因丢弃已准备已排队帧的次数。 */


/* 阶段-15 起验证的 SPI-FAST 状态机（生产环境 LVGL 移植层会自动启用）：HAL 报告 EOT 且 SPI 句柄已恢复就绪后，
 * 回调立即启动下一笔“已经描述好、无需复杂计算”的 DMA 阶段，从而消除 5 个短 ST7789 控制阶段与 3 个整帧像素数据块之间
 * 原本可能出现的毫秒级协作式主循环空洞。 */
static volatile uint8_t s_fast_spi_chain_enabled; /**< SPI-FAST EOT 阶段链式衔接开关；生产环境由 LVGL 移植层自动启用，普通业务禁止手工切换。 */
static volatile uint8_t s_fast_spi_frame_active; /**< 当前活动帧是否属于一个完整的 SPI-FAST 时序样本；窗口中途启用/复位统计时会刻意清零以排除半帧。 */
static volatile uint32_t s_fast_spi_phase_chains; /**< SPI EOT 回调内直接链式启动下一 DMA 阶段的累计次数。 */
static volatile uint32_t s_fast_spi_frames_completed; /**< SPI-FAST 模式下完整到达最终像素 EOT 的帧数。 */
static volatile uint32_t s_fast_spi_queued_handoffs; /**< 最终 EOT ISR 直接从活动帧缓冲交接到已排队帧缓冲的累计次数。 */
static volatile uint32_t s_fast_spi_errors; /**< SPI-FAST 路径观察到并发布的错误次数；独立于 HAL SPI/DMA 原始 ErrorCode 统计。 */
static volatile uint32_t s_fast_spi_frame_started_cycles; /**< 当前参与时序的帧起始 DWT CYCCNT；在取得 SPI 所有权时记录。 */
static volatile uint64_t s_fast_spi_frame_cycles_total; /**< 所有完整 SPI-FAST 帧从启动到最终 EOT 的 DWT 周期总和。 */
static volatile uint32_t s_fast_spi_frame_cycles_max; /**< 观察到的单帧 SPI 事务最大 DWT 周期。 */
static volatile uint32_t s_fast_spi_phase_started_cycles; /**< 当前命令/像素阶段启动时的 DWT CYCCNT，用于拆分控制阶段和像素阶段。 */
/* 每帧私有暂存统计只有在“同一帧”真正到达最终 EOT 时才提交到公开累计值。
 * 这样基准测试窗口开始前已在飞行、或窗口结束时尚未完成的半帧，不会污染命令/像素周期拆分。 */
static volatile uint32_t s_fast_spi_frame_command_cycles; /**< 当前尚未提交帧内累计的命令/窗口阶段周期；只有最终 EOT 成功后才并入公开总计。 */
static volatile uint32_t s_fast_spi_frame_pixel_cycles; /**< 当前尚未提交帧内累计的像素数据块周期。 */
static volatile uint32_t s_fast_spi_frame_command_phases; /**< 当前帧已完成的控制阶段数，用于检查 CASET/RASET/RAMWR 时序是否完整。 */
static volatile uint32_t s_fast_spi_frame_pixel_chunks; /**< 当前帧已完成的像素 DMA 数据块数；整屏当前应符合固定分块策略。 */
static volatile uint64_t s_fast_spi_command_cycles_total; /**< 所有完整时序帧的命令/窗口阶段 DWT 周期总和。 */
static volatile uint64_t s_fast_spi_pixel_cycles_total; /**< 所有完整时序帧的像素 DMA 数据块 DWT 周期总和。 */
static volatile uint32_t s_fast_spi_command_phases_completed; /**< 已经提交到公开统计的命令/窗口阶段总数。 */
static volatile uint32_t s_fast_spi_pixel_chunks_completed; /**< 已经提交到公开统计的像素数据块总数。 */

/* 阶段-17: 真实 SPI45 时钟与 HAL 错误码。固定硬件配置只由 .ioc 生成，BSP 只读。 */
static volatile uint32_t s_spi_kernel_hz; /**< 运行时只读得到的 SPI45 内核时钟，单位 Hz；用于验证 `.ioc` 当前是否仍为 160 MHz 合同。 */
static volatile uint32_t s_spi_baud_hz; /**< 按内核/prescaler 计算的 SPI5 实际 SCK，单位 Hz；生产环境期望 80 MHz。 */
static volatile uint32_t s_spi_hal_error_count; /**< HAL SPI 错误回调累计次数。 */
static volatile uint32_t s_spi_hal_error_last; /**< 最近一次 HAL SPI `ErrorCode` 原始快照，便于故障后追溯。 */
static volatile uint32_t s_spi_dma_error_count; /**< SPI5 TX DMA 原始 ErrorCode 非零的累计次数。 */
static volatile uint32_t s_spi_dma_error_last; /**< 最近一次 SPI5 TX DMA `ErrorCode` 原始快照。 */

static volatile LCD_DmaPhase s_dma_phase; /**< 当前完整 ST7789 事务所处 DMA 阶段；从 CASET_CMD 依次推进到像素，空闲表示无事务。 */

static volatile LCD_IrqEvent s_irq_event; /**< 原生协作式路径使用的单槽 IRQ 事件邮箱；ISR 只发布 DONE/错误，主循环 `LCD_Service()` 负责消费并推进。 */
/* 除单槽 DONE/错误事件邮箱外，错误回调还设置一个独立的持续错误锁存。主循环允许取走并清空
 * `s_irq_event`，但绝不能因此抹掉“同一事务中已经发生过 SPI/DMA 错误”这一事实，否则 DONE 与错误
 * 交错到达时可能把损坏帧误计为成功显示。 */

static volatile uint8_t s_irq_error_latched; /**< SPI-FAST ISR 中观察到迟到/嵌套错误时的粘滞锁存位；主循环中止前禁止把事务当成功释放。 */

static volatile uint32_t s_phase_started_ms; /**< 当前 DMA 阶段启动 HAL tick，单位 ms；主循环超时检测使用无符号时间差。 */

static volatile uint32_t s_dma_offset_bytes; /**< 当前整帧像素有效载荷已经启动/完成到的字节偏移；只在像素阶段中推进。 */

static volatile uint32_t s_dma_remaining_bytes; /**< 当前整帧尚未发送的像素有效载荷字节数。 */

static volatile uint16_t s_dma_chunk_bytes; /**< 本次正在飞行的像素 DMA 数据块字节数；完成回调后用它推进偏移/remaining。 */

static const uint8_t *s_active_pixel_bytes; /**< 当前 SPI 像素阶段的只读源首地址；可以指向内部线序帧缓冲，也可以是经公开直接 API 验证的外部线序帧。事务存续期间调用者不得修改该区域。 */

static volatile LCD_Error s_last_error; /**< 最近一次 LCD 驱动错误枚举；成功事务不主动清除历史错误证据。 */

static volatile uint32_t s_error_count; /**< LCD 驱动累计错误次数；超时/HAL/DMA/参数合同失败都会增加。 */

static volatile uint32_t s_presented_frames; /**< 只有完整 ST7789 事务成功到达最终像素 EOT 后才增加的已呈现帧计数。 */

/* 运行期 SPI/DMA 失败由协作式应用层负责后续重试。重复失败必须做退避限速，避免卡死的 HAL/SPI
 * 外设把超级循环变成持续中止/开始风暴；下面这些重试字段只在主循环上下文读写。 */

static uint8_t s_retry_deferred; /**< 错误恢复后是否正在退避等待下一次允许重试；正常快路径始终为 0。 */

static uint32_t s_retry_not_before_ms; /**< 下一次允许重试 SPI 事务的最早 HAL tick，单位 ms。 */

static uint32_t s_retry_delay_ms; /**< 当前指数/有界退避延迟，单位 ms；连续失败时增长，成功后恢复基础值。 */

static uint8_t s_initialized; /**< ST7789 面板初始化和 LCD BSP 软件状态是否成功建立；运行期提交 API 以它为前置条件。 */

static uint8_t s_backlight_waiting_for_first_frame; /**< 初始化后是否等待第一帧真正显示成功再点亮背光，避免上电短暂显示未初始化显存。 */

static uint16_t s_x_offset; /**< 当前面板配置在 ST7789 GRAM 中的 X 起始偏移，单位像素。 */

static uint16_t s_y_offset; /**< 当前面板配置在 ST7789 GRAM 中的 Y 起始偏移，单位像素。 */

/* 完整 95×12 ASCII 字模已迁移到板载 W25Q64。启动时 BoardAssets_Init() 会把它校验后
 * 读入 1140B AXI SRAM 缓存；本文件只通过 BoardAssets_GetFont6x12Glyph() 取得只读行位图。 */

/**
 * @brief 保存 PRIMASK 并短暂屏蔽中断，保护几个由主循环和 SPI 回调共享的轻量状态。
 * @note 临界区只包围标志/计数读写，不把 HAL DMA 启动或帧缓冲大操作放进去。
 */
static uint32_t lcd_enter_critical(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    __DMB();
    return primask;
}

/**
 * @brief 恢复 lcd_enter_critical() 保存的 PRIMASK，并用 DMB 保证共享状态发布顺序。
 * @details 不能简单调用 `__enable_irq()`：如果调用者原本就在更外层临界区，本辅助函数必须保持
 * 原来的 IRQ-disabled 状态，否则会意外破坏上层原子性。

 * @param primask `lcd_enter_critical()` 保存的原始 PRIMASK；bit0=1 时保持 IRQ 禁止。
 */
static void lcd_exit_critical(uint32_t primask)
{
    __DMB();
    if ((primask & 1U) == 0U) __enable_irq();
}

/**
 * @brief 把逻辑 RGB565 做字节交换后存入帧缓冲。
 * @details M7 小端内存 + SPI 8位 DMA 会按低地址字节先发；提前交换后，线上仍是 ST7789
 * 要求的 RGB565 高字节在前。这样运行期无需切 SPI 到 16位。

 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 */
static uint16_t lcd_wire565(uint16_t color565)
{
    return (uint16_t)((color565 << 8U) | (color565 >> 8U));
}

/**
 * @brief 以标准 C alias-safe 方式写入两个连续 RGB565 像素。
 *
 * @details `frame` 的公开类型是 `uint16_t *`。即使地址满足 4 字节对齐，直接把它强转成
 *          `uint32_t *` 再解引用仍会违反 strict-aliasing；在高优化/LTO 下属于未定义行为。
 *          固定 4 字节 `memcpy` 既保留成对写的意图，又允许 ArmClang 将其内联成单次 32 位
 *          load/写入，同时对仅半字对齐的合法外部帧指针仍保持定义良好。
 * @param dst 目标缓冲区/目标地址；写入范围由其余长度、尺寸或步幅参数限制。
 * @param packed 已经按 ST7789 线序字节顺序打包的两个 RGB565 像素。
 */
static void lcd_store_pixel_pair(uint16_t *dst, uint32_t packed)
{
    memcpy(dst, &packed, sizeof(packed));
}

/**
 * @brief 在不产生非对齐宽访问的前提下复制一行线序 RGB565。
 * @details 源/目标都 4-字节对齐时，用定长 `memcpy` 取 2 像素并复用 pair-写入；编译器可把它
 *          内联成高效 32-位访问且运行时地址已经满足对齐。若两端无法同时对齐，则全程使用
 *          `uint16_t` 访问，避免 libc/编译器把半字对齐 FMC 地址扩大成非对齐字/dword 访问。
 * @pre `src` 与 `dst` 覆盖区间不得重叠；公开位块搬运入口会先检查这一条件。
 * @param dst 目标缓冲区/目标地址；写入范围由其余长度、尺寸或步幅参数限制。
 * @param src 源像素/源数据地址；函数只读借用。
 * @param pixels 目标预渲染像素缓冲首地址。
 */
static void lcd_copy_wire_row(uint16_t *dst, const uint16_t *src, uint32_t pixels)
{
    if (dst == NULL || src == NULL || pixels == 0U) return;

    /* 若两端同时位于 2 mod 4，先复制一个 halfword 后即可一起进入 4-字节对齐快路径。 */
    if ((((uintptr_t)dst & 3U) == 2U) && (((uintptr_t)src & 3U) == 2U)) {
        *dst++ = *src++;
        --pixels;
    }

    if ((((uintptr_t)dst | (uintptr_t)src) & 3U) == 0U) {
        while (pixels >= 2U) {
            /* 局部变量：`packed`：把两个已经字节序转换后的 RGB565 线序像素拼成一个 32 位字，供对齐写一次存入目标帧缓冲。 */
            uint32_t packed;
            memcpy(&packed, src, sizeof(packed));
            lcd_store_pixel_pair(dst, packed);
            src += 2;
            dst += 2;
            pixels -= 2U;
        }
    }

    while (pixels-- != 0U) *dst++ = *src++;
}

/**
 * @brief 把已经转换为 SPI 线序的 RGB565 像素写入帧缓冲。
 * @details 这是绘图层最底层的有界写操作：统一处理 NULL/坐标裁剪与二维->线性地址映射，避免每个
 * 高层图元重复实现边界判断。`wire565` 必须已经字节-交换，业务层不要直接调用本辅助函数。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x 目标 X 像素坐标；允许越界，底层会裁剪。
 * @param y 目标 Y 像素坐标；允许越界，底层会裁剪。
 * @param wire565 已转换为 SPI 内存线序的 RGB565 半字。
 */
static void lcd_store_wire_pixel(uint16_t *frame, int32_t x, int32_t y, uint16_t wire565)
{
    if (frame == NULL || x < 0 || y < 0 ||
        x >= (int32_t)LCD_WIDTH || y >= (int32_t)LCD_HEIGHT) return;
    frame[(uint32_t)y * LCD_WIDTH + (uint32_t)x] = wire565;
}

/** 把 HAL SPI prescaler 枚举转换成实际除数。未知值返回0，避免输出伪造 baud。 */
static uint32_t lcd_spi_prescaler_divisor(void)
{
    switch (LCD_SPI_HANDLE.Init.BaudRatePrescaler) {
        case SPI_BAUDRATEPRESCALER_2:   return 2U;
        case SPI_BAUDRATEPRESCALER_4:   return 4U;
        case SPI_BAUDRATEPRESCALER_8:   return 8U;
        case SPI_BAUDRATEPRESCALER_16:  return 16U;
        case SPI_BAUDRATEPRESCALER_32:  return 32U;
        case SPI_BAUDRATEPRESCALER_64:  return 64U;
        case SPI_BAUDRATEPRESCALER_128: return 128U;
        case SPI_BAUDRATEPRESCALER_256: return 256U;
        default: return 0U;
    }
}

/** 从 RCC 实际 mux/PLL 状态刷新 SPI45 内核与线速，不读取 .ioc 常量。 */
static void lcd_refresh_spi_clock_stats(void)
{
    /* 局部变量：`divisor`：当前 SPI 波特率预分频枚举换算出的整数分频因子。 */
    uint32_t divisor = lcd_spi_prescaler_divisor();
    /* 局部变量：`kernel`：SPI45 外设内核时钟实际频率，单位 Hz；用于计算有效 SPI SCK。 */
    uint32_t kernel = HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_SPI45);
    s_spi_kernel_hz = kernel;
    s_spi_baud_hz = (kernel != 0U && divisor != 0U) ? (kernel / divisor) : 0U;
}

/**
 * @brief 把 HAL DMA 内存端数据对齐枚举转换成每次传输对应的字节数。
 * @param alignment HAL DMA 的 MemoryDataAlignment 枚举值。
 * @return BYTE/HALFWORD/WORD 分别返回 1/2/4；未知枚举返回 0，供调用方判定配置非法。
 */
static uint32_t lcd_dma_mem_data_bytes(uint32_t alignment)
{
    if (alignment == DMA_MDATAALIGN_BYTE) return 1U;
    if (alignment == DMA_MDATAALIGN_HALFWORD) return 2U;
    if (alignment == DMA_MDATAALIGN_WORD) return 4U;
    return 0U;
}

/**
 * @brief 把 HAL DMA 外设侧数据宽度枚举转换为单个数据项占用的字节数。
 * @param alignment HAL DMA 外设侧数据宽度枚举值。
 * @return BYTE/HALFWORD/WORD 分别返回 1/2/4；未知枚举返回 0，供调用者执行安全拒绝。
 */
static uint32_t lcd_dma_periph_data_bytes(uint32_t alignment)
{
    if (alignment == DMA_PDATAALIGN_BYTE) return 1U;
    if (alignment == DMA_PDATAALIGN_HALFWORD) return 2U;
    if (alignment == DMA_PDATAALIGN_WORD) return 4U;
    return 0U;
}

/**
 * @brief 把 HAL DMA 内存侧突发枚举转换为实际每突发传输的数据项数量。
 * @param burst HAL DMA 突发配置枚举值。
 * @return DMA 内存侧一次突发包含的数据项数量：SINGLE/INC4/INC8/INC16 分别为 1/4/8/16；未知枚举返回 0。
 */
static uint32_t lcd_dma_mem_burst_len(uint32_t burst)
{
    if (burst == DMA_MBURST_SINGLE) return 1U;
    if (burst == DMA_MBURST_INC4) return 4U;
    if (burst == DMA_MBURST_INC8) return 8U;
    if (burst == DMA_MBURST_INC16) return 16U;
    return 0U;
}

/**
 * @brief 把 HAL DMA 外设侧突发枚举转换为实际每突发传输的数据项数量。
 * @param burst HAL DMA 突发配置枚举值。
 * @return DMA 外设侧一次突发包含的数据项数量：SINGLE/INC4/INC8/INC16 分别为 1/4/8/16；未知枚举返回 0。
 */
static uint32_t lcd_dma_periph_burst_len(uint32_t burst)
{
    if (burst == DMA_PBURST_SINGLE) return 1U;
    if (burst == DMA_PBURST_INC4) return 4U;
    if (burst == DMA_PBURST_INC8) return 8U;
    if (burst == DMA_PBURST_INC16) return 16U;
    return 0U;
}

/** 根据当前 CubeMX 生成的 MSIZE × MBURST 配置，计算 DMA 源地址必须满足的最小对齐字节数。 */
static uint32_t lcd_dma_source_alignment_bytes(void)
{
    /* 局部变量：`txdma`：SPI5 TX 所绑定的 DMA 句柄借用指针；配置真值来自 CubeMX 生成的 `hspi5.hdmatx`，本函数只读其对齐/FIFO/突发配置。 */
    DMA_HandleTypeDef *txdma = LCD_SPI_HANDLE.hdmatx;
    /* 局部变量：`mem_width`：DMA 内存侧单个数据项宽度或字节数，用于校验源地址对齐和传输计数。 */
    uint32_t mem_width;
    /* 局部变量：`mem_burst`：DMA 内存侧突发配置换算后的连续数据项数量，用于计算更严格的源地址对齐要求。 */
    uint32_t mem_burst;

    if (txdma == NULL) return 0U;
    mem_width = lcd_dma_mem_data_bytes(txdma->Init.MemDataAlignment);
    mem_burst = lcd_dma_mem_burst_len(txdma->Init.MemBurst);
    if (mem_width == 0U || mem_burst == 0U || mem_width > (UINT32_MAX / mem_burst)) return 0U;
    return mem_width * mem_burst;
}

/**
 * @brief 原子更新 LCD 最近错误与累计错误计数；LCD_ERROR_NONE 不计数。
 * @details 该函数只负责“记录”，不负责中止/reinit。这样错误统计与错误恢复路径解耦。
 * @param error 要记录/上报的 `LCD_Error` 枚举值。
 */
static void lcd_record_error(LCD_Error error)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    if (error == LCD_ERROR_NONE) return;
    primask = lcd_enter_critical();
    s_last_error = error;
    ++s_error_count;
    lcd_exit_critical(primask);
}

/**
 * @brief 把当前 LCD 事务的阶段/偏移/remaining/分块/事件恢复到空闲基线。
 * @details 这里只重置驱动私有软件上下文，不重新 HAL_SPI_Init()/HAL_DMA_Init()。运行期保持 SPI 8位、
 * DMA 打包/FIFO 等由 CubeMX 生成的硬件配置固定，是本驱动稳定性的核心约束之一。
 */
static void lcd_reset_dma_context(void)
{
    s_dma_phase = LCD_DMA_PHASE_IDLE;
    s_irq_event = LCD_IRQ_EVENT_NONE;
    s_irq_error_latched = 0U;
    s_dma_offset_bytes = 0U;
    s_dma_remaining_bytes = 0U;
    s_dma_chunk_bytes = 0U;
    s_active_pixel_bytes = NULL;
}

/**
 * @brief 原子获取 LCD 事务所有权。
 * @param frame_index LCD 内建双帧缓冲索引，仅允许 0/1；外部线序帧使用专用所有者标记。
 * @return 1=之前空闲，本帧已成为活动帧；0=已有帧正在发送。
 */
static uint8_t lcd_claim_frame(uint8_t frame_index)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = lcd_enter_critical();
    /* 局部变量：`accepted`：当前提交/认领请求是否被底层驱动接受的布尔结果。 */
    uint8_t accepted = 0U;
    if (!s_dma_busy) {
        /* 在取得新事务所有权的同一临界区内清理上一事务的事件邮箱和错误锁存。若极晚到达的旧回调
         * 在此之后才进入，它会看到忙=1 并被归入当前事务；最坏结果是安全中止新事务，而不会错误释放所有权。 */
        s_irq_event = LCD_IRQ_EVENT_NONE;
        s_irq_error_latched = 0U;
        s_dma_busy = 1U;
        s_active_frame_index = frame_index;
        accepted = 1U;
    }
    lcd_exit_critical(primask);
    return accepted;
}

/** 当前活动事务 fault/中止后，丢弃已经准备好但尚未启动的阶段-14 已排队帧，并释放其帧缓冲所有权。 */
static void lcd_drop_queued_frame(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = lcd_enter_critical();
    if (s_queued_frame_valid) {
        s_queued_frame_valid = 0U;
        s_queued_frame_index = 0xFFU;
        ++s_wire_pipeline_drops;
    }
    lcd_exit_critical(primask);
}

/**
 * @brief 判断 32 位 HAL Tick 截止时间是否已经到达。
 * @details 只使用无符号减法的模 2^32 语义：当 `now-deadline` 落在前半个序列空间时，
 *          `now` 位于截止点之后（或恰好等于截止点）。所有 LCD 退避窗口远小于 2^31 ms，
 *          因而跨越 HAL Tick 回绕时仍能得到稳定结果，也避免 uint32_t 到 int32_t 的实现定义转换。
 * @param now 当前毫秒 Tick 快照。
 * @param deadline 先前保存的毫秒截止 Tick；通过无符号半空间比较处理回绕。
 */
static uint8_t lcd_tick_reached(uint32_t now, uint32_t deadline)
{
    return ((uint32_t)(now - deadline) < 0x80000000UL) ? 1U : 0U;
}

/** Tick 回绕安全的重试截止时刻判断；所有重试窗口都远小于 2^31 ms。 */
static uint8_t lcd_retry_ready(void)
{
    if (s_retry_deferred == 0U) return 1U;
    if (lcd_tick_reached(HAL_GetTick(), s_retry_not_before_ms) == 0U) return 0U;
    s_retry_deferred = 0U;
    return 1U;
}

/**
 * @brief 在 LCD 事务被真实成功推进后重置 DMA 启动重试退避状态。
 * @details 清延后/截止时刻，并把下一次失败的退避恢复到 `LCD_RETRY_BASE_MS`；不要在单纯“准备重试”时调用，否则持续故障会退化成忙循环。
 */
static void lcd_reset_retry_backoff(void)
{
    s_retry_deferred = 0U;
    s_retry_not_before_ms = 0U;
    s_retry_delay_ms = LCD_RETRY_BASE_MS;
}

/**
 * @brief 为下一次 LCD DMA 阶段启动失败安排有上限的指数退避。
 * @details 当前延迟先夹到基线..最大，再计算绝对截止时刻；下一档最多翻倍到最大，避免 HAL 持续忙/错误时超级循环高频重试占满 CPU。
 */
static void lcd_schedule_retry_backoff(void)
{
    /* 局部变量：`delay`：当前错误恢复/重试使用的退避延时，单位毫秒；通常会按上限指数增加。 */
    uint32_t delay = s_retry_delay_ms;
    if (delay < LCD_RETRY_BASE_MS) delay = LCD_RETRY_BASE_MS;
    if (delay > LCD_RETRY_MAX_MS) delay = LCD_RETRY_MAX_MS;
    s_retry_not_before_ms = HAL_GetTick() + delay;
    s_retry_deferred = 1U;
    s_retry_delay_ms = (delay >= (LCD_RETRY_MAX_MS / 2U)) ?
                       LCD_RETRY_MAX_MS : (delay * 2U);
}

/**
 * @brief 终止本阶段由 LCD BSP 拥有的 DMA2D 事务，并确认外设不再访问源/目标内存。
 * @details 正常错误恢复先请求 DMA2D ABORT 并等待启动清零；若硬件没有在短超时内停机，
 * 直接对 DMA2D IP 做 RCC 复位。调用者只有在本函数返回后才允许释放 LVGL 源绘制缓冲，
 * 因此这里宁可复位 DMA2D，也不能把仍在 AXI/FMC 上取数的 master 留在后台。
 *
 * RCC 复位不改变本工程的 CubeMX 所有权：时钟/MSP/启动初始化仍由生成的 MX_DMA2D_Init()
 * 建立；本阶段每次传输都会完整重写所需传输 registers，所以故障后的下一次提交可以重新开始。
 */
static void lcd_dma2d_abort_transfer(void)
{
    const uint32_t all_flags = DMA2D_FLAG_CE | DMA2D_FLAG_CTC | DMA2D_FLAG_CAE |
                               DMA2D_FLAG_TW | DMA2D_FLAG_TC | DMA2D_FLAG_TE;
    /* 局部变量：`abort_started_ms`：时间量，单位毫秒；只在 `lcd_dma2d_abort_transfer()` 本次调用内作为快照/计算中间值。 */
    uint32_t abort_started_ms = HAL_GetTick();

    if ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        MODIFY_REG(DMA2D->CR, DMA2D_CR_ABORT | DMA2D_CR_START, DMA2D_CR_ABORT);
        __DSB();

        while ((DMA2D->CR & DMA2D_CR_START) != 0U) {
            if ((HAL_GetTick() - abort_started_ms) > LCD_DMA2D_TIMEOUT_MS) {
                /* 最后一层安全阀：确保 DMA2D AXI master 已真正停止，再把源缓冲区还给 LVGL。 */
                __HAL_RCC_DMA2D_FORCE_RESET();
                __DSB();
                __HAL_RCC_DMA2D_RELEASE_RESET();
                __DSB();
                break;
            }
        }
    }

    DMA2D->IFCR = all_flags;
}

/**
 * @brief 同步执行一次“标准 RGB565 -> ST7789 线序 RGB565”的整屏 DMA2D 转换。
 * @param src_rgb565 CPU/LVGL 已绘制完成的标准 RGB565 源帧。
 * @param dst_wire LCD BSP 空闲的内部线序帧缓冲。
 * @return 1=完整整屏转换与缓存所有权交接成功；0=参数、总线、时钟、DMA2D 或超时错误。
 *
 * @details
 * H743 的 DMA2D 输出 PFC 支持 two-by-two 字节 swap。本项目宽度固定为 240（偶数），源/目标整帧
 * 又都按 32-字节缓存行对齐，因此可以在不增加临时缓冲的情况下把小端标准 RGB565：
 * `00 F8`(逻辑红色 0xF800) 转成 ST7789 SPI 需要的 `F8 00`。
 *
 * 缓存顺序必须保持：
 * 1. 清理源：保证 DMA2D 读到 CPU/LVGL 最新像素；
 * 2. 清理+Invalidate 目标：清掉上一次 CPU 可能留下的脏/stale 行，再把写所有权交给 DMA2D；
 * 3. DMA2D 完成后 Invalidate 目标：禁止 CPU 后续命中旧缓存行；
 * 4. `lcd_try_present_internal_frame(..., 0, 0)` 再把同一目标以只读方式交给 SPI5 DMA。
 *
 * 当前阶段不使用 DMA2D IRQ；整屏转换很短，采用带 20ms 故障上限的轮询。阶段-2 允许
 * LVGL 原生绘制单元与 LCD BSP **分时共享** DMA2D：LVGL 渲染必须在进入刷新提交前完成全部绘制任务，
 * 随后才轮到本函数做整屏线序桥接。因此这里若发现启动仍置位，仍视为阶段互斥合同被破坏，
 * 不会静默等待另一个 DMA2D 使用者。
 */
static uint8_t lcd_dma2d_rgb565_to_wire(const uint16_t *src_rgb565, uint16_t *dst_wire)
{
    const uint32_t all_flags = DMA2D_FLAG_CE | DMA2D_FLAG_CTC | DMA2D_FLAG_CAE |
                               DMA2D_FLAG_TW | DMA2D_FLAG_TC | DMA2D_FLAG_TE;
    /* 局部变量：`error_flags`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    const uint32_t error_flags = DMA2D_FLAG_CE | DMA2D_FLAG_CAE | DMA2D_FLAG_TE;
    /* 局部变量：`started_ms`：时间量，单位毫秒；只在 `lcd_dma2d_rgb565_to_wire()` 本次调用内作为快照/计算中间值。 */
    uint32_t started_ms;
    /* 局部变量：`isr`：硬件中断状态寄存器的一次快照；先读取再按该快照判断完成/错误标志，避免多次读取时状态变化。 */
    uint32_t isr;

    if (src_rgb565 == NULL || dst_wire == NULL ||
        !BSP_Memory_DMA2DCanAccess(src_rgb565, LCD_FRAME_BYTES) ||
        !BSP_Memory_DMA2DCanAccess(dst_wire, LCD_FRAME_BYTES) ||
        !BSP_Memory_IsCacheLineAligned(src_rgb565, LCD_FRAME_BYTES) ||
        !BSP_Memory_IsCacheLineAligned(dst_wire, LCD_FRAME_BYTES) ||
        __HAL_RCC_DMA2D_IS_CLK_ENABLED() == 0U) {
        lcd_record_error(LCD_ERROR_DMA2D);
        return 0U;
    }

    if ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        lcd_record_error(LCD_ERROR_DMA2D);
        return 0U;
    }

    BSP_Memory_PrepareDmaTx(src_rgb565, LCD_FRAME_BYTES);
    BSP_Memory_CleanInvalidate(dst_wire, LCD_FRAME_BYTES);

    /* 完整覆盖本阶段使用的 DMA2D 传输 registers；CubeMX 仍负责外设时钟/MSP/启动初始化。 */
    DMA2D->CR = DMA2D_M2M_PFC;
    DMA2D->FGMAR = (uint32_t)(uintptr_t)src_rgb565;
    DMA2D->FGOR = 0U;
    DMA2D->FGPFCCR = DMA2D_INPUT_RGB565;
    DMA2D->OMAR = (uint32_t)(uintptr_t)dst_wire;
    DMA2D->OOR = 0U;
    DMA2D->OPFCCR = DMA2D_OUTPUT_RGB565 | DMA2D_BYTES_SWAP;
    DMA2D->NLR = ((uint32_t)LCD_WIDTH << DMA2D_NLR_PL_Pos) |
                 ((uint32_t)LCD_HEIGHT << DMA2D_NLR_NL_Pos);
    DMA2D->IFCR = all_flags;

    __DSB();
    DMA2D->CR = DMA2D_M2M_PFC | DMA2D_CR_START;
    started_ms = HAL_GetTick();

    while ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        isr = DMA2D->ISR;
        if ((isr & error_flags) != 0U) {
            lcd_dma2d_abort_transfer();
            lcd_record_error(LCD_ERROR_DMA2D);
            return 0U;
        }
        if ((HAL_GetTick() - started_ms) > LCD_DMA2D_TIMEOUT_MS) {
            lcd_dma2d_abort_transfer();
            lcd_record_error(LCD_ERROR_DMA2D);
            return 0U;
        }
    }

    isr = DMA2D->ISR;
    DMA2D->IFCR = all_flags;
    if ((isr & error_flags) != 0U || (isr & DMA2D_FLAG_TC) == 0U) {
        lcd_record_error(LCD_ERROR_DMA2D);
        return 0U;
    }

    if (!BSP_Memory_InvalidateDmaRx(dst_wire, LCD_FRAME_BYTES)) {
        lcd_record_error(LCD_ERROR_DMA2D);
        return 0U;
    }
    return 1U;
}

/**
 * @brief 启动阶段实测验证 H743 当前硅片/配置的 RGB565 输出字节交换是否符合 ST7789 线序合同。
 * @return 1=DMA2D 对多个非对称测试像素产生了与 `lcd_wire565()` 完全一致的内存结果；0=失败。
 *
 * @details HAL/RM 都暴露 DMA2D 输出 FIFO 的 two-by-two 字节 swap，但项目不能只凭“寄存器位存在”
 * 就假设当前 RGB565 路径一定得到目标线序。这里直接复用两块既有 LCD SDRAM 帧缓冲做一次
 * 整屏转换，并检查前四个特征像素。验证发生在帧缓冲对外可见之前，随后 LCD_Init() 会把
 * 两块缓冲重新清屏，因此不增加任何测试缓冲区，也不占用用户预留的片内 SRAM。
 *
 * 这项自检同时能发现 CubeMX 生成后遗漏 `MX_DMA2D_Init()`、DMA2D 时钟未打开、缓存所有权
 * 失效或输出字节交换行为不符合预期。失败时 LCD 保持未初始化，避免带着错误颜色静默运行。
 */
static uint8_t lcd_dma2d_verify_rgb565_wire_conversion(void)
{
    /* 局部变量：`test_pixels`：用于启动自检的四个非字节对称 RGB565 特征像素；可同时检出红/绿/蓝及一般值的线序交换错误。 */
    static const uint16_t test_pixels[] = {0xF800U, 0x07E0U, 0x001FU, 0x1234U};
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    /* SDRAM 区域是 UNINIT：不能让自检为了覆盖整屏而读取未初始化旧内容。0x0000 的两个字节
     * 对 swap 对称，先把整帧建立成已知标准 RGB565，再覆盖四个能检出字节序错误的特征像素。 */
    memset(s_frame_buffers[0], 0, LCD_FRAME_BYTES);
    for (i = 0U; i < (uint32_t)(sizeof(test_pixels) / sizeof(test_pixels[0])); ++i)
        s_frame_buffers[0][i] = test_pixels[i];

    if (!lcd_dma2d_rgb565_to_wire(s_frame_buffers[0], s_frame_buffers[1])) return 0U;

    for (i = 0U; i < (uint32_t)(sizeof(test_pixels) / sizeof(test_pixels[0])); ++i) {
        if (s_frame_buffers[1][i] != lcd_wire565(test_pixels[i])) {
            lcd_record_error(LCD_ERROR_DMA2D);
            return 0U;
        }
    }
    return 1U;
}

/** 发布一个粘滞 SPI 事务错误，交由主循环统一恢复；本函数设计为可安全从 SPI/DMA IRQ 上下文调用。 */
static void lcd_publish_irq_error(void)
{
    s_irq_error_latched = 1U;
    __DMB();
    s_irq_event = LCD_IRQ_EVENT_ERROR;
    __DMB();
}

/**
 * @brief 原子取走并清空 ISR -> main 的 DONE/错误单槽邮箱。
 * @details HAL 回调只发布轻量事件，LCD_Service() 通过本函数消费一次。短 PRIMASK 临界区保证
 * “读取 + 清空”不可被同一 SPI IRQ 打断，从而避免同一事件重复处理或被覆盖。
 */
static LCD_IrqEvent lcd_take_irq_event(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = lcd_enter_critical();
    /* 局部变量：`event`：从 ISR 事件邮箱原子取出的事件快照；取出后事件邮箱清空，主循环独占处理该事件。 */
    LCD_IrqEvent event = s_irq_event;
    s_irq_event = LCD_IRQ_EVENT_NONE;
    lcd_exit_critical(primask);
    return event;
}

/**
 * @brief 结束事务：CS拉高、清忙/阶段，并在已完成=1 时累加成功帧数。
 * @details 第一帧成功后才打开背光，避免上电初始化期间显示随机 GRAM 内容。

 * @param completed 非零表示整帧事务已成功完成；0 仅释放事务而不增加已呈现计数。
 * @param defer_late_error 非零时禁止在当前上下文执行 HAL 中止；late 错误仅发布给主循环处理。
 * @return 1=本次成功释放并计入已呈现帧；0=未完成、无所有权或发现 late 错误。
 */
static uint8_t lcd_release_transaction(uint8_t completed, uint8_t defer_late_error)
{
    /* 局部变量：`late_error`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint8_t late_error = 0U;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = lcd_enter_critical();
    /* 局部变量：`was_busy`：释放当前 LCD 事务前 `s_dma_busy` 的状态快照，用于统计/恢复边界。 */
    uint8_t was_busy = s_dma_busy;

    if (!was_busy) completed = 0U;
    if (was_busy) {
        /* DONE 与错误可能通过不同 HAL/IRQ 路径到达，因此在所有权仍受保护时必须再次检查粘滞错误。
         * SPI-FAST ISR 禁止执行 HAL 中止/恢复；如果这里观察到嵌套或迟到的错误，必须继续保留事务所有权，
         * 只发布错误，让主循环中的 `LCD_Service()` 负责中止和恢复。 */
        if (completed && s_irq_error_latched) {
            if (defer_late_error) {
                lcd_exit_critical(primask);
                lcd_publish_irq_error();
                return 0U;
            }
            completed = 0U;
            late_error = 1U;
        }
        s_dma_busy = 0U;
        s_active_frame_index = 0xFFU;
        lcd_reset_dma_context();
        if (completed) ++s_presented_frames;
    }
    lcd_exit_critical(primask);

    LCD_CS_HIGH();
    if (late_error) {
        (void)HAL_SPI_Abort(&LCD_SPI_HANDLE);
        lcd_drop_queued_frame();
        lcd_record_error(LCD_ERROR_SPI);
        lcd_schedule_retry_backoff();
        return 0U;
    }
    if (was_busy && completed) lcd_reset_retry_backoff();
    if (completed && s_backlight_waiting_for_first_frame) {
        s_backlight_waiting_for_first_frame = 0U;
        LCD_BACKLIGHT_ON();
    }
    return (uint8_t)(was_busy && completed);
}

/**
 * @brief DMA/SPI错误或超时的统一终止路径。
 * @details 不在 ISR 调 HAL 重初始化；这里只终止当前事务、释放 CS/所有权并记错，
 * 后续应用可以继续提交下一帧。

 * @param error 要记录/上报的 `LCD_Error` 枚举值。
 */
static void lcd_abort_transaction(LCD_Error error)
{
    /* 局部变量：`need_abort`：当前错误路径是否需要调用 HAL/DMA 中止的布尔判定，避免对已空闲硬件重复中止。 */
    uint8_t need_abort;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = lcd_enter_critical();
    need_abort = s_dma_busy;
    s_dma_busy = 0U;
    s_active_frame_index = 0xFFU;
    if (s_queued_frame_valid) {
        s_queued_frame_valid = 0U;
        s_queued_frame_index = 0xFFU;
        ++s_wire_pipeline_drops;
    }
    /* 失败帧绝不能计作完整时序样本；立即丢弃该帧尚未提交的私有阶段暂存统计。 */
    s_fast_spi_frame_active = 0U;
    s_fast_spi_frame_command_cycles = 0U;
    s_fast_spi_frame_pixel_cycles = 0U;
    s_fast_spi_frame_command_phases = 0U;
    s_fast_spi_frame_pixel_chunks = 0U;
    lcd_reset_dma_context();
    lcd_exit_critical(primask);

    LCD_CS_HIGH();
    if (need_abort) (void)HAL_SPI_Abort(&LCD_SPI_HANDLE);
    lcd_record_error(error);
    if (need_abort) lcd_schedule_retry_backoff();
}

/**
 * @brief 根据逻辑宽高、旋转方向和面板 GRAM 偏移生成整屏 CASET/RASET 参数。
 * @details 只准备四字节窗口参数，不发送 SPI。240x240 裁切面板的物理偏移在这里统一处理，所以业务层
 * 永远使用从 (0,0) 开始的逻辑坐标，无需理解 ST7789 的 240x320 物理 GRAM 裁切。
 */
static void lcd_prepare_full_window(void)
{
    /* 局部变量：`x1`：矩形/裁剪区左边界 X 坐标。 */
    uint16_t x1 = s_x_offset;
    /* 局部变量：`y1`：矩形/裁剪区上边界 Y 坐标。 */
    uint16_t y1 = s_y_offset;
    /* 局部变量：`x2`：矩形/裁剪区右边界 X 坐标。 */
    uint16_t x2 = (uint16_t)(s_x_offset + LCD_WIDTH - 1U);
    /* 局部变量：`y2`：矩形/裁剪区下边界 Y 坐标。 */
    uint16_t y2 = (uint16_t)(s_y_offset + LCD_HEIGHT - 1U);

    s_dma_window[LCD_DMA_WINDOW_X_OFFSET + 0U] = (uint8_t)(x1 >> 8U);
    s_dma_window[LCD_DMA_WINDOW_X_OFFSET + 1U] = (uint8_t)x1;
    s_dma_window[LCD_DMA_WINDOW_X_OFFSET + 2U] = (uint8_t)(x2 >> 8U);
    s_dma_window[LCD_DMA_WINDOW_X_OFFSET + 3U] = (uint8_t)x2;
    s_dma_window[LCD_DMA_WINDOW_Y_OFFSET + 0U] = (uint8_t)(y1 >> 8U);
    s_dma_window[LCD_DMA_WINDOW_Y_OFFSET + 1U] = (uint8_t)y1;
    s_dma_window[LCD_DMA_WINDOW_Y_OFFSET + 2U] = (uint8_t)(y2 >> 8U);
    s_dma_window[LCD_DMA_WINDOW_Y_OFFSET + 3U] = (uint8_t)y2;
}

/**
 * @brief 启动一段命令/数据字节的 SPI5 DMA。
 * @param data_mode 0=DC 命令，非0=DC 数据。
 * @details 这里只启动本阶段，不等待完成；完成事件由回调发布。

 * @param data 数据缓冲区地址；函数只按声明的长度访问，不取得该内存的释放所有权。
 * @param count SPI 逻辑字节数（TSIZE）；DMA NDTR 会由 HAL 按当前 MSIZE/打包自动换算。
 */
static LCD_Error lcd_start_bytes(const uint8_t *data, uint16_t count, uint8_t data_mode)
{
    /* 局部变量：`mem_width`：DMA 内存侧单个数据项宽度或字节数，用于校验源地址对齐和传输计数。 */
    uint32_t mem_width = 1U;
    /* 局部变量：`required_alignment`：依据 DMA 数据宽度与突发得到的源地址最小对齐字节数。 */
    uint32_t required_alignment;
    /* 局部变量：`dma_source_bytes`：按 DMA 内存数据宽度和最小突发对齐向上取整后的物理源读取跨度，单位字节；用于验证 DMA1/2 可访问范围。 */
    uint32_t dma_source_bytes;

    if (data == NULL || count == 0U) return LCD_ERROR_BAD_ARGUMENT;
    if (LCD_SPI_HANDLE.hdmatx != NULL) {
        /* 局部变量：`configured`：当前 DMA 句柄实际配置的内存数据宽度，换算成字节后用于运行时合同验证。 */
        uint32_t configured = lcd_dma_mem_data_bytes(LCD_SPI_HANDLE.hdmatx->Init.MemDataAlignment);
        if (configured != 0U) mem_width = configured;
    }

    /* STM32 DMA 内存突发要求源地址按“完整突发块”对齐。生产环境当前为 WORD × INC4，因此要求 16-字节对齐。
     * 像素数据块偏移已按该合同对齐；短命令/窗口源则使用独立、至少一个突发大小的底层存储块。 */
    required_alignment = lcd_dma_source_alignment_bytes();
    if (required_alignment == 0U || (((uintptr_t)data) % (uintptr_t)required_alignment) != 0U)
        return LCD_ERROR_BAD_ARGUMENT;

    /* 对 8-位 SPI，`HAL_SPI_Transmit_DMA()` 会按 `ceil(Size / MSIZE)` 换算 DMA NDTR，因此安全检查必须覆盖 DMA 实际会读取的物理内存范围，
     * 不能只看 SPI `TSIZE`。对很短的命令/窗口阶段，还保守地要求至少有一个完整配置突发块的合法底层存储，
     * 从运行时层面明确验证 INC4 的内存读取合同。 */
    dma_source_bytes = ((uint32_t)count + mem_width - 1U) / mem_width * mem_width;
    if (dma_source_bytes < required_alignment) dma_source_bytes = required_alignment;
    if (!BSP_Memory_DMA12CanAccess(data, dma_source_bytes)) return LCD_ERROR_DMA_UNREACHABLE_BUFFER;

    /*帧缓冲在提交被接受时已经整帧写回过一次缓存；命令和窗口小缓冲本身位于 MPU 不可缓存 SDRAM。
     * 后续每个像素分块绝不能再重复做全帧/分块写回，否则只会增加无意义的总线和 CPU 开销。 */
    __DSB();
    if (data_mode) LCD_DC_DATA(); else LCD_DC_COMMAND();
    s_phase_started_ms = HAL_GetTick();
    if (s_fast_spi_chain_enabled) s_fast_spi_phase_started_cycles = DWT->CYCCNT;
    __DMB();
    if (HAL_SPI_Transmit_DMA(&LCD_SPI_HANDLE, (uint8_t *)data, count) != HAL_OK)
        return LCD_ERROR_DMA_START;
    return LCD_ERROR_NONE;
}

/**
 * @brief 从当前活动帧缓冲启动下一块像素 DMA。
 * @details HAL DMA 长度是 uint16_t，因此整帧按 <=65504 字节、32-字节整数倍分块。
 */
static LCD_Error lcd_start_pixel_chunk(void)
{
    /* 局部变量：`chunk`：当前准备提交给 DMA/UART/SPI 的连续数据块长度；不会超过底层一次传输允许的上限。 */
    uint32_t chunk;
    /* 局部变量：`frame_bytes`：当前活动像素帧中本 DMA 分块的起始字节指针，由 `s_active_pixel_bytes + s_dma_offset_bytes` 计算得到。 */
    uint8_t *frame_bytes;

    if (s_active_pixel_bytes == NULL || s_dma_remaining_bytes == 0U)
        return LCD_ERROR_BAD_ARGUMENT;

    chunk = (s_dma_remaining_bytes > LCD_DMA_MAX_BYTES) ?
            LCD_DMA_MAX_BYTES : s_dma_remaining_bytes;
    s_dma_chunk_bytes = (uint16_t)chunk;
    frame_bytes = (uint8_t *)(uintptr_t)(s_active_pixel_bytes + s_dma_offset_bytes);
    return lcd_start_bytes(frame_bytes, s_dma_chunk_bytes, 1U);
}

/**
 * @brief 根据 `s_dma_phase` 启动 CASET/RASET/RAMWR/像素的**当前一个** DMA 阶段。
 * @return LCD_ERROR_NONE=本阶段启动成功；其他值由上层统一中止事务。
 * @details 本函数自身不会递归把整帧跑完。默认路径由 ISR 发布 DONE、下一阶段回到 LCD_Service() 启动；
 * 阶段-15 SPI-FAST 则在 HAL EOT 完成、句柄就绪后从发送完成回调有界调用本函数续接下一阶段。
 */
static LCD_Error lcd_start_current_phase(void)
{
    switch (s_dma_phase) {
    case LCD_DMA_PHASE_CASET_COMMAND:
        s_dma_command[0] = 0x2AU;
        return lcd_start_bytes(s_dma_command, 1U, 0U);
    case LCD_DMA_PHASE_CASET_DATA:
        return lcd_start_bytes(&s_dma_window[LCD_DMA_WINDOW_X_OFFSET], 4U, 1U);
    case LCD_DMA_PHASE_RASET_COMMAND:
        s_dma_command[0] = 0x2BU;
        return lcd_start_bytes(s_dma_command, 1U, 0U);
    case LCD_DMA_PHASE_RASET_DATA:
        return lcd_start_bytes(&s_dma_window[LCD_DMA_WINDOW_Y_OFFSET], 4U, 1U);
    case LCD_DMA_PHASE_RAMWR_COMMAND:
        s_dma_command[0] = 0x2CU;
        return lcd_start_bytes(s_dma_command, 1U, 0U);
    case LCD_DMA_PHASE_PIXELS:
        return lcd_start_pixel_chunk();
    default:
        return LCD_ERROR_BAD_ARGUMENT;
    }
}

/**
 * @brief 收到一个 DONE 后切换到下一阶段。
 * @return 2=整帧已经完成，应释放事务；1=还有下一阶段；0=状态/计数异常。
 */
static uint8_t lcd_advance_phase_after_completion(void)
{
    switch (s_dma_phase) {
    case LCD_DMA_PHASE_CASET_COMMAND: s_dma_phase = LCD_DMA_PHASE_CASET_DATA; break;
    case LCD_DMA_PHASE_CASET_DATA:    s_dma_phase = LCD_DMA_PHASE_RASET_COMMAND; break;
    case LCD_DMA_PHASE_RASET_COMMAND: s_dma_phase = LCD_DMA_PHASE_RASET_DATA; break;
    case LCD_DMA_PHASE_RASET_DATA:    s_dma_phase = LCD_DMA_PHASE_RAMWR_COMMAND; break;
    case LCD_DMA_PHASE_RAMWR_COMMAND: s_dma_phase = LCD_DMA_PHASE_PIXELS; break;
    case LCD_DMA_PHASE_PIXELS:
        if (s_dma_chunk_bytes > s_dma_remaining_bytes) return 0U;
        s_dma_offset_bytes += s_dma_chunk_bytes;
        s_dma_remaining_bytes -= s_dma_chunk_bytes;
        if (s_dma_remaining_bytes == 0U) return 2U; /* 整帧传输完成。 */
        break;
    default:
        return 0U;
    }
    return 1U;
}

/* 面板寄存器初始化只在上电阶段执行一次，而且 ST7789 规范要求若干固定延时，因此这里允许使用轮询 SPI；
 * 运行期整帧刷新绝不走轮询，全部通过协作式 DMA 状态机完成。 */
/**
 * @brief 仅上电初始化阶段使用的阻塞式命令发送辅助函数。
 * @param command ST7789 8-位命令字。
 * @param data 数据缓冲区地址；函数只按声明的长度访问，不取得该内存的释放所有权。
 * @param length `data` 中需要在初始化阶段发送的字节数；为 0 时只发送命令字。
 * @note 这里允许 HAL_SPI_Transmit，因为 LCD 尚未进入运行期帧缓冲DMA 模式。
 */
static uint8_t lcd_init_write(uint8_t command, const uint8_t *data, uint16_t length)
{
    /* 阶段-19 使用 SPI `FTHLV=4`，让 TxFIFO 尽量保持更多待发送字节。即使 `DSIZE=8`，`HAL_SPI_Transmit()` 在剩余 >=4 帧时仍会用 32-位 TXDR 写，
     * 剩余 >=2 帧时可能用 16-位写。因此不能把任意字节-array 常量强转后直接交给该 HAL 路径；在 `-mno-unaligned-access` 下，
     * 普通字节数组的自然对齐不足以构成安全合同。启动寄存器有效载荷很小，先复制到自然字-对齐的栈对象成本可以忽略。 */
    /* 局部变量：`aligned_words`：LCD 初始化命令参数的栈上 32 位对齐暂存区；解决 SPI DMA 源地址按 WORD/INC4 配置时的对齐要求。 */
    uint32_t aligned_words[LCD_INIT_MAX_DATA_BYTES / sizeof(uint32_t)];
    /* 局部变量：`aligned_data`：指向栈上对齐临时字数组的字节视图，用于满足 DMA 源地址对齐而保持命令数据按字节组织。 */
    uint8_t *aligned_data = (uint8_t *)(void *)aligned_words;

    if (length > LCD_INIT_MAX_DATA_BYTES) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return 0U;
    }
    if (length != 0U) {
        if (data == NULL) {
            lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
            return 0U;
        }
        memcpy(aligned_data, data, length);
    }

    LCD_CS_LOW();
    LCD_DC_COMMAND();
    if (HAL_SPI_Transmit(&LCD_SPI_HANDLE, &command, 1U, 1000U) != HAL_OK) {
        LCD_CS_HIGH();
        lcd_record_error(LCD_ERROR_SPI);
        return 0U;
    }
    if (length != 0U) {
        LCD_DC_DATA();
        if (HAL_SPI_Transmit(&LCD_SPI_HANDLE, aligned_data, length, 1000U) != HAL_OK) {
            LCD_CS_HIGH();
            lcd_record_error(LCD_ERROR_SPI);
            return 0U;
        }
    }
    LCD_CS_HIGH();
    return 1U;
}

/**
 * @brief 把 `LCD_DEFAULT_DIRECTION` 映射成 ST7789 MADCTL 与物理 GRAM X/Y 偏移。
 * @details 240x240 模组本质上是 240x320 GRAM 的裁切窗口，不同旋转方向可能需要 80 像素偏移；
 * 这些硬件细节集中在驱动内部，上层始终只面对 `LCD_WIDTH x LCD_HEIGHT` 逻辑坐标。

 * @param madctl 当前准备写入 ST7789 MADCTL 的完整寄存器值。
 */
static uint8_t lcd_match_refresh_order_to_ramwr(uint8_t madctl)
{
#if (LCD_REFRESH_FOLLOWS_RAMWR != 0U)
    /* 让面板从 GRAM 读取刷新的行/列物理扫描方向与 RAMWR 写入方向保持一致；这里只调整 ML/MH，
     * 不改变 MY/MX/MV，因此最终图像方向和帧缓冲地址映射保持不变。 */
    madctl &= (uint8_t)~(LCD_MADCTL_ML | LCD_MADCTL_MH);
    if ((madctl & LCD_MADCTL_MY) != 0U) madctl |= LCD_MADCTL_ML;
    if ((madctl & LCD_MADCTL_MX) != 0U) madctl |= LCD_MADCTL_MH;
#endif
    return madctl;
}

/**
 * @brief 根据编译期默认方向选择 ST7789 MADCTL 和面板 RAM 偏移，并应用抗撕裂刷新-顺序修正。
 * @param madctl 输出内存 Data Access Control 字节。
 * @param x_offset 输出当前方向的列起始偏移。
 * @param y_offset 输出当前方向的行起始偏移。
 * @details MY/MX/MV 决定最终图像方向；随后 `lcd_match_refresh_order_to_ramwr()` 只同步 ML/MH，使面板刷新扫描路径与 RAMWR 地址推进同向，不改变画面旋转/镜像语义。
 */
static void lcd_default_orientation(uint8_t *madctl, uint16_t *x_offset, uint16_t *y_offset)
{
#if (LCD_DEFAULT_DIRECTION == Direction_H)
    *madctl = 0x60U; *x_offset = LCD_OFFSET_H_X; *y_offset = LCD_OFFSET_H_Y;
#elif (LCD_DEFAULT_DIRECTION == Direction_H_Flip)
    *madctl = 0xA0U; *x_offset = LCD_OFFSET_H_FLIP_X; *y_offset = LCD_OFFSET_H_FLIP_Y;
#elif (LCD_DEFAULT_DIRECTION == Direction_V)
    *madctl = 0x00U; *x_offset = LCD_OFFSET_V_X; *y_offset = LCD_OFFSET_V_Y;
#else
    *madctl = 0xC0U; *x_offset = LCD_OFFSET_V_FLIP_X; *y_offset = LCD_OFFSET_V_FLIP_Y;
#endif
    *madctl = lcd_match_refresh_order_to_ramwr(*madctl);
}

/**
 * @brief 复位 ST7789、发送初始化寄存器、建立双缓冲区驱动状态。
 * @details 帧缓冲本身位于可缓存 SDRAM；小型命令/窗口 DMA 缓冲区位于 Non-缓存 SDRAM。
 */
void LCD_Init(void)
{
    /* 局部变量：`b2`：ST7789 `PORCTRL(B2)` 初始化参数表；静态只读，定义前/后 porch 等面板时序设置。 */
    static const uint8_t b2[] = {0x0CU,0x0CU,0x00U,0x33U,0x33U};
    /* 局部变量：`d0`：ST7789 `PWCTRL1(D0)` 初始化参数表；静态只读，定义电源控制相关面板参数。 */
    static const uint8_t d0[] = {0xA4U,0xA1U};
    /* 局部变量：`gamma_pos`：ST7789 正极性 Gamma 校正参数表；按面板实测配置冻结，不应由业务页面修改。 */
    static const uint8_t gamma_pos[] = {0xD0U,0x04U,0x0DU,0x11U,0x13U,0x2BU,0x3FU,0x54U,0x4CU,0x18U,0x0DU,0x0BU,0x1FU,0x23U};
    /* 局部变量：`gamma_neg`：ST7789 负极性 Gamma 校正参数表；按面板实测配置冻结，不应由业务页面修改。 */
    static const uint8_t gamma_neg[] = {0xD0U,0x04U,0x0CU,0x11U,0x13U,0x2CU,0x3FU,0x44U,0x51U,0x2FU,0x1FU,0x1FU,0x20U,0x23U};
    /* 局部变量：`value`：发送单字节 ST7789 初始化命令时复用的参数暂存；每次赋值后立即由 `lcd_init_write()` 同步消费。 */
    uint8_t value;
    /* 局部变量：`madctl`：准备写入 ST7789 MADCTL 的方向/颜色顺序控制字；根据逻辑方向组合相应位。 */
    uint8_t madctl;

    s_dma_busy = 0U;
    s_active_frame_index = 0xFFU;
    s_queued_frame_valid = 0U;
    s_queued_frame_index = 0xFFU;
    s_wire_pipeline_queued_starts = 0U;
    s_wire_pipeline_queue_full = 0U;
    s_wire_pipeline_drops = 0U;
    s_fast_spi_chain_enabled = 0U;
    s_fast_spi_frame_active = 0U;
    s_fast_spi_phase_chains = 0U;
    s_fast_spi_frames_completed = 0U;
    s_fast_spi_queued_handoffs = 0U;
    s_fast_spi_errors = 0U;
    s_fast_spi_frame_started_cycles = 0U;
    s_fast_spi_frame_cycles_total = 0ULL;
    s_fast_spi_frame_cycles_max = 0U;
    s_fast_spi_phase_started_cycles = 0U;
    s_fast_spi_frame_command_cycles = 0U;
    s_fast_spi_frame_pixel_cycles = 0U;
    s_fast_spi_frame_command_phases = 0U;
    s_fast_spi_frame_pixel_chunks = 0U;
    s_fast_spi_command_cycles_total = 0ULL;
    s_fast_spi_pixel_cycles_total = 0ULL;
    s_fast_spi_command_phases_completed = 0U;
    s_fast_spi_pixel_chunks_completed = 0U;
    s_spi_kernel_hz = 0U;
    s_spi_baud_hz = 0U;
    s_spi_hal_error_count = 0U;
    s_spi_hal_error_last = 0U;
    s_spi_dma_error_count = 0U;
    s_spi_dma_error_last = 0U;
    memset(s_dma_command, 0, sizeof(s_dma_command));
    memset(s_dma_window, 0, sizeof(s_dma_window));
    s_initialized = 0U;
    s_backlight_waiting_for_first_frame = 1U;
    s_last_error = LCD_ERROR_NONE;
    s_error_count = 0U;
    s_presented_frames = 0U;
    lcd_reset_retry_backoff();
    lcd_reset_dma_context();

    /* 阶段-17 只读实际 SPI45 时钟；固定时钟/DMA/FIFO 配置必须由权威 .ioc + CubeMX 生成提供。 */
    lcd_refresh_spi_clock_stats();

    LCD_CS_HIGH();
    LCD_BACKLIGHT_OFF();
    HAL_Delay(10U);

    /* 当前 CubeMX 硬件合同没有独立 LCD_RST GPIO，因此初始化时必须主动发送 ST7789 SWRESET。
     * 这样即使只是 MCU 热复位、而面板仍持续供电，也不会继承旧的 MADCTL、GRAM 窗口或休眠状态。 */
    if (!lcd_init_write(0x01U, NULL, 0U)) return; /* 执行 SWRESET 软件复位。 */
    HAL_Delay(120U);

    value = 0x00U; if (!lcd_init_write(0x36U, &value, 1U)) return;
    value = 0x05U; if (!lcd_init_write(0x3AU, &value, 1U)) return; /* 配置 RGB565 像素格式。 */
    if (!lcd_init_write(0xB2U, b2, (uint16_t)sizeof(b2))) return;
    value = 0x35U; if (!lcd_init_write(0xB7U, &value, 1U)) return;
    value = 0x19U; if (!lcd_init_write(0xBBU, &value, 1U)) return;
    value = 0x2CU; if (!lcd_init_write(0xC0U, &value, 1U)) return;
    value = 0x01U; if (!lcd_init_write(0xC2U, &value, 1U)) return;
    value = 0x12U; if (!lcd_init_write(0xC3U, &value, 1U)) return;
    value = 0x20U; if (!lcd_init_write(0xC4U, &value, 1U)) return;
    value = 0x0FU; if (!lcd_init_write(0xC6U, &value, 1U)) return;
    if (!lcd_init_write(0xD0U, d0, (uint16_t)sizeof(d0))) return;
    if (!lcd_init_write(0xE0U, gamma_pos, (uint16_t)sizeof(gamma_pos))) return;
    if (!lcd_init_write(0xE1U, gamma_neg, (uint16_t)sizeof(gamma_neg))) return;
    if (!lcd_init_write(0x21U, NULL, 0U)) return;
    if (!lcd_init_write(0x11U, NULL, 0U)) return;
    HAL_Delay(120U);
    if (!lcd_init_write(0x29U, NULL, 0U)) return;

    lcd_default_orientation(&madctl, &s_x_offset, &s_y_offset);
    if (!lcd_init_write(0x36U, &madctl, 1U)) return;

    /* 在允许 LVGL 进入标准 RGB565 -> DMA2D -> ST7789 路径前，先用真实 SDRAM/缓存/硬件做一次
     * 线序-顺序自检。失败时宁可保持 LCD offline，也不能让颜色字节序错误被后续基准测试掩盖。 */
    if (!lcd_dma2d_verify_rgb565_wire_conversion()) return;

    LCD_FrameClear(s_frame_buffers[0], 0x0000U);
    LCD_FrameClear(s_frame_buffers[1], 0x0000U);
    s_initialized = 1U;
}

/** 返回初始化完成标志；只反映驱动上电初始化是否成功，不代表当前 DMA 空闲。 */
uint8_t LCD_IsInitialized(void) { return s_initialized; }
/** 返回当前逻辑坐标宽度；旋转方向可能使其与面板物理宽度不同。 */
uint16_t LCD_GetWidth(void) { return LCD_WIDTH; }
/** 返回当前逻辑坐标高度。 */
uint16_t LCD_GetHeight(void) { return LCD_HEIGHT; }

/** 将 0xRRGGBB 压缩为逻辑 RGB565，不进行线上字节交换。
 * @param rgb888 输入颜色参数；按照逻辑RGB565或函数说明中的像素格式解释，不能与线序字节直接混用。
 */
uint16_t LCD_RGB888To565(uint32_t rgb888)
{
    return (uint16_t)(((rgb888 & 0x00F80000UL) >> 8U) |
                      ((rgb888 & 0x0000FC00UL) >> 5U) |
                      ((rgb888 & 0x000000F8UL) >> 3U));
}

/**
 * @brief 取得指定 CPU 帧缓冲的基地址。
 * @param index 帧缓冲索引，只允许 0 或 1。
 * @return 合法索引返回对应 RGB565 帧缓冲指针；越界时记录 LCD_ERROR_BAD_ARGUMENT 并返回 NULL。
 * @warning 返回非 NULL 只表示索引有效，不代表 CPU 当前拥有该缓冲；写入前仍必须通过 LCD_IsFrameBufferInUse() 等所有权规则确认。
 */
uint16_t *LCD_GetFrameBuffer(uint8_t index)
{
    if (index >= 2U) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return NULL;
    }
    return s_frame_buffers[index];
}

/**
 * @brief 把一块 LCD 内部帧缓冲交给既有 SPI5 非阻塞事务状态机。
 * @param index LCD BSP 内建帧缓冲索引，只允许 0 或 1。
 * @param cpu_dirty_cache 1=像素刚由 CPU 绘制，提交前必须整帧清理；0=刚由 DMA2D 写完且已失效，
 *                        RAM 已是权威副本，只需 barrier，禁止重复整帧缓存扫描。
 * @param defer_start_error 非零时首阶段启动失败只发布错误事件邮箱，由主循环统一中止；SPI-FAST IRQ 使用。
 * @return 1=SPI5 事务已取得帧缓冲所有权并启动首阶段；0=忙、退避或错误。
 *
 * @details 这个私有辅助函数是 CPU 帧缓冲路径和 DMA2D 桥接路径汇合到同一 SPI 所有者的地方。
 * 两条路径只在“如何建立 DMA 可见性”上不同，后面的 CASET/RASET/RAMWR/像素分块状态机完全共用，
 * 避免为了 DMA2D 再复制一套 SPI 提交逻辑。
 */
static uint8_t lcd_try_present_internal_frame(uint8_t index, uint8_t cpu_dirty_cache, uint8_t defer_start_error)
{
    /* 局部变量：`error`：当前错误码/错误状态临时值，用于本轮判定或记账。 */
    LCD_Error error;

    if (!s_initialized || index >= 2U) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return 0U;
    }
    if (!lcd_retry_ready()) return 0U;
    if (!lcd_claim_frame(index)) return 0U;

    if (!BSP_Memory_DMA12CanAccess(s_frame_buffers[index], LCD_FRAME_BYTES)) {
        if (defer_start_error) lcd_publish_irq_error();
        else lcd_abort_transaction(LCD_ERROR_DMA_UNREACHABLE_BUFFER);
        return 0U;
    }

    if (cpu_dirty_cache) {
        /* CPU 绘图路径：提交成功后直到 `LCD_IsFrameBufferInUse(index)` 重新为0，CPU 都不得继续写。 */
        BSP_Memory_PrepareDmaTx(s_frame_buffers[index], LCD_FRAME_BYTES);
    } else {
        /* DMA2D 刚刚写完且目标范围已失效：RAM 已是权威副本，重复清理整帧只会增加
         * 缓存 tag 扫描成本。这里只需要在启动 SPI DMA 前建立总线顺序。 */
        __DSB();
    }

    s_active_pixel_bytes = (const uint8_t *)s_frame_buffers[index];
    lcd_prepare_full_window();
    s_dma_offset_bytes = 0U;
    s_dma_remaining_bytes = LCD_FRAME_BYTES;
    s_dma_phase = LCD_DMA_PHASE_CASET_COMMAND;
    s_irq_event = LCD_IRQ_EVENT_NONE;

    LCD_CS_LOW();
    if (s_fast_spi_chain_enabled) {
        s_fast_spi_frame_command_cycles = 0U;
        s_fast_spi_frame_pixel_cycles = 0U;
        s_fast_spi_frame_command_phases = 0U;
        s_fast_spi_frame_pixel_chunks = 0U;
        s_fast_spi_frame_started_cycles = DWT->CYCCNT;
        s_fast_spi_frame_active = 1U;
    }
    error = lcd_start_current_phase();
    if (error != LCD_ERROR_NONE) {
        if (defer_start_error) lcd_publish_irq_error();
        else lcd_abort_transaction(error);
        return 0U;
    }
    return 1U;
}

/**
 * @brief 上一帧 SPI 事务释放所有权后，启动已经满足 DMA 可见性合同的已排队内部帧缓冲。
 * @param defer_start_error 非零表示当前从 SPI-FAST IRQ 调用：若启动失败只发布错误，不在中断里执行中止/恢复，恢复留给主循环。
 */
static uint8_t lcd_try_start_queued_frame(uint8_t defer_start_error)
{
    /* 局部变量：`index`：当前数组/帧/场景下标；进入数组前应已经过范围约束。 */
    uint8_t index;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;

    if (s_dma_busy || !s_queued_frame_valid || !lcd_retry_ready()) return 0U;
    primask = lcd_enter_critical();
    if (s_dma_busy || !s_queued_frame_valid) {
        lcd_exit_critical(primask);
        return 0U;
    }
    index = s_queued_frame_index;
    s_queued_frame_valid = 0U;
    s_queued_frame_index = 0xFFU;
    lcd_exit_critical(primask);

    if (!lcd_try_present_internal_frame(index, 0U, defer_start_error)) {
        ++s_wire_pipeline_drops;
        return 0U;
    }
    ++s_wire_pipeline_queued_starts;
    return 1U;
}

/**
 * @brief 非阻塞提交一块 LCD 双帧缓冲；成功后该缓冲所有权转交给 LCD/SPI DMA。
 * @param index LCD 双帧缓冲下标，只允许 0 或 1。
 * @return 1 表示指定线序帧缓冲已被立即启动或安全加入单深度队列；0 表示索引非法、LCD 未初始化或当前队列无空位。
 */
uint8_t LCD_TryPresentFrameBuffer(uint8_t index)
{
    return lcd_try_present_internal_frame(index, 1U, 0U);
}

/**
 * @brief 非阻塞提交一整屏已经是 SPI 线序的 RGB565 外部缓冲。
 * @details 摄像头 NC SDRAM 帧可直接走此接口：不经过 CPU 整帧复制，也不会做颜色转换。
 * 调用者必须保持缓冲内容不变，直到 LCD_IsBusy() 再次为0。

 * @param wire_pixels RGB565 像素源，内容已经是 LCD/SPI 线序；调用期间只读借用。
 * @param bytes 外部整帧数据长度，必须严格等于当前 `LCD_FRAME_BYTES`。
 */
uint8_t LCD_TryPresentWireRGB565Frame(const void *wire_pixels, uint32_t bytes)
{
    /* 局部变量：`error`：当前错误码/错误状态临时值，用于本轮判定或记账。 */
    LCD_Error error;
    /* 局部变量：`owner_index`：输入 `wire_pixels` 对应的帧所有者编码；0/1 表示两个内部线序帧缓冲，0xFE 表示受支持的外部帧地址。 */
    uint8_t owner_index = 0xFEU;
    /* 局部变量：`pixel_start`：调用者提供的线序 RGB565 帧首地址，转成 `uintptr_t` 后用于溢出与内部双缓冲重叠判断。 */
    uintptr_t pixel_start;
    /* 局部变量：`pixel_end`：输入帧末尾后一字节地址；先验证 `pixel_start + bytes` 不回绕后才计算。 */
    uintptr_t pixel_end;
    /* 局部变量：`fb_start`：内部双线序帧缓冲连续地址范围的起始地址，用于判断调用者传入指针属于哪个固定槽。 */
    uintptr_t fb_start = (uintptr_t)&s_frame_buffers[0][0];
    /* 局部变量：`fb_mid`：两个内部线序帧缓冲的分界地址，即第二个槽首地址。 */
    uintptr_t fb_mid = (uintptr_t)&s_frame_buffers[1][0];
    /* 局部变量：`fb_end`：内部双线序帧缓冲整体地址范围的尾后地址，用于做无越界归属判断。 */
    uintptr_t fb_end = fb_start + (uintptr_t)sizeof(s_frame_buffers);

    if (!s_initialized || wire_pixels == NULL || bytes != LCD_FRAME_BYTES) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return 0U;
    }

    /* 公开线序接口合法情况下也可能收到驱动自身帧缓冲的首地址；此时必须保留真实所有者索引，
     * 让 `LCD_IsFrameBufferInUse()` 继续准确反映占用状态。若外部地址只是部分/偏移重叠私有双缓冲区域则必须拒绝，
     * 否则把它标成 0xFE 外部所有者会让应用层误以为内部缓冲区空闲并覆盖 DMA 正在读取的数据。 */
    pixel_start = (uintptr_t)wire_pixels;
    if (pixel_start > (UINTPTR_MAX - (uintptr_t)bytes)) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return 0U;
    }
    pixel_end = pixel_start + (uintptr_t)bytes;
    if (pixel_start < fb_end && pixel_end > fb_start) {
        if (pixel_start == fb_start && pixel_end == fb_mid) owner_index = 0U;
        else if (pixel_start == fb_mid && pixel_end == fb_end) owner_index = 1U;
        else {
            lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
            return 0U;
        }
    }

    if (!BSP_Memory_DMA12CanAccess(wire_pixels, bytes)) {
        lcd_record_error(LCD_ERROR_DMA_UNREACHABLE_BUFFER);
        return 0U;
    }
    {
        /* 局部变量：`source_alignment`：当前 SPI TX DMA 配置要求的源地址最小对齐字节数；来自数据宽度与突发的组合。 */
        uint32_t source_alignment = lcd_dma_source_alignment_bytes();
        if (source_alignment == 0U || (pixel_start % (uintptr_t)source_alignment) != 0U) {
            lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
            return 0U;
        }
    }
    if (!lcd_retry_ready()) return 0U;
    if (!lcd_claim_frame(owner_index)) return 0U;

    BSP_Memory_PrepareDmaTx(wire_pixels, bytes);
    s_active_pixel_bytes = (const uint8_t *)wire_pixels;
    lcd_prepare_full_window();
    s_dma_offset_bytes = 0U;
    s_dma_remaining_bytes = bytes;
    s_dma_phase = LCD_DMA_PHASE_CASET_COMMAND;
    s_irq_event = LCD_IRQ_EVENT_NONE;

    LCD_CS_LOW();
    if (s_fast_spi_chain_enabled) {
        s_fast_spi_frame_command_cycles = 0U;
        s_fast_spi_frame_pixel_cycles = 0U;
        s_fast_spi_frame_command_phases = 0U;
        s_fast_spi_frame_pixel_chunks = 0U;
        s_fast_spi_frame_started_cycles = DWT->CYCCNT;
        s_fast_spi_frame_active = 1U;
    }
    error = lcd_start_current_phase();
    if (error != LCD_ERROR_NONE) {
        lcd_abort_transaction(error);
        return 0U;
    }
    return 1U;
}


/**
 * @brief DMA2D 整屏 RGB565 字节交换/复制后立即提交内部帧缓冲。
 * @details 该接口只在 LCD 空闲时执行同步 DMA2D 转换；转换完成后 SPI5 DMA 读取的是 LCD 内部
 * 帧缓冲，因此源 `rgb565_pixels` 在本函数返回1时已经解除所有权，可以马上被 LVGL 重用。
 * 目标帧缓冲在两块内部缓冲间按已显示帧序号交替选择，不新增任何 SRAM/SDRAM 大数组。
 *
 * @param rgb565_pixels 标准 RGB565 整屏源帧。
 * @param bytes 必须等于 `LCD_FRAME_BYTES`。
 */
uint8_t LCD_TryPresentRGB565FrameDma2D(const void *rgb565_pixels, uint32_t bytes)
{
    /* 局部变量：`target_index`：本次 DMA2D 转换选择的内部线序帧缓冲槽位；按已呈现帧奇偶交替，避免固定压在同一块缓存上。 */
    uint8_t target_index;

    if (!s_initialized || rgb565_pixels == NULL || bytes != LCD_FRAME_BYTES) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return 0U;
    }
    if (!lcd_retry_ready() || LCD_IsBusy()) return 0U;

    /* LCD 空闲时两块帧缓冲都没有被 SPI DMA 持有；交替使用可避免持续命中同一 SDRAM 行。 */
    target_index = (uint8_t)(s_presented_frames & 1U);
    if (!lcd_dma2d_rgb565_to_wire((const uint16_t *)rgb565_pixels, s_frame_buffers[target_index])) return 0U;

    /* 单线程协作式超级循环下，转换完成到认领之间不存在第二个 LCD 提交者。若这里失败，
     * 私有 SPI 提交辅助函数会自己记录真正的 SPI/DMA/参数错误或返回忙，调用方下一轮再处理。 */
    return lcd_try_present_internal_frame(target_index, 0U, 0U);
}

/**
 * @brief 把标准 RGB565 整帧经 DMA2D 转成 ST7789 线序字节序，并提交/排队到双线序帧缓冲。
 * @param rgb565_pixels 标准逻辑 RGB565 源像素首地址，整帧桥接期间必须保持有效。
 * @param bytes 源像素数据长度，单位字节；本接口要求与整帧大小一致。
 * @return 1 表示源 RGB565 帧已被接受进入 DMA2D→线序帧缓冲→SPI 提交流水线；0 表示参数/所有者/缓冲槽不满足条件。
 */
uint8_t LCD_TryQueueRGB565FrameDma2D(const void *rgb565_pixels, uint32_t bytes)
{
    /* 局部变量：`target_index`：准备写入并排队的内部线序帧缓冲槽位；总线忙时优先选择 active 槽的另一块，空闲时按呈现计数交替。 */
    uint8_t target_index;
    /* 局部变量：`active_index`：SPI DMA 当前正在读取的内部帧缓冲下标快照；0/1 有效，其他值表示当前事务不是内部双缓冲帧。 */
    uint8_t active_index;
    /* 局部变量：`busy`：在短临界区内取得的 SPI/LCD 事务忙状态快照；用于决定线序帧缓冲应避开哪个 active 槽。 */
    uint8_t busy;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;

    if (!s_initialized || rgb565_pixels == NULL || bytes != LCD_FRAME_BYTES) {
        lcd_record_error(LCD_ERROR_BAD_ARGUMENT);
        return 0U;
    }
    if (!lcd_retry_ready()) return 0U;

    primask = lcd_enter_critical();
    if (s_queued_frame_valid) {
        ++s_wire_pipeline_queue_full;
        lcd_exit_critical(primask);
        return 0U;
    }
    busy = s_dma_busy;
    active_index = s_active_frame_index;
    lcd_exit_critical(primask);

    if (busy && active_index < 2U) target_index = (uint8_t)(active_index ^ 1U);
    else target_index = (uint8_t)(s_presented_frames & 1U);

    if (busy && active_index == target_index) {
        ++s_wire_pipeline_queue_full;
        return 0U;
    }
    if (!lcd_dma2d_rgb565_to_wire((const uint16_t *)rgb565_pixels, s_frame_buffers[target_index])) return 0U;

    /* 生产环境 SPI-FAST 允许最终 EOT 回调直接释放活动事务，因此 DMA2D 桥接完成后的“总线空闲还是需要队列”判断，
     * 必须与队列发布处于同一个原子决策区。旧的两步写法（先 `if (!s_dma_busy)`，稍后才进入 critical 区域发布队列）存在极窄 orphan-队列竞态：
     * ISR 可能恰好在两步之间完成活动帧，当时看到队列为空就返回；随后主循环却把新帧发布到已经空闲的总线后面。
     * 因为再也没有后续完成 event 来消费它，LVGL 会永久看到 `LCD_IsWirePipelineQueued()==1`，进而停止提交新帧。
     * R7 已把“检查空闲 + 发布队列”收进同一临界区，并保留服务自愈，防止此类孤儿队列形成永久卡帧。 */
    {
        /* 局部变量：`start_immediately`：发布新线序帧时 LCD 是否已经空闲、可直接启动而无需进入已排队槽的原子决策结果。 */
        uint8_t start_immediately = 0U;

        primask = lcd_enter_critical();
        if (s_queued_frame_valid) {
            ++s_wire_pipeline_queue_full;
            lcd_exit_critical(primask);
            return 0U;
        }
        if (!s_dma_busy) {
            /* 当临界区内确认“总线空闲且队列为空”后，没有任何 IRQ 路径能凭空创建一笔新事务。
             * 因此退出临界区后再通过 `lcd_try_present_internal_frame()` 获取正常所有权并启动是安全的，不会与 ISR 双启动。 */
            start_immediately = 1U;
        } else if (s_active_frame_index < 2U && s_active_frame_index == target_index) {
            ++s_wire_pipeline_queue_full;
            lcd_exit_critical(primask);
            return 0U;
        } else {
            /* 必须在完成 IRQ 被屏蔽时发布已排队帧。临界区退出后，即使活动帧立刻完成，
             * SPI-FAST ISR 也已经能够看到这条队列，并正确执行帧缓冲交接。 */
            s_queued_frame_index = target_index;
            s_queued_frame_valid = 1U;
        }
        lcd_exit_critical(primask);

        if (start_immediately) return lcd_try_present_internal_frame(target_index, 0U, 0U);
    }
    return 1U;
}

/** 返回是否有完整 LCD 事务正在进行；不是只表示某一个 DMA 分块。 */
uint8_t LCD_IsBusy(void) { return s_dma_busy; }

/**
 * @brief 读取已排队线序帧缓冲被成功接力启动的累计次数。
 * @return 从单深度已排队状态被后续自动启动的累计帧次数。
 */
uint32_t LCD_GetWirePipelineQueuedStartCount(void) { return s_wire_pipeline_queued_starts; }
/**
 * @brief 读取单深度线序队列被发现已满的累计次数。
 * @return 提交时因活动+已排队两槽均被占用而检测到队列-完整的累计次数。
 */
uint32_t LCD_GetWirePipelineQueueFullCount(void) { return s_wire_pipeline_queue_full; }
/**
 * @brief 读取线序流水线因异常合同而丢帧的累计次数。
 * @return 线序流水线因无法接受新帧而记录的累计丢帧次数。
 */
uint32_t LCD_GetWirePipelineDropCount(void) { return s_wire_pipeline_drops; }
/**
 * @brief 查询当前是否存在一块已经桥接完成、等待 SPI 接力的已排队线序帧缓冲。
 * @return 1 表示当前存在一帧已准备好但等待活动事务退休后启动；否则返回 0。
 */
uint8_t LCD_IsWirePipelineQueued(void) { return s_queued_frame_valid; }

/**
 * @brief 内部诊断接口：启停 SPI EOT IRQ 有界阶段链式衔接，不重新初始化 SPI/DMA。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LCD_SetFastSpiChainEnabled(uint8_t enabled)
{
    s_fast_spi_chain_enabled = enabled ? 1U : 0U;
    if (!s_fast_spi_chain_enabled) {
        s_fast_spi_frame_active = 0U;
        s_fast_spi_frame_command_cycles = 0U;
        s_fast_spi_frame_pixel_cycles = 0U;
        s_fast_spi_frame_command_phases = 0U;
        s_fast_spi_frame_pixel_chunks = 0U;
    }
    __DMB();
}

/**
 * @brief 查询 SPI EOT 快速链式是否启用。
 * @return 1 表示生产环境 SPI EOT 有界中断阶段链当前启用；否则返回 0。
 */
uint8_t LCD_IsFastSpiChainEnabled(void) { return s_fast_spi_chain_enabled; }

/**
 * @brief 原子快照 SPI 快速链式的窗口统计。
 * @param out_stats 调用者提供的统计输出结构指针；函数只写快照，不保存该指针。
 */
void LCD_GetFastSpiStats(LCD_FastSpiStats *out_stats)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    if (out_stats == NULL) return;
    primask = lcd_enter_critical();
    out_stats->enabled = s_fast_spi_chain_enabled;
    out_stats->active = s_fast_spi_frame_active;
    out_stats->reserved = 0U;
    out_stats->phase_chains = s_fast_spi_phase_chains;
    out_stats->frames_completed = s_fast_spi_frames_completed;
    out_stats->queued_handoffs = s_fast_spi_queued_handoffs;
    out_stats->errors = s_fast_spi_errors;
    out_stats->frame_cycles_total = s_fast_spi_frame_cycles_total;
    out_stats->frame_cycles_max = s_fast_spi_frame_cycles_max;
    out_stats->command_cycles_total = s_fast_spi_command_cycles_total;
    out_stats->pixel_cycles_total = s_fast_spi_pixel_cycles_total;
    out_stats->command_phases_completed = s_fast_spi_command_phases_completed;
    out_stats->pixel_chunks_completed = s_fast_spi_pixel_chunks_completed;
    lcd_exit_critical(primask);
}

/**
 * @brief 读取 SPI5 内核/baud/DMA 打包/FIFO/突发及错误计数的运行时真值。
 * @param out_stats 调用者提供的统计输出结构指针；函数只写快照，不保存该指针。
 */
void LCD_GetSpiBusStats(LCD_SpiBusStats *out_stats)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`mem_bytes`：SPI5 TX DMA 的内存侧访问宽度，单位字节；由 `MemDataAlignment` 运行时解码。 */
    uint32_t mem_bytes = 0U;
    /* 局部变量：`periph_bytes`：SPI5 TX DMA 的外设侧访问宽度，单位字节；在当前 8-位 SPI + 32-位 TXDR 打包供数下应为 4。 */
    uint32_t periph_bytes = 0U;
    /* 局部变量：`txdma`：SPI5 TX 所绑定的 DMA 句柄借用指针；配置真值来自 CubeMX 生成的 `hspi5.hdmatx`，本函数只读其对齐/FIFO/突发配置。 */
    DMA_HandleTypeDef *txdma = LCD_SPI_HANDLE.hdmatx;
    if (out_stats == NULL) return;

    /* 阶段-17 只做回读诊断；SPI/DMA 固定硬件配置唯一归 `.ioc`/CubeMX 管理，本驱动不建立第二套寄存器真值。 */
    lcd_refresh_spi_clock_stats();
    if (txdma != NULL) {
        mem_bytes = lcd_dma_mem_data_bytes(txdma->Init.MemDataAlignment);
        periph_bytes = lcd_dma_periph_data_bytes(txdma->Init.PeriphDataAlignment);
    }

    primask = lcd_enter_critical();
    out_stats->kernel_hz = s_spi_kernel_hz;
    out_stats->baud_hz = s_spi_baud_hz;
    out_stats->spi_fifo_threshold_data = ((LCD_SPI_HANDLE.Instance->CFG1 & SPI_CFG1_FTHLV) >> SPI_CFG1_FTHLV_Pos) + 1U;
    out_stats->dma_mem_data_bytes = mem_bytes;
    out_stats->dma_periph_data_bytes = periph_bytes;
    /* 对 H7 SPI TX 打包，DMA peripheral 访问宽度就是写 TXDR 的宽度。`DSIZE=8`、`PSIZE=32` 时，一次 DMA write 携带 4 个 SPI 帧。
     * `MemDataAlignment` 仍单独报告，因为 HAL 在 `HAL_SPI_Transmit_DMA()` 中会用它换算 DMA NDTR，二者不能混为一个字段。 */
    out_stats->dma_packing_factor = (periph_bytes >= 1U) ? periph_bytes : 0U;
    out_stats->dma_fifo_enabled = (txdma != NULL && txdma->Init.FIFOMode == DMA_FIFOMODE_ENABLE) ? 1U : 0U;
    out_stats->dma_fifo_threshold = (txdma != NULL) ? txdma->Init.FIFOThreshold : 0U;
    out_stats->dma_mem_burst = (txdma != NULL) ? lcd_dma_mem_burst_len(txdma->Init.MemBurst) : 0U;
    out_stats->dma_periph_burst = (txdma != NULL) ? lcd_dma_periph_burst_len(txdma->Init.PeriphBurst) : 0U;
    out_stats->hal_error_count = s_spi_hal_error_count;
    out_stats->hal_error_last = s_spi_hal_error_last;
    out_stats->dma_error_count = s_spi_dma_error_count;
    out_stats->dma_error_last = s_spi_dma_error_last;
    lcd_exit_critical(primask);
}

/**
 * @brief 清零 SPI 快速链式窗口统计，但不改变正在进行的事务和配置。
 */
void LCD_ResetFastSpiWindowStats(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = lcd_enter_critical();
    /* 如果在一帧已经正在传输时才启用时序模式，则刻意不把这半帧纳入统计；
     * 下一帧会在 `lcd_try_present_internal_frame()` 中重新建立干净的 DWT 起点，保证窗口首帧完整。 */
    s_fast_spi_frame_active = 0U;
    s_fast_spi_phase_chains = 0U;
    s_fast_spi_frames_completed = 0U;
    s_fast_spi_queued_handoffs = 0U;
    s_fast_spi_errors = 0U;
    s_fast_spi_frame_started_cycles = 0U;
    s_fast_spi_frame_cycles_total = 0ULL;
    s_fast_spi_frame_cycles_max = 0U;
    s_fast_spi_phase_started_cycles = 0U;
    s_fast_spi_frame_command_cycles = 0U;
    s_fast_spi_frame_pixel_cycles = 0U;
    s_fast_spi_frame_command_phases = 0U;
    s_fast_spi_frame_pixel_chunks = 0U;
    s_fast_spi_command_cycles_total = 0ULL;
    s_fast_spi_pixel_cycles_total = 0ULL;
    s_fast_spi_command_phases_completed = 0U;
    s_fast_spi_pixel_chunks_completed = 0U;
    lcd_exit_critical(primask);
}

/** 返回当前事务是否已经进入像素DMA阶段；供应用层安排“像素DMA与下一帧CPU绘制”重叠。 */
uint8_t LCD_IsPixelTransferActive(void)
{
    return (uint8_t)((s_dma_busy != 0U && s_dma_phase == LCD_DMA_PHASE_PIXELS) ? 1U : 0U);
}

/** 判断指定缓冲区是否正被活动 DMA 事务持有。
 * @param index 要查询的 LCD 内建帧缓冲索引；0/1 以外直接返回“未占用”。
 */
uint8_t LCD_IsFrameBufferInUse(uint8_t index)
{
    if (index >= 2U) return 0U;
    return (uint8_t)(((s_dma_busy && s_active_frame_index == index) ||
                      (s_queued_frame_valid && s_queued_frame_index == index)) ? 1U : 0U);
}

/**
 * @brief 在主循环上下文把 SPI DMA DONE/错误事件转换为状态机动作。
 * @param event ISR 事件邮箱的事件快照；只允许 `LCD_IRQ_EVENT_DONE` 或 `LCD_IRQ_EVENT_ERROR`。
 * @return 1=事件已消费；0=无事件/无需动作。
 * @details 默认路径中，错误走统一中止；DONE 只推进到下一阶段，再由 LCD_Service() 启动后续 DMA。
 * 阶段-15/17 SPI-FAST 是受限例外（生产环境 LVGL 移植层默认自动启用）：HAL EOT 已把句柄收回就绪后，回调只做有界阶段状态维护
 * 并立即启动下一笔非阻塞 DMA；仍禁止在 IRQ 中做 DMA2D/缓存/malloc/re-初始化/阻塞恢复。
 */
static uint8_t lcd_process_irq_event(LCD_IrqEvent event)
{
    /* 局部变量：`error`：当前错误码/错误状态临时值，用于本轮判定或记账。 */
    LCD_Error error;

    /* 错误在整个事务生命周期内独立保持持续锁存；这样即使主循环刚取走 DONE、随后错误 IRQ 才更新事件邮箱，
     * 事务释放阶段仍能看到已经发生过错误，封住 DONE/错误交错竞态。 */
    if (s_irq_error_latched || event == LCD_IRQ_EVENT_ERROR) {
        lcd_abort_transaction(LCD_ERROR_SPI);
        return 1U;
    }
    if (event == LCD_IRQ_EVENT_DONE) {
        /* 局部变量：`advance`：当前 DMA 阶段完成后的状态机推进结果：0=异常，1=还有下一阶段，2=整帧事务完成。 */
        uint8_t advance = lcd_advance_phase_after_completion();
        if (advance == 0U) {
            lcd_abort_transaction(LCD_ERROR_SPI);
            return 1U;
        }
        if (advance == 2U) {
            /* `lcd_release_transaction()` 会在清除忙的同一临界区再次检查持续锁存错误，
             * 从而同时封住最后一个 DONE -> 释放之间的错误到达窗口。 */
            (void)lcd_release_transaction(1U, 0U);
            (void)lcd_try_start_queued_frame(0U);
            return 1U;
        }
        if (s_irq_error_latched) {
            lcd_abort_transaction(LCD_ERROR_SPI);
            return 1U;
        }
        error = lcd_start_current_phase();
        if (error != LCD_ERROR_NONE) lcd_abort_transaction(error);
        return 1U;
    }
    return 0U;
}

/**
 * @brief LCD 状态机唯一的主循环推进点。
 * @details 处理回调事件、检测阶段超时、启动下一阶段。应频繁调用且快速返回。
 */
void LCD_Service(void)
{
    /* 局部变量：`event`：从 ISR 事件邮箱原子取出的事件快照；取出后事件邮箱清空，主循环独占处理该事件。 */
    LCD_IrqEvent event;

    if (!s_dma_busy) {
        /* 单深度流水线的稳定不变量是“空闲 => no 已排队帧”。正常快速/原生完成路径都会在
         * 发布后立即交接；这里保留一个零成本异常自愈门：若未来某条罕见错误/时序路径留下
         * 空闲+已排队，就由主循环重新启动它，而不是让 LVGL 永久看到队列 occupied。健康路径不进入。 */
        if (s_queued_frame_valid) (void)lcd_try_start_queued_frame(0U);
        return;
    }

    /* “真实完成/错误事件”优先于软件超时。如果第一次事件快照之后刚好跨过超时阈值，则在判超时前再取一次事件快照，
     * 避免刚到达的 DONE/错误被误转换成超时。 */
    event = lcd_take_irq_event();
    if (lcd_process_irq_event(event)) return;

    if ((HAL_GetTick() - s_phase_started_ms) > LCD_DMA_TIMEOUT_MS) {
        event = lcd_take_irq_event();
        if (lcd_process_irq_event(event)) return;
        lcd_abort_transaction(LCD_ERROR_TIMEOUT);
    }
}

/** 返回最近一次 LCD 错误类型，不清零错误状态。 */
LCD_Error LCD_GetLastError(void) { return s_last_error; }
/** 返回累计错误次数，用于状态/LCD 页面长期诊断。 */
uint32_t LCD_GetErrorCount(void) { return s_error_count; }
/** 返回成功完成整帧事务的累计帧数。 */
uint32_t LCD_GetPresentedFrameCount(void) { return s_presented_frames; }

/** 整帧按预交换后的 wire565 连续写入；纯 CPU 绘图，不启动 DMA。
 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 */
void LCD_FrameClear(uint16_t *frame, uint16_t color565)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`wire`：输入 RGB565 颜色转换成 ST7789 线上字节序后的 16 位像素值。 */
    uint16_t wire = lcd_wire565(color565);

    if (frame == NULL) return;

    /* `lcd_store_pixel_pair()` 用定长 memcpy 表达 32 位成对写，不依赖指针类型穿透；
     * 4 字节对齐时 ArmClang 可直接形成单次字写入，半字对齐时也保持标准 C 合法。 */
    if ((((uintptr_t)frame) & (sizeof(uint32_t) - 1U)) == 0U) {
        /* 局部变量：`pairs`：整屏像素按每次写两个像素计算得到的 32 位批量写次数。 */
        uint32_t pairs = LCD_PIXELS / 2U;
        /* 局部变量：`packed`：两个相同线序 RGB565 像素拼成的 32 位值，用于加速整屏清色。 */
        uint32_t packed = (uint32_t)wire | ((uint32_t)wire << 16U);
        for (i = 0U; i < pairs; ++i) lcd_store_pixel_pair(&frame[i * 2U], packed);
        if ((LCD_PIXELS & 1U) != 0U) frame[LCD_PIXELS - 1U] = wire;
    } else {
        for (i = 0U; i < LCD_PIXELS; ++i) frame[i] = wire;
    }
}

/** 逻辑 RGB565 单像素写入，内部转换为线序字节顺序。
 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x 目标 X 像素坐标；允许越界，底层会裁剪。
 * @param y 目标 Y 像素坐标；允许越界，底层会裁剪。
 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 */
void LCD_FramePutPixel(uint16_t *frame, int32_t x, int32_t y, uint16_t color565)
{
    lcd_store_wire_pixel(frame, x, y, lcd_wire565(color565));
}

/** 把帧缓冲中的线序 16位值恢复为逻辑 RGB565；字节交换本身是对称操作。
 * @param wire565 已转换为 SPI 内存线序的 RGB565 半字。
 */
static uint16_t lcd_unwire565(uint16_t wire565)
{
    return (uint16_t)((wire565 << 8U) | (wire565 >> 8U));
}

/**
 * @brief 精确计算 `round(value / 255)`，供 RGB565 透明度混合热路径使用。
 * @param value 已完成通道乘加后的非负整数；当前调用范围保证乘加不会溢出 uint32_t。
 * @details 使用常数乘法/移位替代通用整数除法，减少 Cortex-M7 每像素混合开销。
 */
static uint32_t lcd_div255_round(uint32_t value)
{
    return ((value + 128U) * 257U) >> 16U;
}

/** AA 热路径内部版本：前景 R/G/B 与线序值由调用者预计算，避免每个覆盖像素重复拆色。
 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x 目标 X 像素坐标；允许越界，底层会裁剪。
 * @param y 目标 Y 像素坐标；允许越界，底层会裁剪。
 * @param foreground_wire 已预交换为帧缓冲线序的前景 RGB565。
 * @param fr 前景红色通道，5-位值 0..31。
 * @param fg 前景绿色通道，6-位值 0..63。
 * @param fb 前景蓝色通道，5-位值 0..31。
 * @param alpha 前景不透明度：0=完全透明，255=完全覆盖。
 */
static void lcd_blend_pixel_prepared(uint16_t *frame, int32_t x, int32_t y,
                                     uint16_t foreground_wire,
                                     uint32_t fr, uint32_t fg, uint32_t fb, uint8_t alpha)
{
    /* 局部变量：`index`：当前数组/帧/场景下标；进入数组前应已经过范围约束。 */
    uint32_t index;
    /* 局部变量：`bg`：目标帧缓冲当前像素的线序 RGB565 原值，混合前先读取并还原各颜色分量。 */
    uint16_t bg;
    /* 局部变量：`inv`：背景权重 `255-alpha`，与前景透明度一起完成 RGB565 三通道的整数线性混合。 */
    uint32_t inv;

    /* 局部变量：`br`：背景像素解码后的红色分量；同一声明中的 `bgc/bb` 分别为绿色和蓝色分量。 */
    uint32_t br, bgc, bb;
    /* 局部变量：`out`：前景按透明度与背景混合后重新编码得到的最终线序 RGB565 像素。 */
    uint16_t out;

    if (x < 0 || y < 0 || x >= (int32_t)LCD_WIDTH || y >= (int32_t)LCD_HEIGHT || alpha == 0U) return;
    index = (uint32_t)y * LCD_WIDTH + (uint32_t)x;
    if (alpha == 255U) {
        frame[index] = foreground_wire;
        return;
    }

    bg = lcd_unwire565(frame[index]);
    inv = 255U - alpha;
    br = (bg >> 11U) & 0x1FU;
    bgc = (bg >> 5U) & 0x3FU;
    bb = bg & 0x1FU;
    fr = lcd_div255_round(fr * alpha + br * inv);
    fg = lcd_div255_round(fg * alpha + bgc * inv);
    fb = lcd_div255_round(fb * alpha + bb * inv);
    out = (uint16_t)((fr << 11U) | (fg << 5U) | fb);
    frame[index] = lcd_wire565(out);
}

/**
 * @brief 单像素 RGB565 透明度混合。
 * @details 采用整数运算分别混合 5/6/5 位通道；透明度=0/255 有快速路径。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x 目标 X 像素坐标；允许越界，底层会裁剪。
 * @param y 目标 Y 像素坐标；允许越界，底层会裁剪。
 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 * @param alpha 前景不透明度：0=完全透明，255=完全覆盖。
 */
void LCD_FrameBlendPixel(uint16_t *frame, int32_t x, int32_t y,
                         uint16_t color565, uint8_t alpha)
{
    /* 局部变量：`fr`：前景 RGB565 解码后的红色分量；同一段代码中的 `fg/fb` 分别保存绿色和蓝色分量。 */
    uint32_t fr;
    /* 局部变量：`fg`：前景 RGB565 解码后的绿色分量。 */
    uint32_t fg;
    /* 局部变量：`fb`：前景 RGB565 解码后的蓝色分量。 */
    uint32_t fb;

    if (frame == NULL) return;
    fr = (color565 >> 11U) & 0x1FU;
    fg = (color565 >> 5U) & 0x3FU;
    fb = color565 & 0x1FU;
    lcd_blend_pixel_prepared(frame, x, y, lcd_wire565(color565), fr, fg, fb, alpha);
}

/**
 * @brief 软件填充矩形。
 * @details 会先裁剪到逻辑屏幕范围，再以 wire565 连续写帧缓冲；不与 DMA 同步，
 * 调用方必须保证该帧缓冲当前不在 LCD_IsFrameBufferInUse() 状态。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x 目标 X 像素坐标；允许越界，底层会裁剪。
 * @param y 目标 Y 像素坐标；允许越界，底层会裁剪。
 * @param width 当前逻辑宽度，通常单位为像素；用于裁剪、投影或地址步长计算。
 * @param height 当前逻辑高度，通常单位为像素；用于裁剪、投影或页面布局计算。
 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 */
void LCD_FrameFillRect(uint16_t *frame, int32_t x, int32_t y,
                       int32_t width, int32_t height, uint16_t color565)
{
    /* 局部变量：`left`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t left = x;
    /* 局部变量：`top`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t top = y;
    /* 局部变量：`right`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t right;
    /* 局部变量：`bottom`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t bottom;
    /* 局部变量：`yy`：当前正在填充的目标行 Y 坐标，单位像素。 */
    int32_t yy;
    /* 局部变量：`wire`：矩形填充颜色转换后的线序 RGB565 16 位值。 */
    uint16_t wire;
    /* 局部变量：`packed`：两个相同填充像素拼成的 32 位批量写值，用于对齐快速填充。 */
    uint32_t packed;

    if (frame == NULL || width <= 0 || height <= 0) return;
    right = left + (int64_t)width;
    bottom = top + (int64_t)height;
    if (right <= 0 || bottom <= 0 || left >= LCD_WIDTH || top >= LCD_HEIGHT) return;
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > LCD_WIDTH) right = LCD_WIDTH;
    if (bottom > LCD_HEIGHT) bottom = LCD_HEIGHT;
    wire = lcd_wire565(color565);
    packed = (uint32_t)wire | ((uint32_t)wire << 16U);

    for (yy = (int32_t)top; yy < (int32_t)bottom; ++yy) {
        /* 局部变量：`base`：当前裁剪扫描行左端像素在一维帧缓冲中的线性下标。 */
        uint32_t base = (uint32_t)yy * LCD_WIDTH + (uint32_t)left;
        /* 局部变量：`pixels`：当前任务/区域覆盖的像素数量。 */
        uint32_t pixels = (uint32_t)(right - left);
        /* 局部变量：`dst`：当前矩形扫描行中第一个待填充像素的目标指针；只在该行裁剪后的 `[left,right)` 范围内递增。 */
        uint16_t *dst = &frame[base];

        /* 若起点落在奇数像素，先写1个16位使后续指针4-字节对齐；中段用32位成对写。 */
        if ((((uintptr_t)dst) & 3U) != 0U && pixels != 0U) {
            *dst++ = wire;
            --pixels;
        }
        {
            /* 局部变量：`pair_count`：当前扫描行剩余像素中可用 32 位打包写入成对写入的像素对数量。 */
            uint32_t pair_count = pixels / 2U;
            /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
            uint32_t i;
            for (i = 0U; i < pair_count; ++i) lcd_store_pixel_pair(&dst[i * 2U], packed);
            dst += pair_count * 2U;
            pixels -= pair_count * 2U;
        }
        if (pixels != 0U) *dst = wire;
    }
}

/**
 * @brief 线序 RGB565 图像位块搬运；为 DCMI 摄像头帧提供零颜色转换的 CPU 复制路径。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param dst_x 源图像左上角映射到 LCD 的目标 X；允许为负并自动裁剪。
 * @param dst_y 源图像左上角映射到 LCD 的目标 Y；允许为负并自动裁剪。
 * @param wire_pixels RGB565 像素源，内容已经是 LCD/SPI 线序；调用期间只读借用。
 * @param src_width 源图像每个有效行的可见像素数。
 * @param src_height 源图像有效行数。
 * @param src_stride_pixels 源相邻两行起点之间的像素跨度，必须 `>= src_width`。
 */
void LCD_FrameBlitWireRGB565(uint16_t *frame, int32_t dst_x, int32_t dst_y,
                             const void *wire_pixels, uint16_t src_width, uint16_t src_height,
                             uint16_t src_stride_pixels)
{
    /* 局部变量：`src`：经 16 位对齐检查后的外部线序-RGB565 源图像指针；本函数只读借用，不取得所有权。 */
    const uint16_t *src;
    /* 局部变量：`left`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t left = (int64_t)dst_x;
    /* 局部变量：`top`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t top = (int64_t)dst_y;
    /* 局部变量：`right`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t right;
    /* 局部变量：`bottom`：当前绘图区域的边界/中心坐标，单位像素。 */
    int64_t bottom;
    /* 局部变量：`sx0`：裁剪后实际复制区域在源图像中的起始 X 坐标，单位像素。 */
    uint32_t sx0;
    /* 局部变量：`sy0`：裁剪后实际复制区域在源图像中的起始 Y 坐标，单位像素。 */
    uint32_t sy0;
    /* 局部变量：`dx0`：裁剪后实际复制区域在目标帧缓冲中的起始 X 坐标，单位像素。 */
    uint32_t dx0;
    /* 局部变量：`dy0`：裁剪后实际复制区域在目标帧缓冲中的起始 Y 坐标，单位像素。 */
    uint32_t dy0;
    /* 局部变量：`copy_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
    uint32_t copy_w;
    /* 局部变量：`copy_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    uint32_t copy_h;
    /* 局部变量：`row`：当前二维缓冲区的行下标；仅用于本次循环寻址。 */
    uint32_t row;
    /* 局部变量：`dst_start`：目标 LCD 帧缓冲内存区间的首地址，用于与源图像区间做重叠判定。 */
    uintptr_t dst_start;
    /* 局部变量：`dst_end`：目标 LCD 帧缓冲内存区间的尾后地址；计算前先做地址回绕保护。 */
    uintptr_t dst_end;
    /* 局部变量：`src_start`：外部源图像内存区间的首地址，仅用于边界/重叠检查。 */
    uintptr_t src_start;
    /* 局部变量：`src_end`：按步幅计算出的源图像有效足迹尾后地址，用于拒绝地址回绕和原地重叠变换。 */
    uintptr_t src_end;
    /* 局部变量：`src_span_pixels`：从源首像素到最后一个有效像素所覆盖的总像素跨度，包含行间步幅空洞。 */
    uint64_t src_span_pixels;
    /* 局部变量：`src_span_bytes`：源图像从首像素到最后一个有效像素的完整内存足迹字节数，包含行步幅产生的空洞；用于地址回绕和重叠检查。 */
    uint64_t src_span_bytes;

    if (frame == NULL || wire_pixels == NULL || src_width == 0U || src_height == 0U ||
        src_stride_pixels < src_width) return;

    /* 每个源像素都会按一个 `uint16_t` 读取。当前摄像头缓冲具有更强的 32 字节对齐，但该函数是公开 BSP 接口，
     * 因此必须显式拒绝奇数字节地址，避免未来其它调用者触发未对齐 half字/FMC 访问。 */
    if ((((uintptr_t)wire_pixels) & (sizeof(uint16_t) - 1U)) != 0U) return;
    src = (const uint16_t *)wire_pixels;

    /* 该 API 是“外部线序图像 -> LCD 帧缓冲”的复制接口，不支持原地/重叠位块搬运。
     * 明确拒绝重叠后，下面可以按对齐条件选择 32-位 pair 或 16-位访问，而无需依赖 memmove
     * 对任意 FMC 地址的内部访问宽度策略。计算源实际覆盖到最后一个有效像素，而不是简单步幅*height。 */
    src_span_pixels = (uint64_t)(src_height - 1U) * (uint64_t)src_stride_pixels + (uint64_t)src_width;
    src_span_bytes = src_span_pixels * sizeof(uint16_t);
    src_start = (uintptr_t)wire_pixels;
    dst_start = (uintptr_t)frame;
    if (src_span_bytes > (uint64_t)UINTPTR_MAX ||
        src_start > UINTPTR_MAX - (uintptr_t)src_span_bytes ||
        dst_start > UINTPTR_MAX - (uintptr_t)LCD_FRAME_BYTES) return;
    src_end = src_start + (uintptr_t)src_span_bytes;
    dst_end = dst_start + (uintptr_t)LCD_FRAME_BYTES;
    if (src_start < dst_end && src_end > dst_start) return;

    /* 整个裁剪计算统一提升到 `int64_t`。旧版 `-dst_x` / `dst_x+copy_w` 在公开接口收到 INT32_MIN/INT32_MAX
     * 等极端输入时存在 C 有符号溢出未定义行为；正常摄像头坐标虽很小，公开 BSP 仍必须对任意合法类型输入保持定义良好。 */
    right = left + (int64_t)src_width;
    bottom = top + (int64_t)src_height;
    if (right <= 0 || bottom <= 0 || left >= (int64_t)LCD_WIDTH || top >= (int64_t)LCD_HEIGHT) return;

    sx0 = (left < 0) ? (uint32_t)(-left) : 0U;
    sy0 = (top < 0) ? (uint32_t)(-top) : 0U;
    dx0 = (left < 0) ? 0U : (uint32_t)left;
    dy0 = (top < 0) ? 0U : (uint32_t)top;
    if (right > (int64_t)LCD_WIDTH) right = (int64_t)LCD_WIDTH;
    if (bottom > (int64_t)LCD_HEIGHT) bottom = (int64_t)LCD_HEIGHT;
    copy_w = (uint32_t)(right - (int64_t)dx0);
    copy_h = (uint32_t)(bottom - (int64_t)dy0);
    if (copy_w == 0U || copy_h == 0U || sx0 >= src_width || sy0 >= src_height) return;

    for (row = 0U; row < copy_h; ++row) {
        /* 局部变量：`srow`：裁剪后当前源行的起始像素指针；只读借用 caller 的线序 RGB565 源图像。 */
        const uint16_t *srow = src + (sy0 + row) * (uint32_t)src_stride_pixels + sx0;
        /* 局部变量：`drow`：当前目标 LCD 帧缓冲行的写入起点；已包含裁剪后的目标 X/Y 偏移。 */
        uint16_t *drow = frame + (dy0 + row) * LCD_WIDTH + dx0;
        lcd_copy_wire_row(drow, srow, copy_w);
    }
}

/**
 * @brief 线序 RGB565 顺时针90度分块式旋转；用于 320x240 摄像头自动铺满 240x320 LCD。
 *
 * @details 8x8 小块的目的不是“复杂化算法”，而是同时照顾两类内存：摄像头缓冲区位于
 * 不可缓存 SDRAM，适合按行顺序读取；LCD帧缓冲位于可缓存 SDRAM，适合成小段连续写。
 * 先把最多128B 小块顺序读到栈上，再按目标行写回，比整帧直接做大跨度列访问更稳定。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param wire_pixels RGB565 像素源，内容已经是 LCD/SPI 线序；调用期间只读借用。
 * @param src_width 旋转前源图像宽度；当前路径要求等于 `LCD_HEIGHT`。
 * @param src_height 旋转前源图像高度；当前路径要求等于 `LCD_WIDTH`。
 * @param src_stride_pixels 源相邻两行起点之间的像素跨度，必须 `>= src_width`。
 */
void LCD_FrameBlitWireRGB565Rotate90CW(uint16_t *frame, const void *wire_pixels,
                                       uint16_t src_width, uint16_t src_height,
                                       uint16_t src_stride_pixels)
{
    enum { TILE = 8 };
    /* 局部变量：`tile`：8×8 的栈上旋转暂存块；先按源图像行连续读取，再按旋转后的目标行顺序写回，避免直接跨列访问外部源。 */
    uint16_t tile[TILE][TILE];
    /* 局部变量：`src`：经 16 位对齐检查后的外部线序-RGB565 源图像指针；本函数只读借用，不取得所有权。 */
    const uint16_t *src;
    /* 局部变量：`sy0`：90° 顺时针旋转位块搬运当前图块在源图像中的起始 Y 坐标。 */
    uint32_t sy0;
    /* 局部变量：`sx0`：90° 顺时针旋转位块搬运当前图块在源图像中的起始 X 坐标。 */
    uint32_t sx0;
    /* 局部变量：`dst_start`：目标 LCD 帧缓冲内存区间的首地址，用于与源图像区间做重叠判定。 */
    uintptr_t dst_start;
    /* 局部变量：`dst_end`：目标 LCD 帧缓冲内存区间的尾后地址；计算前先做地址回绕保护。 */
    uintptr_t dst_end;
    /* 局部变量：`src_start`：外部源图像内存区间的首地址，仅用于边界/重叠检查。 */
    uintptr_t src_start;
    /* 局部变量：`src_end`：按步幅计算出的源图像有效足迹尾后地址，用于拒绝地址回绕和原地重叠变换。 */
    uintptr_t src_end;
    /* 局部变量：`src_span_pixels`：从源首像素到最后一个有效像素所覆盖的总像素跨度，包含行间步幅空洞。 */
    uint64_t src_span_pixels;
    /* 局部变量：`src_span_bytes`：源图像从首像素到最后一个有效像素的完整内存足迹字节数，包含行步幅产生的空洞；用于地址回绕和重叠检查。 */
    uint64_t src_span_bytes;

    if (frame == NULL || wire_pixels == NULL || src_width == 0U || src_height == 0U ||
        src_stride_pixels < src_width) return;
    if ((((uintptr_t)wire_pixels) & (sizeof(uint16_t) - 1U)) != 0U) return;
    src = (const uint16_t *)wire_pixels;
    if ((uint32_t)src_height != (uint32_t)LCD_WIDTH ||
        (uint32_t)src_width != (uint32_t)LCD_HEIGHT) return;

    /* 与直接位块搬运 API 一样，rotate90 是“外部图像 -> 帧缓冲”的复制/变换原语，不支持原地变换。
     * tiled 算法会在较早目标块已写入后继续读取后续源块；如果源/目标地址范围重叠，
     * 就可能悄悄覆盖尚未读取的源像素，产生自腐蚀。因此入口必须先拒绝任何重叠内存区间。 */
    src_span_pixels = (uint64_t)(src_height - 1U) * (uint64_t)src_stride_pixels + (uint64_t)src_width;
    src_span_bytes = src_span_pixels * sizeof(uint16_t);
    src_start = (uintptr_t)wire_pixels;
    dst_start = (uintptr_t)frame;
    if (src_span_bytes > (uint64_t)UINTPTR_MAX ||
        src_start > UINTPTR_MAX - (uintptr_t)src_span_bytes ||
        dst_start > UINTPTR_MAX - (uintptr_t)LCD_FRAME_BYTES) return;
    src_end = src_start + (uintptr_t)src_span_bytes;
    dst_end = dst_start + (uintptr_t)LCD_FRAME_BYTES;
    if (src_start < dst_end && src_end > dst_start) return;

    for (sy0 = 0U; sy0 < src_height; sy0 += TILE) {
        /* 局部变量：`th`：当前旋转图块的实际高度，单位像素；位于源图像底部时会小于固定图块。 */
        uint32_t th = ((uint32_t)src_height - sy0 > TILE) ? TILE : ((uint32_t)src_height - sy0);
        for (sx0 = 0U; sx0 < src_width; sx0 += TILE) {
            /* 局部变量：`tw`：当前旋转图块的实际宽度，单位像素；位于源图像右侧时会小于固定图块。 */
            uint32_t tw = ((uint32_t)src_width - sx0 > TILE) ? TILE : ((uint32_t)src_width - sx0);
            /* 局部变量：`ty`：把源图块行搬入片内临时图块缓冲区时的 Y 下标。 */
            uint32_t ty;
            /* 局部变量：`tx`：当前旋转图块内的源 X 下标；先用于搬入片内图块，再作为目标行选择器完成 90° 顺时针映射。 */
            uint32_t tx;

            /* 源按行连续读：对 NC SDRAM 友好。 */
            for (ty = 0U; ty < th; ++ty) {
                /* 局部变量：`srow`：当前 8×8 旋转图块对应的源图像行首；按行连续读取 NC 摄像头 SDRAM。 */
                const uint16_t *srow = src + (sy0 + ty) * src_stride_pixels + sx0;
                for (tx = 0U; tx < tw; ++tx) tile[ty][tx] = srow[tx];
            }

            /* 顺时针90度映射：dst_x=src_h-1-src_y，dst_y=src_x。相邻两个目标像素仍
             * 用 alias-safe 的 4 字节定长复制成对落盘，避免旋转热路径重新引入类型穿透。 */
            for (tx = 0U; tx < tw; ++tx) {
                /* 局部变量：`drow`：当前源 X 列旋转后对应的目标 LCD 行首；后续从 `dx0` 起连续写入图块像素。 */
                uint16_t *drow = frame + (sx0 + tx) * LCD_WIDTH;
                /* 局部变量：`dx0`：该源图块顺时针旋转后在目标图像中的起始 X 坐标。 */
                uint32_t dx0 = (uint32_t)src_height - (sy0 + th);
                /* 局部变量：`r`：旋转后按目标行输出图块数据时的行计数。 */
                uint32_t r = 0U;
                /* 局部变量：`dst`：当前旋转输出行的首个目标像素指针；随后只在当前图块映射出的连续区间内递增。 */
                uint16_t *dst = &drow[dx0];

                while ((r + 1U) < th) {
                    /* 局部变量：`ty_hi`：一次 32 位打包写中第一个源像素对应的图块 Y 下标。 */
                    uint32_t ty_hi = th - 1U - r;
                    /* 局部变量：`ty_lo`：一次 32 位打包写中第二个源像素对应的图块 Y 下标。 */
                    uint32_t ty_lo = ty_hi - 1U;
                    /* 局部变量：`packed`：旋转后相邻两个目标像素按线序顺序拼成的 32 位写入值。 */
                    uint32_t packed = (uint32_t)tile[ty_hi][tx] | ((uint32_t)tile[ty_lo][tx] << 16U);
                    lcd_store_pixel_pair(&dst[r], packed);
                    r += 2U;
                }
                if (r < th) dst[r] = tile[th - 1U - r][tx];
            }
        }
    }
}

/**
 * @brief Bresenham 线段算法使用的 int32 绝对值辅助函数。
 * @param value 两个已经裁剪/限制的屏幕坐标之差；调用路径保证不可能等于 INT32_MIN。
 */
static int32_t lcd_abs32(int32_t value) { return (value < 0) ? -value : value; }

/**
 * @brief 软件绘制线段。
 * @details 使用整数误差累加算法，避免浮点开销；每个像素最终走 lcd_store_wire_pixel()
 * 做边界保护，因此线段部分越界也不会写出帧缓冲。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x0 几何对象第一个X端点；函数内部可能复制后裁剪，不回写调用者变量。
 * @param y0 几何对象第一个Y端点；函数内部可能复制后裁剪，不回写调用者变量。
 * @param x1 几何对象第二个X端点；参与斜率、长度和裁剪计算。
 * @param y1 几何对象第二个Y端点；参与斜率、长度和裁剪计算。
 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 */
void LCD_FrameDrawLine(uint16_t *frame, int32_t x0, int32_t y0,
                       int32_t x1, int32_t y1, uint16_t color565)
{

    /* 局部变量：`dx/sx/dy/sy/err`：Bresenham 线算法状态；`dx/dy` 为两轴绝对跨度（`dy` 取负以统一误差公式），`sx/sy` 为端点方向步进 ±1，`err` 为当前累计误差。 */
    int32_t dx, sx, dy, sy, err;
    /* 局部变量：`wire`：线条颜色转换后的线序 RGB565 值；在完全位于屏幕内的快速路径中直接写帧缓冲。 */
    uint16_t wire;
    /* 局部变量：`fully_inside`：线段两个端点及整个包围范围是否完全位于帧缓冲内的布尔判定；为真时可跳过逐像素边界检查。 */
    uint8_t fully_inside;

    if (frame == NULL) return;
    if (x0 < INT16_MIN || x0 > INT16_MAX || y0 < INT16_MIN || y0 > INT16_MAX ||
        x1 < INT16_MIN || x1 > INT16_MAX || y1 < INT16_MIN || y1 > INT16_MAX) return;
    wire = lcd_wire565(color565);
    fully_inside = (uint8_t)(x0 >= 0 && y0 >= 0 && x1 >= 0 && y1 >= 0 &&
                             x0 < (int32_t)LCD_WIDTH && x1 < (int32_t)LCD_WIDTH &&
                             y0 < (int32_t)LCD_HEIGHT && y1 < (int32_t)LCD_HEIGHT);
    dx = lcd_abs32(x1 - x0); sx = (x0 < x1) ? 1 : -1;
    dy = -lcd_abs32(y1 - y0); sy = (y0 < y1) ? 1 : -1;
    err = dx + dy;
    for (;;) {
        if (fully_inside) frame[(uint32_t)y0 * LCD_WIDTH + (uint32_t)x0] = wire;
        else lcd_store_wire_pixel(frame, x0, y0, wire);
        if (x0 == x1 && y0 == y1) break;
        {
            /* 局部变量：`e2`：Bresenham 当前误差项 `err` 的两倍，用于一次比较决定本轮是否推进 X、Y 或同时推进。 */
            int32_t e2 = err * 2;
            if (e2 >= dy) { err += dy; x0 += sx; }
            if (e2 <= dx) { err += dx; y0 += sy; }
        }
    }
}

/**
 * @brief 完全位于屏幕内的 AA 线快速路径。
 * @details 屏内坐标最大只有 319，`dy*65536` 明确落在 int32_t 范围，因此可用一次 32位
 *          除法求 16.16 gradient；普通 DSP/李萨如轨迹几乎都命中此路径。越界线仍走下面的
 *          int64_t 通用路径，保持极端裁剪坐标安全。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x0 几何对象第一个X端点；函数内部可能复制后裁剪，不回写调用者变量。
 * @param y0 几何对象第一个Y端点；函数内部可能复制后裁剪，不回写调用者变量。
 * @param x1 几何对象第二个X端点；参与斜率、长度和裁剪计算。
 * @param y1 几何对象第二个Y端点；参与斜率、长度和裁剪计算。
 * @param foreground_wire 已预交换为帧缓冲线序的前景 RGB565。
 * @param fr 前景红色通道，5-位值 0..31。
 * @param fg 前景绿色通道，6-位值 0..63。
 * @param fb 前景蓝色通道，5-位值 0..31。
 */
static void lcd_draw_line_aa_inside(uint16_t *frame, int32_t x0, int32_t y0,
                                    int32_t x1, int32_t y1, uint16_t foreground_wire,
                                    uint32_t fr, uint32_t fg, uint32_t fb)
{
    /* 局部变量：`steep`：线段是否属于“陡峭”方向的判定；为真时交换 X/Y 轴，用统一的主轴递增算法绘制。 */
    int32_t steep = (lcd_abs32(y1 - y0) > lcd_abs32(x1 - x0));

    /* 局部变量：`dx/dy/gradient/yfp/x`：屏内 AA 线的主循环状态；`dx/dy` 为端点差，`gradient` 为 16.16 副轴步进，`yfp` 为副轴定点坐标，`x` 为当前主轴像素。 */
    int32_t dx, dy, gradient, yfp, x;
    if (steep) {
        /* 局部变量：`t`：交换端点坐标时使用的整数暂存变量，确保较小主轴坐标始终作为起点。 */
        int32_t t; t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t;
    }
    if (x0 > x1) {
        /* 局部变量：`t`：交换端点坐标时使用的整数暂存变量，确保较小主轴坐标始终作为起点。 */
        int32_t t; t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t;
    }
    dx = x1 - x0;
    dy = y1 - y0;
    gradient = (dy * 65536) / dx;
    yfp = y0 * 65536;
    for (x = x0; x <= x1; ++x) {
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = yfp / 65536;
        /* 局部变量：`frac`：连续相位的小数部分，范围约 0..1，用于周期内插值。 */
        uint32_t frac = ((uint32_t)yfp >> 8U) & 0xFFU;
        /* 局部变量：`a0`：当前主像素的抗锯齿透明度权重，等于 255 减去小数覆盖部分。 */
        uint8_t a0 = (uint8_t)(255U - frac);
        /* 局部变量：`a1`：当前相邻副像素的抗锯齿透明度权重，等于小数覆盖部分。 */
        uint8_t a1 = (uint8_t)frac;
        if (steep) {
            lcd_blend_pixel_prepared(frame, y, x, foreground_wire, fr, fg, fb, a0);
            lcd_blend_pixel_prepared(frame, y + 1, x, foreground_wire, fr, fg, fb, a1);
        } else {
            lcd_blend_pixel_prepared(frame, x, y, foreground_wire, fr, fg, fb, a0);
            lcd_blend_pixel_prepared(frame, x, y + 1, foreground_wire, fr, fg, fb, a1);
        }
        yfp += gradient;
    }
}

/**
 * @brief 抗锯齿线段。
 * @details
 * 先把“较陡”线段交换 X/Y，使主循环始终沿主轴每次前进1像素；副轴
 * 使用 16.16 定点累加。小数部分决定两个相邻像素的透明度。这样不需要浮点，
 * 适合在 Cortex-M7 上大量绘制连续信号轨迹。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x0 几何对象第一个X端点；函数内部可能复制后裁剪，不回写调用者变量。
 * @param y0 几何对象第一个Y端点；函数内部可能复制后裁剪，不回写调用者变量。
 * @param x1 几何对象第二个X端点；参与斜率、长度和裁剪计算。
 * @param y1 几何对象第二个Y端点；参与斜率、长度和裁剪计算。
 * @param color565 逻辑RGB565颜色值；不是可直接假定为SPI线上字节顺序的裸内存值。
 */
void LCD_FrameDrawLineAA(uint16_t *frame, int32_t x0, int32_t y0,
                         int32_t x1, int32_t y1, uint16_t color565)
{
    /* 局部变量：`steep`：抗锯齿线段是否以 Y 为主轴的判定；用于决定是否交换坐标轴。 */
    int32_t steep;

    /* 局部变量：`dx/dy`：规范化坐标轴后的主轴/副轴端点差，单位像素；用于计算通用 AA 线的 16.16 梯度。 */
    int32_t dx, dy;
    /* 局部变量：`gradient`：每前进 1 个主轴像素时副轴增加的 16.16 定点梯度。 */
    int64_t gradient;
    /* 局部变量：`yfp`：当前副轴位置的 16.16 定点累加值；高位给整数像素，小数位决定透明度。 */
    int64_t yfp;
    /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
    int32_t x;
    /* 局部变量：`foreground_wire`：前景线条颜色转换后的线序 RGB565 像素值，供重复混合使用。 */
    uint16_t foreground_wire;

    /* 局部变量：`fr`：前景颜色红色分量；同一声明中的 `fg/fb` 为绿色/蓝色分量，避免循环内重复解码 RGB565。 */
    uint32_t fr, fg, fb;

    if (frame == NULL) return;
    if (x0 < INT16_MIN || x0 > INT16_MAX || y0 < INT16_MIN || y0 > INT16_MAX ||
        x1 < INT16_MIN || x1 > INT16_MAX || y1 < INT16_MIN || y1 > INT16_MAX) return;

    /* 完全水平/垂直线不存在斜边锯齿，直接走整数线，避免每像素两次混合。 */
    if (x0 == x1 || y0 == y1) {
        LCD_FrameDrawLine(frame, x0, y0, x1, y1, color565);
        return;
    }

    foreground_wire = lcd_wire565(color565);
    fr = (color565 >> 11U) & 0x1FU;
    fg = (color565 >> 5U) & 0x3FU;
    fb = color565 & 0x1FU;

    if (x0 >= 0 && y0 >= 0 && x1 >= 0 && y1 >= 0 &&
        x0 < (int32_t)LCD_WIDTH && x1 < (int32_t)LCD_WIDTH &&
        y0 < (int32_t)LCD_HEIGHT && y1 < (int32_t)LCD_HEIGHT) {
        lcd_draw_line_aa_inside(frame, x0, y0, x1, y1, foreground_wire, fr, fg, fb);
        return;
    }

    steep = (lcd_abs32(y1 - y0) > lcd_abs32(x1 - x0));
    if (steep) {
        /* 局部变量：`t`：统一线段方向时交换端点坐标使用的临时整数。 */
        int32_t t;
        t = x0; x0 = y0; y0 = t;
        t = x1; x1 = y1; y1 = t;
    }
    if (x0 > x1) {
        /* 局部变量：`t`：统一线段方向时交换端点坐标使用的临时整数。 */
        int32_t t;
        t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
    }

    dx = x1 - x0;
    dy = y1 - y0;
    gradient = ((int64_t)dy * 65536LL) / (int64_t)dx;
    yfp = (int64_t)y0 * 65536LL;
    for (x = x0; x <= x1; ++x) {
        /* 局部变量：`whole`：16.16 定点副轴坐标的整数像素部分；与 `rem` 一起生成抗锯齿覆盖率。 */
        int64_t whole = yfp / 65536LL;
        /* 局部变量：`rem`：16.16 定点副轴坐标的有符号小数余数；规范化后用于生成相邻两像素透明度。 */
        int64_t rem = yfp % 65536LL;
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y;
        /* 局部变量：`frac`：连续相位的小数部分，范围约 0..1，用于周期内插值。 */
        uint32_t frac;
        /* 局部变量：`a0`：当前主像素的抗锯齿透明度权重。 */
        uint8_t a0;
        /* 局部变量：`a1`：当前相邻副像素的抗锯齿透明度权重，与 `a0` 互补。 */
        uint8_t a1;

        if (rem < 0) { --whole; rem += 65536LL; }
        y = (int32_t)whole;
        frac = (uint32_t)(rem >> 8U) & 0xFFU;
        a0 = (uint8_t)(255U - frac);
        a1 = (uint8_t)frac;
        if (steep) {
            lcd_blend_pixel_prepared(frame, y, x, foreground_wire, fr, fg, fb, a0);
            lcd_blend_pixel_prepared(frame, y + 1, x, foreground_wire, fr, fg, fb, a1);
        } else {
            lcd_blend_pixel_prepared(frame, x, y, foreground_wire, fr, fg, fb, a0);
            lcd_blend_pixel_prepared(frame, x, y + 1, foreground_wire, fr, fg, fb, a1);
        }
        yfp += gradient;
    }
}

/**
 * @brief 使用内置 6x12 ASCII 字库绘制文本。
 * @details opaque=1 时背景也会被写入，适合覆盖旧文字；不透明=0 只写字形前景像素。

 * @param frame 当前由CPU合法持有的LCD帧缓冲指针；函数只在其中绘图，不负责提交DMA，调用期间必须保持CPU所有权。
 * @param x 目标 X 像素坐标；允许越界，底层会裁剪。
 * @param y 目标 Y 像素坐标；允许越界，底层会裁剪。
 * @param text NUL 结尾 ASCII 字符串；非 0x20..0x7E 字符按 `?` 显示。
 * @param foreground565 字形前景逻辑 RGB565。
 * @param background565 `opaque!=0` 时用于填充字形背景的逻辑 RGB565。
 * @param opaque 非零写前景+背景，0 只覆盖字形前景像素。
 */
void LCD_FrameDrawText(uint16_t *frame, int32_t x, int32_t y,
                       const char *text, uint16_t foreground565,
                       uint16_t background565, uint8_t opaque)
{
    /* 局部变量：`cursor`：当前字符绘制的左上角 X 光标，单位像素；每绘制一个 glyph 后按字宽推进。 */
    int32_t cursor = x;
    /* 局部变量：`fg`：文本前景色转换后的线序 RGB565 值。 */
    uint16_t fg = lcd_wire565(foreground565);
    /* 局部变量：`bg`：文本背景色转换后的线序 RGB565 值。 */
    uint16_t bg = lcd_wire565(background565);

    if (frame == NULL || text == NULL) return;
    /* 同一字符串内所有字形共享相同基线 Y。先判断整行文字在垂直方向是否完全不可见，再计算 `y+row`，
     * 这样既减少无效逐像素裁剪，也保证 INT32_MIN/INT32_MAX 等极端输入不会触发有符号溢出。 */
    if (y <= -12 || y >= (int32_t)LCD_HEIGHT) return;
    while (*text != '\0') {
        /* 局部变量：`c`：当前准备绘制的单字节 ASCII 字符；超出可打印范围时会在下方统一替换成 `?`。 */
        uint8_t c = (uint8_t)*text++;
        /* 局部变量：`glyph_index`：可打印 ASCII 字符相对空格 `' '` 的字体表索引；范围固定为 0..94。 */
        uint32_t glyph_index;
        /* 局部变量：`row`：当前二维缓冲区的行下标；仅用于本次循环寻址。 */
        uint32_t row;
        /* 局部变量：`glyph_fully_inside`：当前 glyph 的完整 6×12 像素矩形是否落在帧缓冲内；为真时可省去逐像素裁剪判断。 */
        uint8_t glyph_fully_inside;
        if (c < (uint8_t)' ' || c > (uint8_t)'~') c = (uint8_t)'?';
        if (cursor >= (int32_t)LCD_WIDTH) break;
        /* 宽度为 6 像素的字形若最右端仍小于 0，则整字完全不可见。直接跳过可避免对很大的负 X 做无意义逐像素裁剪，
         * 同时当前先验判断保证后续 `+6` 运算处于安全范围。 */
        if (cursor <= -6) { cursor += 6; continue; }
        glyph_index = (uint32_t)c - (uint32_t)' ';
        /* 用减法后的固定边界比较，避免极端 int32 y/x 输入在 +5/+11 时触发 signed-overflow UB。 */
        glyph_fully_inside = (uint8_t)(cursor >= 0 && y >= 0 &&
                                        cursor <= (int32_t)LCD_WIDTH - 6 &&
                                        y <= (int32_t)LCD_HEIGHT - 12);
        {
            /* 当前字形 12 行位图在 BoardAssets 的 RAM 缓存中；QSPI 只在启动阶段加载一次。 */
            const uint8_t *glyph = BoardAssets_GetFont6x12Glyph(glyph_index);
            for (row = 0U; row < 12U; ++row) {
                /* 局部变量：`bits`：当前字形当前行的 6 个像素位；每一位决定前景或背景。 */
                uint8_t bits = glyph[row];
                /* 局部变量：`col`：当前二维缓冲区的列下标；仅用于本次循环寻址。 */
                uint32_t col;
                if (glyph_fully_inside) {
                    /* 局部变量：`dst`：当前 6×12 字形扫描行在帧缓冲中的首像素；完整可见时直接连续写 6 个像素。 */
                    uint16_t *dst = &frame[(uint32_t)(y + (int32_t)row) * LCD_WIDTH + (uint32_t)cursor];
                    for (col = 0U; col < 6U; ++col) {
                        if ((bits & (uint8_t)(1U << col)) != 0U) dst[col] = fg;
                        else if (opaque) dst[col] = bg;
                    }
                } else {
                    for (col = 0U; col < 6U; ++col) {
                        /* 局部变量：`px`：当前 6x12 字形位图列映射到目标帧缓冲后的 X 坐标，单位像素。 */
                        int32_t px = cursor + (int32_t)col;
                        /* 局部变量：`py`：当前字形位图行对应的目标帧缓冲 Y 坐标。 */
                        int32_t py = y + (int32_t)row;
                        if ((bits & (uint8_t)(1U << col)) != 0U) lcd_store_wire_pixel(frame, px, py, fg);
                        else if (opaque) lcd_store_wire_pixel(frame, px, py, bg);
                    }
                }
            }
        }
        cursor += 6;
    }
}

/* 原生/诊断关闭快速链式时仍保持 IRQ 只发布 DONE、由 LCD_Service() 推进；生产环境移植层默认启用
 * 阶段-15 起验证的 SPI-FAST，在 HAL 已处理 EOT 且 SPI 句柄恢复就绪后，于同一回调中非阻塞启动下一 DMA 阶段。 */
/**
 * @brief HAL SPI TX DMA 完成回调。
 * @details 默认只发布 LCD_IRQ_EVENT_DONE；阶段-15 快速模式会在 HAL EOT 收尾后有界链式启动下一阶段。

 * @param hspi HAL 回调来源；仅当 `Instance==SPI5` 且 LCD 事务活动时处理。
 */
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi == NULL || hspi->Instance != SPI5 || !s_dma_busy) return;

    if (s_fast_spi_chain_enabled) {
        /* 局部变量：`advance`：当前 DMA 阶段完成后的状态机推进码：0=异常，1=还有下一阶段，2=整帧事务完成。 */
        uint8_t advance;
        /* 局部变量：`error`：当前错误码/错误状态临时值，用于本轮判定或记账。 */
        LCD_Error error;

        /* 阶段-17 会把控制阶段与像素数据块周期分开统计，但前提是该帧的时序起点确实位于当前基准测试窗口内。
         * `ResetFastSpiWindowStats()` 会把窗口开始前已经正在传输的帧标为不参与统计；它后续到达 EOT 时也不能把半个阶段泄漏进命令/像素总计，
         * 否则“帧总时间被排除、子阶段却被计入”会破坏分解守恒关系。 */
        if (s_fast_spi_frame_active) {
            /* 局部变量：`phase_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
            uint32_t phase_cycles = DWT->CYCCNT - s_fast_spi_phase_started_cycles;
            if (s_dma_phase == LCD_DMA_PHASE_PIXELS) {
                s_fast_spi_frame_pixel_cycles += phase_cycles;
                ++s_fast_spi_frame_pixel_chunks;
            } else {
                s_fast_spi_frame_command_cycles += phase_cycles;
                ++s_fast_spi_frame_command_phases;
            }
        }

        /* STM32H7 HAL 只有在 EOT 路径已经关闭上一笔传输、并把 `hspi->State` 恢复为就绪后，才调用这个用户回调。
         * 因此在此处启动下一笔 `HAL_SPI_Transmit_DMA()` 是有界、非阻塞的，也不会重入仍处于活动的 HAL 事务。 */
        if (s_irq_error_latched || s_irq_event == LCD_IRQ_EVENT_ERROR) {
            __DMB();
            return;
        }

        advance = lcd_advance_phase_after_completion();
        if (advance == 0U) {
            ++s_fast_spi_errors;
            lcd_publish_irq_error();
            return;
        }

        if (advance == 1U) {
            error = lcd_start_current_phase();
            if (error != LCD_ERROR_NONE) {
                ++s_fast_spi_errors;
                lcd_publish_irq_error();
                return;
            }
            ++s_fast_spi_phase_chains;
            return;
        }

        /* 整帧像素有效载荷已经完成。快速模式下 ISR 只允许完成极少量所有权记账；如果阶段-14 已准备好另一块内部帧缓冲，
         * 可以立即启动它的 CASET 阶段。中断上下文严禁大块复制、渲染、动态分配或阻塞式 HAL API。 */
        {
            /* 局部变量：`timing_active`：进入 SPI TX 完成回调时快速-帧时序是否正在计量的快照；后续即使状态被 ISR 交接改写，统计仍以该快照归属本次完成事件。 */
            uint8_t timing_active = s_fast_spi_frame_active;
            /* 局部变量：`frame_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
            uint32_t frame_cycles = timing_active ? (DWT->CYCCNT - s_fast_spi_frame_started_cycles) : 0U;

            /* 正常完成路径先按合同尝试释放所有权；如果前置检查之后又锁存了迟到/嵌套错误，则必须继续保持该帧 owned，
             * 让 `LCD_Service()` 在主循环中执行中止。失败帧绝不能计作完整时序样本。 */
            if (!lcd_release_transaction(1U, 1U)) {
                ++s_fast_spi_errors;
                return;
            }

            if (timing_active) {
                s_fast_spi_frame_cycles_total += (uint64_t)frame_cycles;
                if (frame_cycles > s_fast_spi_frame_cycles_max) s_fast_spi_frame_cycles_max = frame_cycles;
                s_fast_spi_command_cycles_total += (uint64_t)s_fast_spi_frame_command_cycles;
                s_fast_spi_pixel_cycles_total += (uint64_t)s_fast_spi_frame_pixel_cycles;
                s_fast_spi_command_phases_completed += s_fast_spi_frame_command_phases;
                s_fast_spi_pixel_chunks_completed += s_fast_spi_frame_pixel_chunks;
                ++s_fast_spi_frames_completed;
            }
            s_fast_spi_frame_active = 0U;
            s_fast_spi_frame_command_cycles = 0U;
            s_fast_spi_frame_pixel_cycles = 0U;
            s_fast_spi_frame_command_phases = 0U;
            s_fast_spi_frame_pixel_chunks = 0U;
        }

        if (s_queued_frame_valid) {
            if (lcd_try_start_queued_frame(1U)) {
                ++s_fast_spi_queued_handoffs;
            } else {
                ++s_fast_spi_errors;
            }
        }
        return;
    }

    /* 原生协作式路径：HAL 回调只向单槽事件邮箱发布一个事件，真正的阶段推进统一由主循环 `LCD_Service()` 完成。 */
    if (!s_irq_error_latched && s_irq_event != LCD_IRQ_EVENT_ERROR) {
        s_irq_event = LCD_IRQ_EVENT_DONE;
    }
    __DMB();
}

/** SPI5 HAL 错误回调：发布错误 + 持续锁存，实际中止在 LCD_Service()。
 * @param hspi HAL 回调来源；仅当 `Instance==SPI5` 且 LCD 事务活动时处理。
 */
void HAL_SPI_ErrorCallback(SPI_HandleTypeDef *hspi)
{
    if (hspi != NULL && hspi->Instance == SPI5) {
        /* 阶段-17 在保留阶段-16 SPI `ErrorCode` 证据的同时，还快照 TX DMA 原始 `ErrorCode`。
         * EOT close 后 HAL 可能直接走错误回调而不是 TxCpltCallback，因此必须在 `LCD_Service()`/中止/重试改写 HAL 状态前保存原始错误码。
         * 该计数与 `s_fast_spi_errors` 独立，确保真实硬件/HAL fault 不会再被表面上的 `fast err=0` 掩盖。 */
        /* 局部变量：`dma_error`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
        uint32_t dma_error = (hspi->hdmatx != NULL) ? hspi->hdmatx->ErrorCode : 0U;
        ++s_spi_hal_error_count;
        s_spi_hal_error_last = hspi->ErrorCode;
        if (dma_error != 0U) {
            ++s_spi_dma_error_count;
            s_spi_dma_error_last = dma_error;
        }

        if (!s_dma_busy) return;
        lcd_publish_irq_error();
    }
}
