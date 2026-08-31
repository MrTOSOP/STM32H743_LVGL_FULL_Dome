/**
 * @file bsp_uart.c
 * @brief STM32H743 USART1 2Mbps 非阻塞 DMA + 环形缓冲驱动实现。
 *
 * @details
 * 该实现把“硬件 DMA 生产者/消费者”“软件单生产者/单消费者环形缓冲”“FMC 非对齐访问规避”
 * “H743 USART DMA TRBUFF 芯片勘误规避措施”和“错误恢复/诊断”放在同一模块内。
 *
 * TX 不允许 DMA 直接从软件环形缓冲的任意尾指针地址发送，而是显式逐字节复制到固定对齐
 * 暂存区；RX 不根据回调大小的大小关系猜测回卷，而是依据 HT/TC 固定边界与空闲/NDTR。
 * ISR 保持轻量，下一次 TX 启动与 RX 恢复尽量回到 BSP_UART_Service() 所在的主循环上下文。
 */

/**
 * @section uart_c_reading_guide 维护者阅读 bsp_uart.c 的推荐顺序
 * TX 建议按 `BSP_UART_Write() -> ring_write() -> uart_tx_kick() -> TX 暂存区 -> HAL DMA -> TxCplt` 阅读；
 * RX 按 `HAL_UARTEx_RxEventCallback() -> HT/TC/IDLE -> uart_rx_drain_to() -> 软件接收环形缓冲 -> ReadLine` 阅读。
 * 先理解这两条数据链，再看恢复、暂存区校验和诊断统计。不要从某个回调的局部视角出发重写整个状态机。
 */

/**
 * @section uart_concurrency_model UART 并发与所有权模型
 *
 * TX 环形缓冲是单生产者/单消费者模型：主循环/API 生产数据并发布头指针，TX 完成回调只推进
 * 尾指针。真正的下一笔暂存区复制和 HAL_UART_Transmit_DMA() 启动回到主循环，避免 IRQ 中
 * 访问大段 SDRAM 或重入 HAL。
 *
 * RX DMA 落地区由 DMA 硬件持续写入，USART 空闲与 DMA HT/TC 回调只把“DMA 已经生产到哪里”的范围
 * 搬进软件 RX 环形缓冲。USART1 IRQ 和 RX DMA IRQ 使用相同抢占优先级，二者不会互相嵌套破坏
 * s_rx_dma_read_position；即使待处理顺序变化，陈旧 HT/TC 过滤仍保证每段数据最多搬运一次。
 *
 * 所有共享计数和标志使用 volatile 只表示“可能在 ISR 中改变”，并不自动提供顺序保证；真正发布
 * 环形缓冲头指针/尾指针和忙状态的关键点配合 DMB/临界区。不要把 volatile 当作互斥锁的替代品。
 *
 * TX 暂存区的目标不是提升吞吐，而是把 DMA 源固定在对齐、连续、不可缓存的地址上，并规避
 * H743 FMC 环形缓冲任意偏移可能触发的非对齐宽访问。任何看似“省一次复制”的优化都必须先
 * 证明不会重新引入芯片勘误或编译器自动扩大访问宽度的风险。
 */

#include "bsp_uart.h"
#include "bsp_memory.h"
#include "usart.h"

#include <stdarg.h>
#include <stdio.h>

#define UART_TX_RING_SIZE       BSP_UART_TX_RING_SIZE
#define UART_TX_STAGE_SIZE      BSP_UART_TX_STAGE_SIZE
#define UART_RX_RING_SIZE       BSP_UART_RX_RING_SIZE
#define UART_RX_DMA_SIZE        BSP_UART_RX_DMA_SIZE
#define UART_PRINTF_BUFFER_SIZE BSP_UART_PRINTF_BUFFER_SIZE
#define UART_HEALTH_POLL_MS         1U
#define UART_RX_RETRY_BASE_MS       10U
#define UART_RX_RETRY_MAX_MS      1000U
#define UART_TX_RETRY_BASE_MS        2U
#define UART_TX_RETRY_MAX_MS       128U
#define UART_TX_INFLIGHT_TIMEOUT_MS  250U /**< 2Mbps 下 1KiB 线时长约5.1ms；250ms 只捕获真正失联的完成链。 */
#define UART_LINE_BUFFER_SIZE   BSP_UART_LINE_BUFFER_SIZE

/* STM32H743 的 DMA/USART 组合需要满足 RM0433 中 `DMA_SxCR.TRBUFF` 的协议要求，同时规避
 * ES0392 记录的 USART DMA数据流锁死问题。部分旧版 CubeH7 CMSIS 头文件只把 bit20 标成保留位，
 * 因此这里在缺少官方宏时提供受保护的本地定义。该位只允许在数据流EN=0、首次 RX/TX DMA 启动之前写入；
 * 故意把修正在 BSP 内执行，可避免以后 CubeMX 重新生成工程时静默丢失这条芯片级规避措施。 */
#ifndef DMA_SxCR_TRBUFF
#define DMA_SxCR_TRBUFF (1UL << 20U)
#endif

MEM_STATIC_ASSERT(DMA_SxCR_TRBUFF == (1UL << 20U), uart_dma_trbuff_bit_must_be_20);
MEM_STATIC_ASSERT(UART_TX_RING_SIZE != 0U, uart_tx_ring_must_not_be_empty);
MEM_STATIC_ASSERT(UART_RX_RING_SIZE != 0U, uart_rx_ring_must_not_be_empty);
MEM_STATIC_ASSERT(UART_TX_STAGE_SIZE != 0U, uart_tx_stage_must_not_be_empty);
MEM_STATIC_ASSERT(UART_RX_DMA_SIZE >= 2U, uart_rx_dma_buffer_must_hold_two_halves);
MEM_STATIC_ASSERT((UART_TX_RING_SIZE & (UART_TX_RING_SIZE - 1U)) == 0U, uart_tx_size_must_be_power_of_two);
MEM_STATIC_ASSERT((UART_RX_RING_SIZE & (UART_RX_RING_SIZE - 1U)) == 0U, uart_rx_size_must_be_power_of_two);
MEM_STATIC_ASSERT(UART_TX_RING_SIZE <= MEM_SDRAM_NOCACHE_SIZE, uart_tx_ring_fits_sdram_nc);
MEM_STATIC_ASSERT(UART_TX_RING_SIZE <= 65535U, uart_tx_size_fits_hal_dma);
MEM_STATIC_ASSERT(UART_TX_STAGE_SIZE <= UART_TX_RING_SIZE, uart_tx_stage_fits_ring);
MEM_STATIC_ASSERT(UART_TX_STAGE_SIZE <= 65535U, uart_tx_stage_fits_hal_dma);
MEM_STATIC_ASSERT((UART_TX_STAGE_SIZE % MEM_CACHE_LINE_SIZE) == 0U, uart_tx_stage_cacheline_multiple);
MEM_STATIC_ASSERT(UART_RX_RING_SIZE <= 65535U, uart_rx_size_fits_api);
MEM_STATIC_ASSERT(UART_RX_DMA_SIZE <= 65535U, uart_rx_dma_size_fits_hal_dma);
MEM_STATIC_ASSERT((UART_RX_DMA_SIZE & 1U) == 0U, uart_rx_dma_size_must_be_even);
MEM_STATIC_ASSERT(UART_PRINTF_BUFFER_SIZE <= UART_TX_RING_SIZE, uart_printf_fits_tx_ring);
MEM_STATIC_ASSERT(UART_LINE_BUFFER_SIZE <= UART_RX_RING_SIZE, uart_line_fits_rx_ring);

typedef struct {
    uint8_t *data;          /**< 环形缓冲实际存储区首地址；结构体本身不拥有内存。 */
    uint32_t size;          /**< 缓冲总容量，单位字节；必须为 2 的幂。 */
    uint32_t mask;          /**< 等于 `size-1`，用于把单调递增头指针/尾指针快速映射到物理下标。 */
    volatile uint32_t head; /**< 生产者已提交到的软件写入位置；采用单调递增计数，允许 32 位自然回绕。 */
    volatile uint32_t tail; /**< 消费者已消费到的软件读取位置；与头指针的无符号差值表示当前占用量。 */
} ring_buffer_t;

/* UART 队列位于外部 SDRAM 顶部专用的 4 MiB Non-缓存 DMA 区。低 28 MiB 已进一步分成
 * LVGL/DMA2D 使用的 8 MiB 写直达区和普通容量数据使用的 20 MiB 写回区；
 * UART DMA 不依赖这两区，因此继续保持简单的 NC 所有权，并把内部 AXI/D2 SRAM 留给未来低时延任务。 */

static uint8_t s_tx_storage[UART_TX_RING_SIZE] MEM_SDRAM_NOCACHE; /**< 软件 TX 环形缓冲实际存储区；主循环/API 写入，TX DMA 完成只推进尾指针，DMA 从不直接读取这个任意偏移的环形缓冲。 */
/* TX DMA 永远从这块固定且 32 字节对齐的暂存区起始地址读取。软件环形缓冲可能在任意字节位置回卷，
 * 所以 CPU 在启动 DMA 前显式按字节把当前连续片段复制进暂存区，避免产生与 FMC 对齐相关的宽访问。 */

static uint8_t s_tx_stage[UART_TX_STAGE_SIZE] MEM_SDRAM_NOCACHE; /**< 固定对齐的 TX DMA 暂存缓冲区；每笔 DMA 启动前从环形缓冲按字节复制连续片段，规避 FMC 非对齐扩宽读取风险。 */

static uint8_t s_rx_storage[UART_RX_RING_SIZE] MEM_SDRAM_NOCACHE; /**< 软件 RX 环形缓冲存储区；USART/DMA 生产者把已确认到达的字节搬入，主循环 API 消费。 */
/* printf/行临时工作缓冲只由 CPU 访问且第一次使用发生在 MX_FMC_Init() 之后。
 * 为进一步释放 DTCM 给未来低延迟任务，这两块小工作区也放可缓存 SDRAM；DMA 从不直接访问它们。 */

static char s_printf_buffer[UART_PRINTF_BUFFER_SIZE] MEM_SDRAM_CACHED; /**< `BSP_UART_Printf()` 的 CPU-only 格式化临时缓冲；不直接作为 DMA 源。 */

static char s_line_buffer[UART_LINE_BUFFER_SIZE] MEM_SDRAM_CACHED; /**< `ReadLine` 控制台行组装缓冲；主循环逐字节消费 RX 环形缓冲后写入。 */

static uint8_t s_rx_dma[UART_RX_DMA_SIZE] MEM_SDRAM_NOCACHE; /**< USART1 RX 循环 DMA 的固定 NC 落地区；HT/TC/空闲事件按生产者位置把新字节搬进软件 RX 环形缓冲。 */

#define UART_SDRAM_NC_STORAGE_BYTES (UART_TX_RING_SIZE + UART_TX_STAGE_SIZE + UART_RX_RING_SIZE + UART_RX_DMA_SIZE)
MEM_STATIC_ASSERT(UART_SDRAM_NC_STORAGE_BYTES <= MEM_SDRAM_NOCACHE_SIZE, uart_storage_fits_sdram_nc);

static ring_buffer_t s_tx; /**< TX 软件环形缓冲的元数据（缓冲区/尺寸/头指针/尾指针）；存储区绑定到 `s_tx_storage`。 */

static ring_buffer_t s_rx; /**< RX 软件环形缓冲的元数据；生产者在 ISR 路径发布头指针，主循环推进尾指针。 */

static volatile uint8_t s_tx_busy; /**< 当前是否已有一笔 UART TX DMA 正在传输；完成/错误路径在极短临界区内提交所有权退休。 */

static volatile uint8_t s_tx_starting; /**< 主循环正在把环形缓冲数据复制进暂存并尝试启动 DMA 的防重入标志；避免服务/API 同轮重复 kick。 */

static volatile uint16_t s_tx_dma_length; /**< 当前正在传输 TX DMA 从 `s_tx_stage` 发送的有效字节数；完成用它一次性推进环形缓冲尾指针。 */
static volatile uint32_t s_tx_dma_started_ms; /**< 当前在途 TX DMA 被 HAL 接受的 HAL tick；用于发现“无完成也无错误回调”的永久 busy。 */

static volatile uint16_t s_tx_stage_verify_length; /**< 当前等待校验的暂存数据长度；用于检测 DMA 期间暂存是否被错误覆盖。 */

static volatile uint8_t s_tx_stage_verify_pending; /**< 是否存在待完成的 TX 暂存 hash 校验。 */

static volatile uint32_t s_tx_stage_hash_expected; /**< DMA 启动前对暂存有效区计算的期望 hash；完成后复算以发现所有权破坏。 */

static volatile uint16_t s_rx_dma_read_position; /**< 软件已经从循环 RX DMA 落地区消费到的位置，范围 `[0, UART_RX_DMA_SIZE)`。 */

static volatile uint16_t s_line_length; /**< 当前控制台行缓冲已累计字符数，不含最终补入的字符串终止符。 */

static volatile uint8_t s_line_overflow; /**< 当前正在组装的控制台行是否因超过 `UART_LINE_BUFFER_SIZE` 被截断；到行结束时报告并清零。 */

static volatile uint32_t s_rx_dropped; /**< 软件 RX 环形缓冲空间不足时被丢弃的接收字节累计数。 */

static volatile uint32_t s_error_count; /**< UART/RX/TX/DMA 所有错误事件累计总数。 */

static volatile uint32_t s_error_pe; /**< USART parity 错误累计次数。 */

static volatile uint32_t s_error_fe; /**< USART framing 错误累计次数。 */

static volatile uint32_t s_error_ne; /**< USART noise 错误累计次数。 */

static volatile uint32_t s_error_ore; /**< USART overrun 错误累计次数。 */

static volatile uint32_t s_error_dma; /**< UART 关联 DMA 错误累计次数。 */

static volatile uint32_t s_rx_restarts; /**< RX DMA 成功重新启动的累计次数，包括故障恢复。 */

static volatile uint32_t s_rx_restart_failures; /**< 尝试重新启动 RX DMA 失败的累计次数。 */

static volatile uint32_t s_rx_recovery_pending; /**< 已请求、等待主循环执行的 RX 恢复事件累计/状态计数，用于诊断 ISR→服务恢复链。 */

static volatile uint32_t s_tx_start_failures; /**< `HAL_UART_Transmit_DMA()` 启动失败次数。 */

static volatile uint32_t s_tx_dma_dropped_bytes; /**< 因无法安全恢复 TX DMA 所有权而明确丢弃的字节累计数。 */

static volatile uint32_t s_tx_dma_recoveries; /**< TX DMA 故障后成功完成恢复/重新可用的次数。 */

static volatile uint32_t s_tx_dma_recovery_failures; /**< TX DMA 恢复尝试失败次数。 */
static volatile uint32_t s_tx_dma_timeouts; /**< TX DMA 启动后超过 UART_TX_INFLIGHT_TIMEOUT_MS 仍未完成的次数。 */

static volatile uint32_t s_tx_dma_starts; /**< 成功启动 TX DMA 事务的累计次数。 */

static volatile uint32_t s_tx_dma_completions; /**< 成功收到并提交 TX DMA 完成的累计次数。 */

static volatile uint32_t s_tx_stage_verify_failures; /**< TX 暂存 hash 前后不一致次数；非零表示暂存所有权/内存写入出现严重异常。 */

static volatile uint32_t s_rx_dma_events; /**< 所有 RX DMA/空闲生产者事件累计数。 */

static volatile uint32_t s_rx_idle_events; /**< USART 空闲事件累计次数。 */

static volatile uint32_t s_rx_ht_events; /**< RX DMA half-传输事件累计次数。 */

static volatile uint32_t s_rx_tc_events; /**< RX DMA 传输-complete/回卷事件累计次数。 */

static volatile uint32_t s_rx_stale_ht_events; /**< 因生产者位置已经越过/覆盖对应半区而被判为陈旧并忽略的 HT 事件数。 */

static volatile uint32_t s_rx_stale_tc_events; /**< 被判为陈旧并忽略的 TC 事件数。 */

static volatile uint32_t s_rx_position_mismatches; /**< HAL 回调/NDTR/预期边界之间出现位置不一致的诊断次数。 */

static volatile uint32_t s_rx_bytes_captured; /**< 从 RX DMA 落地区成功搬入软件 RX 环形缓冲的字节总数。 */

static volatile uint32_t s_rx_console_invalid_bytes; /**< 控制台解析阶段丢弃的非法/不可接受字节数。 */

static volatile uint32_t s_tx_bytes_queued; /**< API 成功写入 TX 软件环形缓冲的字节总数。 */

static volatile uint32_t s_tx_bytes_completed; /**< 已经由 UART DMA 真正完成发送并退休环形缓冲所有权的字节总数。 */

static volatile uint32_t s_tx_printf_dropped_messages; /**< Printf 因 TX 环形缓冲空间不足等原因整条丢弃的消息数。 */

static volatile uint32_t s_tx_printf_dropped_bytes; /**< Printf 丢弃消息对应的估算/实际字节累计数。 */

static uint32_t s_last_health_poll_ms; /**< 上一次主循环主动检查 UART/DMA 健康状态的 HAL tick，单位 ms。 */
/* 持续性的 HAL/DMA 故障不能把协作式超级循环变成不断重启外设的风暴。
 * 这些截止时间只对失败恢复路径做限速；正常 RX/TX 快路径从不等待这些退避时间。 */

static volatile uint8_t s_rx_retry_deferred; /**< RX 恢复是否处于退避等待状态。 */

static volatile uint32_t s_rx_retry_deadline_ms; /**< 下一次允许尝试 RX 恢复的最早 HAL tick。 */

static volatile uint32_t s_rx_retry_delay_ms; /**< 当前 RX 恢复退避延迟，单位 ms，连续失败时有界增长。 */

static volatile uint8_t s_rx_recovery_unproven; /**< 最近一次 RX 异常后是否尚未证明 DMA/USART 已恢复到干净可运行状态。 */

static volatile uint8_t s_tx_retry_deferred; /**< TX 恢复/kick 是否正处于退避等待状态。 */
/* STM32H7 HAL 的 `UART_DMAError` 即使只由一个 DMA数据流报错，也会同时关闭 UART 的 DMAT 和 DMAR 请求。
 * 因此若 RX 报错时 TX 正在进行，TX DMA数据流可能仍保持 EN=1，却永久得不到外设请求。这里保留一个显式的
 * “主循环待中止”标志，在兄弟数据流真正静默之前绝不允许复用固定暂存区缓冲区。 */

static volatile uint8_t s_tx_dma_abort_pending; /**< UART DMA 错误可能同时关闭 DMAT/DMAR 后，标记主循环必须先确认并中止静默的 TX DMA 数据流，期间禁止复用暂存。 */

static volatile uint32_t s_tx_retry_deadline_ms; /**< 下一次允许 TX 恢复/重新启动的最早 HAL tick。 */

static volatile uint32_t s_tx_retry_delay_ms; /**< 当前 TX 恢复退避延迟，单位 ms。 */

/* STM32H743 FMC 不适合对任意非对齐地址执行扩宽读取，因此从环形缓冲任意偏移开始的复制必须显式保持字节访问。
 * 使用 `volatile` 字节指针可阻止编译器把循环偷偷优化成类似 memcpy 的 32/64 位宽加载/存储。对于 2 Mbps UART，
 * 这点字节复制开销相对 CPU/FMC 带宽极小，却能彻底去掉依赖地址对齐的潜在故障路径。 */
/**
 * @brief 强制逐字节复制，规避 FMC 非对齐宽访问风险。
 * @details 源/目标指针故意声明为 volatile uint8_t，抑制编译器把循环改成可能生成
 * 非对齐字/双字访问的 memcpy 风格宽加载。2Mbps UART 下这点 CPU 开销远小于可靠性收益。

 * @param dst 目标字节缓冲，容量至少为 `length`。
 * @param src 连续源字节首地址；只读借用，至少包含 `length` 字节。
 * @param length 本次必须逐字节复制的字节数；目标容量由调用点静态/运行时边界保证。
 */
static void uart_copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t length)
{
    /* 局部变量：`d`：目标缓冲区的 volatile 字节写指针；逐字节递增以阻止编译器合并成可能非对齐的宽存储。 */
    volatile uint8_t *d = (volatile uint8_t *)dst;
    /* 局部变量：`source`：当前拷贝/哈希输入源指针；函数只读取，源缓冲区所有权保持在调用者。 */
    const volatile uint8_t *source = (const volatile uint8_t *)src;

    while (length-- != 0U) {
        *d++ = *source++;
    }
}

/**
 * @brief 逐字节复制到 TX 暂存区的同时累计 FNV 哈希。
 * @details 旧路径“先复制暂存区，再完整扫描暂存区算哈希”会多读一遍 NC SDRAM。
 *          这里复用复制已经加载到寄存器的字节，得到完全相同的预期哈希而不增加第二次扫描。

 * @param dst 目标字节缓冲，容量至少为 `length`。
 * @param src TX 软件环形缓冲中的连续源片段；只读借用。
 * @param length 复制进固定 DMA 暂存区并计入哈希的字节数，不得超过暂存容量。
 * @param hash 输入滚动哈希种子；返回值是在此基础上继续累加后的哈希。
 */
static uint32_t uart_copy_bytes_hash(uint8_t *dst, const uint8_t *src, uint32_t length, uint32_t hash)
{
    /* 局部变量：`d`：TX DMA 暂存区的 volatile 字节写指针；复制每个字节后递增，并在同一循环内累计哈希。 */
    volatile uint8_t *d = (volatile uint8_t *)dst;
    /* 局部变量：`source`：当前拷贝/哈希输入源指针；函数只读取，源缓冲区所有权保持在调用者。 */
    const volatile uint8_t *source = (const volatile uint8_t *)src;
    while (length-- != 0U) {
        /* 局部变量：`v`：从当前源地址读出的一个字节；既写入目标阶段，也立即并入滚动哈希。 */
        uint8_t v = *source++;
        *d++ = v;
        hash ^= (uint32_t)v;
        hash *= 16777619UL;
    }
    return hash;
}

/**
 * @brief 在 DMA数据流 EN=0 时设置 DMA_SxCR.TRBUFF。
 * @details 这是 H743 USART DMA 数据流锁死芯片勘误规避措施。数据流已运行时拒绝改 CR，
 * 避免对活动 DMA 做未定义重配置。

 * @param hdma HAL DMA句柄；修改控制位前必须确认对应DMA流已经停止。
 */
static uint8_t uart_enable_usart_dma_protocol(DMA_HandleTypeDef *hdma)
{
    /* 局部变量：`stream`：当前外设对应的 DMA 数据流寄存器块指针；只借用 HAL 句柄中的硬件实例，不改变句柄所有权。 */
    DMA_Stream_TypeDef *stream;

    if (hdma == NULL || hdma->Instance == NULL) {
        return 0U;
    }

    stream = (DMA_Stream_TypeDef *)hdma->Instance;
    /* 数据流EN=1 时 TRBUFF 属于受保护配置。`BSP_UART_Init()` 执行时 CubeMX 已创建并初始化两个数据流，
     * 但它们尚未启动；若发现数据流已经在运行则拒绝改写配置，宁可报告失败也不做未定义的在线重配置。 */
    if ((stream->CR & DMA_SxCR_EN) != 0U) {
        return 0U;
    }

    SET_BIT(stream->CR, DMA_SxCR_TRBUFF);
    __DSB();
    return ((stream->CR & DMA_SxCR_TRBUFF) != 0U) ? 1U : 0U;
}

/**
 * @brief 回绕安全地判断 32 位 HAL Tick 截止时间是否已经到达。
 * @param now 本次服务使用的当前毫秒 Tick 快照。
 * @param deadline 先前通过 `start + delay` 得到的毫秒截止 Tick。
 * @return 1=已到/已过截止点；0=仍处于等待窗口。
 * @details 所有 UART 退避时间远小于 2^31 ms，因此可用无符号差的前半序列空间定义“已到期”。
 *          这种写法跨 0xFFFFFFFF -> 0 回绕仍成立，并避免 uint32_t 到 int32_t 的实现定义转换。
 */
static uint8_t uart_deadline_reached(uint32_t now, uint32_t deadline)
{
    return ((uint32_t)(now - deadline) < 0x80000000UL) ? 1U : 0U;
}

/** 带显式上限的指数退避辅助函数；逐级增长时避免乘法溢出，并把失败重试限制在最大间隔以内。
 * @param current 当前退避时长，单位毫秒；0/过小时会提升到 `base`。
 * @param base 最小重试间隔，单位毫秒。
 * @param maximum 退避上限，单位毫秒。
 */
static uint32_t uart_next_retry_delay(uint32_t current, uint32_t base, uint32_t maximum)
{
    if (current < base) return base;
    if (current >= maximum || current > (maximum / 2U)) return maximum;
    return current * 2U;
}

/**
 * @brief 在 RX 路径被真实数据/事件证明恢复健康后，把 RX 指数退避完全恢复到基线。
 * @details 同时清延后/截止时刻和当前延迟；与 `uart_clear_rx_retry_defer()` 不同，后者只取消本次等待但保留指数等级。
 */
static void uart_reset_rx_retry(void)
{
    s_rx_retry_deferred = 0U;
    s_rx_retry_deadline_ms = 0U;
    s_rx_retry_delay_ms = UART_RX_RETRY_BASE_MS;
}

/* HAL 开始返回成功只代表“启动请求被接受”，并不能证明数据通路已经真正恢复；必须继续保留累计退避级别，
 * 直到实际收到 RX 数据/IRQ 证明链路有进展后才能把失败历史清零。 */
static void uart_clear_rx_retry_defer(void)
{
    s_rx_retry_deferred = 0U;
    s_rx_retry_deadline_ms = 0U;
}

/**
 * @brief 为下一次 UART RX DMA 恢复安排截止时刻，并把下一档退避按上限指数增长。
 * @details 用 HAL_GetTick()+延迟保存截止时刻，服务采用回卷安全比较；用于避免持续 RX 开始/错误故障时每个超级循环都重启 DMA。
 */
static void uart_schedule_rx_retry(void)
{
    /* 局部变量：`delay`：当前错误恢复/重试使用的退避延时，单位毫秒；通常会按上限指数增加。 */
    uint32_t delay = s_rx_retry_delay_ms;
    if (delay < UART_RX_RETRY_BASE_MS) delay = UART_RX_RETRY_BASE_MS;
    if (delay > UART_RX_RETRY_MAX_MS) delay = UART_RX_RETRY_MAX_MS;
    s_rx_retry_deadline_ms = HAL_GetTick() + delay;
    s_rx_retry_deferred = 1U;
    s_rx_retry_delay_ms = uart_next_retry_delay(delay, UART_RX_RETRY_BASE_MS, UART_RX_RETRY_MAX_MS);
}

/**
 * @brief 在 TX DMA 真正完成后把 TX 重试退避恢复到初始值。
 * @details HAL_UART_Transmit_DMA() 返回 HAL_OK 只表示请求被接受，不足以调用本函数；只有发送完成才证明整笔暂存区生命周期成功。
 */
static void uart_reset_tx_retry(void)
{
    s_tx_retry_deferred = 0U;
    s_tx_retry_deadline_ms = 0U;
    s_tx_retry_delay_ms = UART_TX_RETRY_BASE_MS;
}

/* 不能仅因为 HAL 接受了一次新的 TX DMA 启动就清零指数退避级别；只有真实 `TxCplt` 到达，
 * 才能证明该次传输确实完整存活到结束。 */
static void uart_clear_tx_retry_defer(void)
{
    s_tx_retry_deferred = 0U;
    s_tx_retry_deadline_ms = 0U;
}

/**
 * @brief 在 TX DMA 启动/恢复失败后设置下一次允许再次触发发送的时间，并更新指数退避等级。
 * @details 退避有 `UART_TX_RETRY_MAX_MS` 上限，既防忙循环，也确保故障解除后仍会自动尝试恢复。
 */
static void uart_schedule_tx_retry(void)
{
    /* timeout、UART error 和 DMA error 可能描述同一笔失败事务。已有一份待执行退避时保持幂等，
     * 避免同一故障被多个迟到回调重复推进指数退避等级/截止时间。 */
    if (s_tx_retry_deferred != 0U) return;

    /* 局部变量：`delay`：当前错误恢复/重试使用的退避延时，单位毫秒；通常会按上限指数增加。 */
    uint32_t delay = s_tx_retry_delay_ms;
    if (delay < UART_TX_RETRY_BASE_MS) delay = UART_TX_RETRY_BASE_MS;
    if (delay > UART_TX_RETRY_MAX_MS) delay = UART_TX_RETRY_MAX_MS;
    s_tx_retry_deadline_ms = HAL_GetTick() + delay;
    s_tx_retry_deferred = 1U;
    s_tx_retry_delay_ms = uart_next_retry_delay(delay, UART_TX_RETRY_BASE_MS, UART_TX_RETRY_MAX_MS);
}

/** 对 TX 暂存区计算 FNV-1a 类哈希，用于 DMA 生命周期内容完整性诊断。
 * @param data TX 暂存区首地址；只读扫描，不改变 DMA 待发送内容。
 * @param length 当前暂存中有效的字节数。
 */
static uint32_t uart_stage_hash(const uint8_t *data, uint32_t length)
{
    /* 局部变量：`p8`：TX 暂存区的只读 volatile 字节游标；逐字节扫描避免编译器合并成非对齐宽访问，并保证校验观察真实 DMA 底层存储内容。 */
    const volatile uint8_t *p8 = (const volatile uint8_t *)data;
    /* 局部变量：`hash`：当前数据块的 FNV/校验哈希累计值，用于检测 DMA 阶段在传输期间是否被意外修改。 */
    uint32_t hash = 2166136261UL;

    while (length-- != 0U) {
        hash ^= (uint32_t)(*p8++);
        hash *= 16777619UL;
    }
    return hash;
}

/**
 * @brief 在上一笔 TX DMA 完成且暂存区尚未复用时复算哈希。
 * @details 若哈希变化则增加 stgVerify，说明 DMA 发送期间暂存区内容被异常修改。
 */
static void uart_verify_completed_stage(void)
{
    /* 局部变量：`actual`：DMA 完成后重新计算得到的阶段内容哈希，用于与提交前保存值比较。 */
    uint32_t actual;

    if (s_tx_stage_verify_pending == 0U || s_tx_busy != 0U || s_tx_starting != 0U) {
        return;
    }

    actual = uart_stage_hash(s_tx_stage, s_tx_stage_verify_length);
    if (actual != s_tx_stage_hash_expected) {
        ++s_tx_stage_verify_failures;
    }
    s_tx_stage_verify_pending = 0U;
    s_tx_stage_verify_length = 0U;
}

/** 返回单调头指针-尾指针的当前占用量；环形缓冲容量必须是2的幂。
 * @param ring 目标 SPSC 环形缓冲控制块，只读取头指针/尾指针/尺寸。
 */
static uint32_t ring_count(const ring_buffer_t *ring)
{
    return ring->head - ring->tail;
}

/** 返回 SPSC环形缓冲剩余容量。
 * @param ring 目标 SPSC 环形缓冲控制块，只读取头指针/尾指针/尺寸。
 */
static uint32_t ring_free(const ring_buffer_t *ring)
{
    return ring->size - ring_count(ring);
}

/**
 * @brief SPSC 生产者侧非阻塞写入。
 * @details 最多写入当前剩余空间；跨尾部时分两段逐字节复制。有效载荷全部写完后 DMB，
 * 最后一次性发布头指针，保证消费者看到新头指针时对应数据已经可见。

 * @param ring 目标 SPSC 环形缓冲；本函数只作为生产者更新 `head`。
 * @param data 待入队的连续字节序列。
 * @param length 请求入队的字节数；空间不足时允许短写并返回实际写入量。
 */
static uint32_t ring_write(ring_buffer_t *ring, const uint8_t *data, uint32_t length)
{
    /* 局部变量：`head`：当前生产者头指针快照。 */
    uint32_t head;
    /* 局部变量：`free_bytes`：TX 软件环形缓冲当前还能接收的空闲字节数，用于限制本次入队长度。 */
    uint32_t free_bytes;
    /* 局部变量：`first`：环形缓冲区从当前读/写位置到物理末尾可连续处理的第一段长度，单位字节。 */
    uint32_t first;

    if (data == NULL || length == 0U) {
        return 0U;
    }

    /* SPSC 生产者侧：只读取一次尾指针可能低估消费者并发推进后刚释放的空间，但绝不会因此覆盖尚未读取的数据。
     * 若一次写入跨越环形缓冲尾部，应先完成前后两段有效载荷复制，最后只发布一次新的头指针。 */
    head = ring->head;
    free_bytes = ring->size - (head - ring->tail);
    if (length > free_bytes) {
        length = free_bytes;
    }
    if (length == 0U) {
        return 0U;
    }

    first = ring->size - (head & ring->mask);
    if (first > length) {
        first = length;
    }
    uart_copy_bytes(&ring->data[head & ring->mask], data, first);
    if (length > first) {
        uart_copy_bytes(ring->data, data + first, length - first);
    }
    __DMB();
    ring->head = head + length;
    return length;
}

/**
 * @brief SPSC 消费者侧非阻塞读取。
 * @details 先快照头指针/尾指针，再 DMB 后复制有效载荷，最后发布尾指针；跨环形缓冲尾部自动分段。

 * @param ring 目标 SPSC 环形缓冲；本函数只作为消费者更新 `tail`。
 * @param data 调用者提供的连续输出缓冲。
 * @param length 请求读取的最大字节数；可用数据不足时允许短读。
 */
static uint32_t ring_read(ring_buffer_t *ring, uint8_t *data, uint32_t length)
{
    /* 局部变量：`tail`：当前消费者尾指针快照。 */
    uint32_t tail;
    /* 局部变量：`available`：环形缓冲区当前可读取的有效字节数快照。 */
    uint32_t available;
    /* 局部变量：`first`：环形缓冲区从当前读/写位置到物理末尾可连续处理的第一段长度，单位字节。 */
    uint32_t first;

    if (data == NULL || length == 0U) {
        return 0U;
    }

    /* SPSC 消费者侧：观察到新的头指针后先通过 DMB 保证对应有效载荷写入已经可见，再开始复制/消费；
     * 只有有效载荷真正消费完成后才发布新的尾指针。 */
    tail = ring->tail;
    available = ring->head - tail;
    if (length > available) {
        length = available;
    }
    if (length == 0U) {
        return 0U;
    }

    __DMB();
    first = ring->size - (tail & ring->mask);
    if (first > length) {
        first = length;
    }
    uart_copy_bytes(data, &ring->data[tail & ring->mask], first);
    if (length > first) {
        uart_copy_bytes(data + first, ring->data, length - first);
    }
    __DMB();
    ring->tail = tail + length;
    return length;
}

/** ring_read(...,1) 的单字节封装。
 * @param ring 目标 SPSC 环形缓冲控制块；函数按生产者/消费者角色更新对应索引。
 * @param value 成功时接收弹出的 1 字节数据。
 */
static uint8_t ring_pop(ring_buffer_t *ring, uint8_t *value)
{
    /* 局部变量：`tail`：当前消费者尾指针快照。 */
    uint32_t tail;
    if (ring == NULL || value == NULL) return 0U;
    tail = ring->tail;
    if (tail == ring->head) return 0U;
    __DMB();
    *value = ring->data[tail & ring->mask];
    __DMB();
    ring->tail = tail + 1U;
    return 1U;
}

/**
 * @brief 原子累计 HAL UART PE/FE/NE/ORE/DMA 错误位。
 * @param errors HAL UART 错误 bitmask；可同时包含 PE/FE/NE/ORE/DMA。
 * @note 诊断计数允许在 ISR/主循环并发观察，因此用短 PRIMASK 临界区更新。
 */
static void uart_record_error_bits(uint32_t errors)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;

    if (errors == HAL_UART_ERROR_NONE) {
        return;
    }

    primask = __get_PRIMASK();
    __disable_irq();
    ++s_error_count;
    if ((errors & HAL_UART_ERROR_PE) != 0U)  ++s_error_pe;
    if ((errors & HAL_UART_ERROR_FE) != 0U)  ++s_error_fe;
    if ((errors & HAL_UART_ERROR_NE) != 0U)  ++s_error_ne;
    if ((errors & HAL_UART_ERROR_ORE) != 0U) ++s_error_ore;
    if ((errors & HAL_UART_ERROR_DMA) != 0U) ++s_error_dma;
    __set_PRIMASK(primask);
}

/** 直接读取 USART ISR，把当前 PE/FE/NE/ORE 转换成 HAL 错误位 mask。 */
static uint32_t uart_hw_line_errors(void)
{
    /* 局部变量：`isr`：硬件中断状态寄存器的一次快照；先读取再按该快照判断完成/错误标志，避免多次读取时状态变化。 */
    uint32_t isr = huart1.Instance->ISR;
    /* 局部变量：`errors`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint32_t errors = HAL_UART_ERROR_NONE;

    if ((isr & USART_ISR_PE)  != 0U) errors |= HAL_UART_ERROR_PE;
    if ((isr & USART_ISR_FE)  != 0U) errors |= HAL_UART_ERROR_FE;
    if ((isr & USART_ISR_NE)  != 0U) errors |= HAL_UART_ERROR_NE;
    if ((isr & USART_ISR_ORE) != 0U) errors |= HAL_UART_ERROR_ORE;
    return errors;
}

/** 清 UART 行/空闲标志、刷出 RDR，并把 HAL ErrorCode 恢复为 NONE。 */
static void uart_clear_rx_status(void)
{
    __HAL_UART_CLEAR_FLAG(&huart1, UART_CLEAR_PEF | UART_CLEAR_FEF |
                           UART_CLEAR_NEF | UART_CLEAR_OREF | UART_CLEAR_IDLEF);
    __HAL_UART_SEND_REQ(&huart1, UART_RXDATA_FLUSH_REQUEST);
    huart1.ErrorCode = HAL_UART_ERROR_NONE;
    __DSB();
}

/**
 * @brief 同时检查 HAL RxState、USART DMAR 与 DMA数据流 EN，避免只看一个软件标志误判。
 */
static uint8_t uart_rx_dma_is_active(void)
{
    /* 局部变量：`stream`：当前外设对应的 DMA 数据流寄存器块指针；只借用 HAL 句柄中的硬件实例，不改变句柄所有权。 */
    DMA_Stream_TypeDef *stream;

    if (huart1.hdmarx == NULL || huart1.hdmarx->Instance == NULL) {
        return 0U;
    }
    if (huart1.RxState != HAL_UART_STATE_BUSY_RX) {
        return 0U;
    }
    if ((huart1.Instance->CR3 & USART_CR3_DMAR) == 0U) {
        return 0U;
    }

    stream = (DMA_Stream_TypeDef *)huart1.hdmarx->Instance;
    return ((stream->CR & DMA_SxCR_EN) != 0U) ? 1U : 0U;
}

/**
 * @brief 启动 USART1 ReceiveToIdle 循环 DMA。
 * @details 2KiB DMA落地区位于 NC SDRAM；保持 HT interrupt，使 DMA 前/后半区各形成1KiB
 * 固定边界。空闲用于低延迟处理当前未满半区的尾部。
 */
static uint8_t uart_start_rx_dma(void)
{
    uart_clear_rx_status();

    /* 循环 RX DMA落地区缓冲区按工程合同固定放在不可缓存 SDRAM DMA 池中。该辅助调用保留为显式的 DMA-RX
     * 一致性边界；不要把此缓冲区挪到可缓存内存，因为空闲分段的起止位置并不保证落在完整缓存行边界。 */
    (void)BSP_Memory_InvalidateDmaRx(s_rx_dma, sizeof(s_rx_dma));

    if (HAL_UARTEx_ReceiveToIdle_DMA(&huart1, s_rx_dma, UART_RX_DMA_SIZE) == HAL_OK) {
        /* 必须保留 DMA half-传输中断。2 Mbps 下它把 2 KiB 循环 DMA落地区缓冲区分成两个 1 KiB 处理窗口：
         * CPU 把一半复制进软件环形缓冲时，DMA 正在填另一半。这样可避免等到整缓冲回卷后才复制、而 DMA 已经开始覆盖
         * 缓冲开头的竞态；HAL 也能分别上报空闲/HT/TC 事件。 */
        s_rx_dma_read_position = 0U;
        return 1U;
    }
    return 0U;
}

/**
 * @brief 错误恢复路径：必要时 AbortReceive，清状态后重新启动循环 DMA。
 * @details 成功/失败分别累计重启诊断，避免错误恢复静默失败。
 */
static uint8_t uart_restart_rx_dma(void)
{
    /* 局部变量：`dma_abort_status`：RX DMA 控制器级 `HAL_DMA_Abort()` 的返回值；与 UART 层 Abort 结果合并决定本次 RX 归一化是否成功。 */
    HAL_StatusTypeDef dma_abort_status = HAL_OK;
    /* 局部变量：`uart_abort_status`：`HAL_UART_AbortReceive()` 的返回值；表示 USART/HAL RX 状态是否成功退回可重启状态。 */
    HAL_StatusTypeDef uart_abort_status;

    /* STM32H7 HAL 的 `UART_DMAError()` 即使只有一个 DMA数据流报错，也会同时清除 DMAT/DMAR 请求。
     * 因此未报错的 RX 兄弟数据流可能仍是 EN/忙，而 CR3.DMAR 已经为 0；此时 `HAL_UART_AbortReceive()`
     * 因 HAL 内部以 DMAR 为门控，反而不会调用 `HAL_DMA_Abort()`。所以必须先显式静默仍启用的 RX 数据流，
     * 否则后续 `HAL_UARTEx_ReceiveToIdle_DMA()` 可能永久返回 HAL_BUSY。 */
    if (huart1.hdmarx != NULL && huart1.hdmarx->Instance != NULL) {
        /* 局部变量：`stream`：当前外设对应的 DMA 数据流寄存器块指针；只借用 HAL 句柄中的硬件实例，不改变句柄所有权。 */
        DMA_Stream_TypeDef *stream = (DMA_Stream_TypeDef *)huart1.hdmarx->Instance;
        if ((stream->CR & DMA_SxCR_EN) != 0U) {
            ATOMIC_CLEAR_BIT(huart1.Instance->CR3, USART_CR3_DMAR);
            dma_abort_status = HAL_DMA_Abort(huart1.hdmarx);
        }
    }

    /* 无论故障来源如何，都要执行标准 UART 侧清理：关闭 RX/空闲/错误中断、清线路错误标志、刷出 RDR 并恢复 RxState。
     * 若普通 RX 故障下 DMAR 仍然有效，HAL 自身还会同时负责中止 DMA。 */
    uart_abort_status = HAL_UART_AbortReceive(&huart1);
    if (dma_abort_status != HAL_OK || uart_abort_status != HAL_OK) {
        ++s_rx_restart_failures;
        uart_schedule_rx_retry();
        return 0U;
    }

    /* 必须在重新启用 RX DMA 之前先标记“恢复尚未被真实数据证明”。`HAL_UARTEx_ReceiveToIdle_DMA()` 返回后
     * RX IRQ 可能立刻到达并清除此标志，因此主循环绝不能在 HAL 启动之后再补写 1，否则会覆盖 IRQ 已经发布的进展证明。 */
    s_rx_recovery_unproven = 1U;
    if (!uart_start_rx_dma()) {
        ++s_rx_restart_failures;
        uart_schedule_rx_retry();
        return 0U;
    }

    ++s_rx_restarts;
    s_rx_recovery_pending = 0U;
    uart_clear_rx_retry_defer();
    return 1U;
}

/**
 * @brief 检查当前 TX DMA 是否超过在途上限；超时后原子退休/丢弃当前不确定分块并转入既有 abort/retry 恢复链。
 * @param now 当前 HAL tick 快照。
 * @return 1=本次确认并处理了 TX in-flight timeout；0=没有超时。
 */
static uint8_t uart_check_tx_inflight_timeout(uint32_t now)
{
    uint32_t primask;
    uint16_t dropped = 0U;

    if (s_tx_busy == 0U || (uint32_t)(now - s_tx_dma_started_ms) < UART_TX_INFLIGHT_TIMEOUT_MS) {
        return 0U;
    }

    primask = __get_PRIMASK();
    __disable_irq();
    /* 回调可能恰好在快路径判断后完成，因此临界区内必须重新验证 busy 和 age。 */
    if (s_tx_busy == 0U || (uint32_t)(now - s_tx_dma_started_ms) < UART_TX_INFLIGHT_TIMEOUT_MS) {
        __set_PRIMASK(primask);
        return 0U;
    }

    dropped = s_tx_dma_length;
    if (dropped != 0U) {
        /* 与 HAL DMA error 一样，线路上已发送前缀长度不可证明，因此整块只退休/丢弃一次，避免重复发送未知前缀。 */
        s_tx.tail += dropped;
        s_tx_dma_dropped_bytes += dropped;
        s_tx_stage_verify_pending = 1U;
    }
    s_tx_dma_length = 0U;
    s_tx_dma_started_ms = 0U;
    s_tx_dma_abort_pending = 1U;
    s_tx_busy = 0U;
    ++s_tx_dma_timeouts;
    /* 与 error callback 共用的 retry 状态也在同一临界区发布，避免 timeout 释放 IRQ 后迟到的错误回调再次把指数退避推进一档。 */
    uart_schedule_tx_retry();
    __DMB();
    __set_PRIMASK(primask);

    return 1U;
}

/**
 * @brief 主循环中收尾 HAL UART_DMAError 对 TX 同组数据流的连带停止。
 * @details STM32H7 HAL 的 UART_DMAError() 会同时清 DMAT/DMAR 请求；若真正报错的是 RX DMA，
 * TX DMA数据流本身可能仍 EN=1，只是再也收不到 USART 请求。此时不能直接复用暂存区或
 * 再次 HAL_UART_Transmit_DMA，否则会出现永久 HAL_BUSY/数据流 wedged。这里先直接中止 TX DMA
 * 数据流，再调用 HAL_UART_AbortTransmit() 清 TX FIFO/状态；全过程只在主循环执行。
 */
static uint8_t uart_recover_tx_dma_after_uart_dma_error(void)
{
    /* 局部变量：`dma_status`：TX DMA 控制器级 `HAL_DMA_Abort()` 的返回值；用于判断错误恢复时 DMA 是否真正停止。 */
    HAL_StatusTypeDef dma_status = HAL_OK;
    /* 局部变量：`uart_status`：`HAL_UART_AbortTransmit()` 的返回值；与 `dma_status` 一起决定 TX 硬件归一化是否完整。 */
    HAL_StatusTypeDef uart_status;

    if (huart1.hdmatx != NULL && huart1.hdmatx->Instance != NULL) {
        /* 局部变量：`stream`：当前外设对应的 DMA 数据流寄存器块指针；只借用 HAL 句柄中的硬件实例，不改变句柄所有权。 */
        DMA_Stream_TypeDef *stream = (DMA_Stream_TypeDef *)huart1.hdmatx->Instance;
        if ((stream->CR & DMA_SxCR_EN) != 0U) {
            dma_status = HAL_DMA_Abort(huart1.hdmatx);
        }
    }

    /* `UART_DMAError` 可能已经清除了 DMAT，此时 `HAL_UART_AbortTransmit()` 不会再主动调用 `HAL_DMA_Abort()`。
     * 因此前面的直接数据流中止是有意设计而非重复操作；这里继续调用 HAL 是为了完成标准 FIFO 刷出和 gState=就绪清理。 */
    uart_status = HAL_UART_AbortTransmit(&huart1);
    if (dma_status != HAL_OK || uart_status != HAL_OK) {
        ++s_tx_dma_recovery_failures;
        uart_schedule_tx_retry();
        return 0U;
    }

    ++s_tx_dma_recoveries;
    s_tx_dma_abort_pending = 0U;
    return 1U;
}

/**
 * @brief 若 TX 环形缓冲有数据且 DMA 空闲，准备并启动下一笔 TX DMA。
 * @details
 * - 先验证上一笔暂存区哈希；
 * - 在短临界区取得所有权 STARTING 状态；
 * - 从环形缓冲任意尾指针位置用逐字节复制搬到固定对齐暂存区；
 * - 对 DMA TX 做内存所有权交接；
 * - 记录哈希，再调用 HAL_UART_Transmit_DMA；
 * - DMA成功后暂存区在完成事件前绝不复用。
 */
static void uart_tx_kick(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`tail`：当前消费者尾指针快照。 */
    uint32_t tail;
    /* 局部变量：`count`：当前 TX 软件环形缓冲中待发送的字节总数；用于决定本次连续 DMA 数据块的上限。 */
    uint32_t count;
    /* 局部变量：`first`：环形缓冲区从当前读/写位置到物理末尾可连续处理的第一段长度，单位字节。 */
    uint32_t first;
    /* 局部变量：`hash`：当前数据块的 FNV/校验哈希累计值，用于检测 DMA 阶段在传输期间是否被意外修改。 */
    uint32_t hash;
    /* 局部变量：`chunk`：当前准备提交给 DMA/UART/SPI 的连续数据块长度；不会超过底层一次传输允许的上限。 */
    uint16_t chunk;
    /* 局部变量：`status`：当前 HAL/CMSIS/模块调用返回状态快照。 */
    HAL_StatusTypeDef status;

    /* 快速路径：绝大多数超级循环周期 TX DMA 都在忙，先读 volatile 标志即可返回，
     * 不必每轮都进入 PRIMASK 临界区。真正取得所有权前仍保留原子二次检查。 */
    if (s_tx_busy != 0U || s_tx_starting != 0U || s_tx_dma_abort_pending != 0U) return;
    if (s_tx_retry_deferred != 0U) {
        if (!uart_deadline_reached(HAL_GetTick(), s_tx_retry_deadline_ms)) return;
        s_tx_retry_deferred = 0U;
    }
    if (s_tx_stage_verify_pending != 0U) uart_verify_completed_stage();
    if (s_tx_stage_verify_pending != 0U || ring_count(&s_tx) == 0U) return;

    primask = __get_PRIMASK();
    __disable_irq();
    /* 最终取得 TX 暂存区所有权前必须重新检查快路径中所有由 ISR 可能改变的门控条件。UART/DMA 错误 IRQ 可能在
     * 上方乐观检查和屏蔽 PRIMASK 之间到达；若此时已经发布同组-中止/重试，却仍启动新 TX，就会在旧数据流
     * 尚未静默时提前复用暂存区。 */
    if (s_tx_busy || s_tx_starting || s_tx_dma_abort_pending != 0U ||
        s_tx_retry_deferred != 0U || ring_count(&s_tx) == 0U ||
        s_tx_stage_verify_pending != 0U) {
        __set_PRIMASK(primask);
        return;
    }
    tail = s_tx.tail;
    count = ring_count(&s_tx);
    chunk = (uint16_t)((count < UART_TX_STAGE_SIZE) ? count : UART_TX_STAGE_SIZE);
    s_tx_starting = 1U;
    __set_PRIMASK(primask);

    first = s_tx.size - (tail & s_tx.mask);
    if (first > chunk) first = chunk;
    hash = 2166136261UL;
    hash = uart_copy_bytes_hash(s_tx_stage, &s_tx.data[tail & s_tx.mask], first, hash);
    if ((uint32_t)chunk > first) {
        hash = uart_copy_bytes_hash(&s_tx_stage[first], s_tx.data, (uint32_t)chunk - first, hash);
    }

    /* s_tx_stage 固定在 MEM_SDRAM_NOCACHE：无需通用地址分类/缓存辅助函数，只需保证CPU 写操作
     * 在 DMA 启用前完成。这样避免每个 1KiB 分块重复做 MPU/范围判断。 */
    __DSB();
    s_tx_stage_verify_length = chunk;
    s_tx_stage_hash_expected = hash;

    primask = __get_PRIMASK();
    __disable_irq();
    status = HAL_UART_Transmit_DMA(&huart1, s_tx_stage, chunk);
    if (status == HAL_OK) {
        s_tx_dma_length = chunk;
        s_tx_dma_started_ms = HAL_GetTick();
        s_tx_busy = 1U;
        ++s_tx_dma_starts;
        uart_clear_tx_retry_defer();
    } else {
        s_tx_dma_length = 0U;
        s_tx_dma_started_ms = 0U;
        s_tx_stage_verify_length = 0U;
    }
    s_tx_starting = 0U;
    __set_PRIMASK(primask);

    if (status != HAL_OK) {
        ++s_tx_start_failures;
        uart_schedule_tx_retry();
    }
}

/**
 * @brief 驱动总初始化：建立环形缓冲、清诊断、设置 TRBUFF、启动 RX 循环 DMA。
 * @warning UART 所有大缓冲位于外部 NC SDRAM，因此必须在 MX_FMC_Init() 之后调用。
 */
void BSP_UART_Init(void)
{
    s_tx.data = s_tx_storage;
    s_tx.size = UART_TX_RING_SIZE;
    s_tx.mask = UART_TX_RING_SIZE - 1U;
    s_tx.head = 0U;
    s_tx.tail = 0U;

    s_rx.data = s_rx_storage;
    s_rx.size = UART_RX_RING_SIZE;
    s_rx.mask = UART_RX_RING_SIZE - 1U;
    s_rx.head = 0U;
    s_rx.tail = 0U;

    s_tx_busy = 0U;
    s_tx_starting = 0U;
    s_tx_dma_length = 0U;
    s_tx_dma_started_ms = 0U;
    s_tx_stage_verify_length = 0U;
    s_tx_stage_verify_pending = 0U;
    s_tx_stage_hash_expected = 0U;
    s_rx_dma_read_position = 0U;
    s_line_length = 0U;
    s_line_overflow = 0U;
    s_rx_dropped = 0U;
    s_error_count = 0U;
    s_error_pe = 0U;
    s_error_fe = 0U;
    s_error_ne = 0U;
    s_error_ore = 0U;
    s_error_dma = 0U;
    s_rx_restarts = 0U;
    s_rx_restart_failures = 0U;
    s_rx_recovery_pending = 0U;
    s_rx_recovery_unproven = 0U;
    s_tx_start_failures = 0U;
    s_tx_dma_dropped_bytes = 0U;
    s_tx_dma_recoveries = 0U;
    s_tx_dma_recovery_failures = 0U;
    s_tx_dma_timeouts = 0U;
    s_tx_dma_abort_pending = 0U;
    s_tx_dma_starts = 0U;
    s_tx_dma_completions = 0U;
    s_tx_stage_verify_failures = 0U;
    s_rx_dma_events = 0U;
    s_rx_idle_events = 0U;
    s_rx_ht_events = 0U;
    s_rx_tc_events = 0U;
    s_rx_stale_ht_events = 0U;
    s_rx_stale_tc_events = 0U;
    s_rx_position_mismatches = 0U;
    s_rx_bytes_captured = 0U;
    s_rx_console_invalid_bytes = 0U;
    s_tx_bytes_queued = 0U;
    s_tx_bytes_completed = 0U;
    s_tx_printf_dropped_messages = 0U;
    s_tx_printf_dropped_bytes = 0U;
    s_last_health_poll_ms = HAL_GetTick();
    uart_reset_rx_retry();
    uart_reset_tx_retry();

    /* H743 上服务 USART 的 DMA数据流必须开启 `DMA_SxCR.TRBUFF`，以规避与其它 DMA 并发时文档记录的数据流锁死
     * 条件，例如 SPI5 LCD TX DMA 长时间持续活动的场景。该位应在 `MX_DMA/MX_USART1` 初始化完成后、第一次 RX/TX DMA
     * 启动之前统一应用。 */
    if (!uart_enable_usart_dma_protocol(huart1.hdmarx) ||
        !uart_enable_usart_dma_protocol(huart1.hdmatx)) {
        Error_Handler();
    }

    if (!uart_start_rx_dma()) {
        ++s_rx_restart_failures;
        s_rx_recovery_pending = 1U;
        uart_schedule_rx_retry();
    }
}

/** 单字节 TX 轻量入口：尽力放入软件环形缓冲并触发 DMA；成功只代表已排队，不代表线缆已发送。
 * @param c 单个字符/字节值；按当前接口作为ASCII字符或原始8位数据处理。
 */
int BSP_UART_Putc(uint8_t c)
{
    return (BSP_UART_Write(&c, 1U) == 1) ? 0 : -1;
}

/**
 * @brief 将二进制数据尽可能写入 TX 环形缓冲，并触发一次 uart_tx_kick()。
 * @param data 待发送的二进制字节序列；函数只在调用期间读取，不保存指针。
 * @param length 请求入队的字节数，最大 65535；空间不足时允许短写。
 * @return 立即成功入队的字节数；不会等待 DMA 或线缆发送完成。
 */
int BSP_UART_Write(const uint8_t *data, uint16_t length)
{
    /* 局部变量：`written`：本次写入 TX 环形缓冲实际成功接收的字节数。 */
    uint32_t written;

    if (data == NULL || length == 0U) {
        return 0;
    }

    written = ring_write(&s_tx, data, length);
    if (written != 0U) {
        s_tx_bytes_queued += written;
        uart_tx_kick();
    }
    return (int)written;
}

/** 返回 TX 环形缓冲空闲容量的瞬时快照；IRQ/主循环随后可改变，不能据此假设下一次写必成功。 */
uint16_t BSP_UART_TxFree(void)
{
    /* 局部变量：`free_bytes`：TX 软件环形缓冲当前空闲容量的 32 位快照；公开接口返回前再饱和到 `uint16_t`。 */
    uint32_t free_bytes = ring_free(&s_tx);
    return (uint16_t)((free_bytes > 65535U) ? 65535U : free_bytes);
}

/** 返回 TX 软件队列尚未退休的字节数，包括可能正在暂存区/DMA 的当前分块。 */
uint16_t BSP_UART_TxPending(void)
{
    /* 局部变量：`pending`：TX 环形缓冲当前尚未发送完成的总字节数快照。 */
    uint32_t pending = ring_count(&s_tx);
    return (uint16_t)((pending > 65535U) ? 65535U : pending);
}

/** 同时检查 HAL RxState、USART DMAR 与 DMA数据流 EN，确认 RX DMA 是否真正活动。 */
uint8_t BSP_UART_IsRxDmaActive(void)
{
    return uart_rx_dma_is_active();
}

/**
 * @brief 主循环上下文的尽力式非阻塞 printf。
 * @details 先在固定 512B 缓冲完成 vsnprintf；如果完整消息放不进 TX 环形缓冲，则整条丢弃
 * 并累加 printfDrop，绝不为了日志阻塞实时主循环。

 * @param fmt printf风格格式字符串；只读借用，格式化结果写入模块固定暂存缓冲，不保存该指针。
 */
int BSP_Printf(const char *fmt, ...)
{
    /* 局部变量：`ap`：可变参数游标；仅在本次格式化调用期间有效，并按 `va_start/va_end` 成对管理。 */
    va_list ap;
    /* 局部变量：`count`：`vsnprintf()` 返回的“完整格式化结果所需字符数”（不含结尾 NUL）；可大于本地缓冲容量，用于识别截断。 */
    int count;
    /* 局部变量：`length`：当前格式化文本或传输数据的有效长度，单位字节。 */
    uint16_t length;

    if (fmt == NULL) {
        return -1;
    }

    va_start(ap, fmt);
    count = vsnprintf(s_printf_buffer, sizeof(s_printf_buffer), fmt, ap);
    va_end(ap);

    if (count <= 0) {
        return count;
    }

    /* 绝不能把被静默截断的日志当成完整消息发送。`vsnprintf()` 即使临时缓冲太小也会返回实际所需长度，因此这种情况
     * 与 TX 环形缓冲压力导致的整条丢弃采用同一语义：调用者得到 0，并在诊断统计中记录未能入队的完整消息长度。 */
    if (count >= (int)sizeof(s_printf_buffer)) {
        ++s_tx_printf_dropped_messages;
        s_tx_printf_dropped_bytes += (uint32_t)count;
        return 0;
    }
    length = (uint16_t)count;

    /* 严格非阻塞：绝不等待 TX DMA 或环形缓冲空间。只有容量足够容纳整条格式化消息时才一次性原子入队，否则整条消息直接丢弃并记统计。
     * 这样即使上位机停止读取串口，LCD 渲染、应用服务和超级循环仍不会被 UART 线速或拥塞拖住。 */
    if ((uint32_t)BSP_UART_TxFree() < (uint32_t)length) {
        ++s_tx_printf_dropped_messages;
        s_tx_printf_dropped_bytes += length;
        return 0;
    }

    return BSP_UART_Write((const uint8_t *)s_printf_buffer, length);
}

/**
 * @brief 把一段 DMA落地区数据发布到 RX 软件环形缓冲。
 * @details 环形缓冲空间不足时只保存能放下的部分，其余计入 rx_dropped_bytes。

 * @param data 已经不再由 DMA 修改的连续 RX 字节区间。
 * @param length 本次发布到软件 RX 环形缓冲的字节数。
 */
static void uart_rx_store(const uint8_t *data, uint16_t length)
{
    /* 局部变量：`stored`：本次从 RX DMA 环形区实际搬入软件 RX 环形缓冲的字节数。 */
    uint32_t stored;

    if (data == NULL || length == 0U) {
        return;
    }
    s_rx_bytes_captured += length;
    stored = ring_write(&s_rx, data, length);
    s_rx_dropped += (uint32_t)length - stored;
}

/**
 * @brief 从 2 KiB 循环 RX DMA 落地缓冲区的一个连续片段发布到软件 RX 环形缓冲。
 * @param offset 片段相对 `s_rx_dma[0]` 的字节偏移。
 * @param length 片段字节数；`offset + length` 必须不超过 `UART_RX_DMA_SIZE`。
 */
static void uart_rx_copy_dma_segment(uint16_t offset, uint16_t length)
{
    if (length == 0U || offset >= UART_RX_DMA_SIZE ||
        (uint32_t)offset + (uint32_t)length > UART_RX_DMA_SIZE) return;

    /* s_rx_dma 是固定 MEM_SDRAM_NOCACHE DMA落地区。无需每个空闲/HT/TC segment 都调用通用
     * 失效辅助函数做地址分类；DMB 只用于保证随后CPU 读操作不越过DMA完成/事件可见性边界。 */
    __DMB();
    uart_rx_store(&s_rx_dma[offset], length);
}

/* 直接从 NDTR 读取 DMA 当前生产位置。循环模式回卷时 NDTR 会自动重装，因此换算后的索引始终位于
 * `[0, UART_RX_DMA_SIZE-1]`。只有空闲事件需要“部分缓冲区”位置；这里直接读 NDTR 可避免依赖 HAL 回调大小
 * 在 HT/TC/空闲之间的调用顺序。 */
/**
 * @brief 读取 DMA NDTR 计算当前生产者位置：位置 = buffer_size - NDTR。
 * @details 循环回卷时位置==尺寸归一化为0。

 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 */
static uint16_t uart_rx_dma_write_position(const UART_HandleTypeDef *huart)
{
    /* 局部变量：`remaining`：DMA NDTR 或当前地址区间尚未处理的剩余数量；单位由所在函数的硬件配置决定。 */
    uint32_t remaining;
    /* 局部变量：`position`：由 DMA 剩余计数换算出的当前循环缓冲写入位置。 */
    uint32_t position;

    if (huart == NULL || huart->hdmarx == NULL || huart->hdmarx->Instance == NULL) {
        return s_rx_dma_read_position;
    }

    remaining = __HAL_DMA_GET_COUNTER(huart->hdmarx);
    if (remaining > UART_RX_DMA_SIZE) {
        remaining = UART_RX_DMA_SIZE;
    }
    position = UART_RX_DMA_SIZE - remaining;
    if (position >= UART_RX_DMA_SIZE) {
        position = 0U;
    }
    return (uint16_t)position;
}

/* 只抽取“上一次软件已消费 DMA 位置”到“更新生产位置”之间的真实新增字节；目标位置变小表示发生了一次真正循环回卷。
 * 调用本函数之前必须先过滤陈旧 HT/TC 边界事件，否则会把旧数据误判成新一圈数据。 */
/**
 * @brief 把 s_rx_dma_read_position 到目标生产者位置之间的新数据搬入软件环形缓冲。
 * @details 自动处理循环回卷，完成后只发布新的 read_position。

 * @param position HAL ReceiveToIdle 回调给出的 DMA 落地缓冲区新写入位置。
 */
static void uart_rx_drain_to(uint16_t position)
{
    /* 局部变量：`previous`：处理 RX DMA 新数据前的软件读位置快照，用于处理环回边界。 */
    uint16_t previous = s_rx_dma_read_position;

    if (position >= UART_RX_DMA_SIZE) {
        position = 0U;
    }
    if (position == previous) {
        return;
    }

    if (position > previous) {
        uart_rx_copy_dma_segment(previous, (uint16_t)(position - previous));
    } else {
        if (previous < UART_RX_DMA_SIZE) {
            uart_rx_copy_dma_segment(previous,
                                     (uint16_t)(UART_RX_DMA_SIZE - previous));
        }
        if (position != 0U) {
            uart_rx_copy_dma_segment(0U, position);
        }
    }
    s_rx_dma_read_position = position;
}

/** 返回软件 RX 环形缓冲已捕获且尚未消费的字节数；它不是循环 DMA 的 NDTR 剩余量。 */
uint16_t BSP_UART_Available(void)
{
    /* 局部变量：`count`：软件 RX 环形缓冲当前已接收但尚未被消费者取走的字节数；公开接口最终饱和到 16 位返回范围。 */
    uint32_t count = ring_count(&s_rx);
    return (uint16_t)((count > 65535U) ? 65535U : count);
}

/** 非阻塞消费一个原始字节；0x00 也是合法数据，只有 -1 表示当前环形缓冲为空。 */
int BSP_UART_Getc(void)
{
    /* 局部变量：`c`：从 RX 软件环形缓冲弹出的一个原始字节；0x00 也是合法数据，是否有数据由 `ring_pop()` 返回值决定。 */
    uint8_t c;
    return ring_pop(&s_rx, &c) ? (int)c : -1;
}

/** 非阻塞批量消费原始字节；不做 ASCII/协议解释，适合二进制上层协议。
 * @param buffer 调用者提供的输出缓冲区；函数从软件 RX 环形缓冲弹出数据写入此处，不保存该指针。
 * @param max_length `buffer` 的可写容量，单位字节；函数最多消费并写入这么多字节。
 */
uint16_t BSP_UART_Read(uint8_t *buffer, uint16_t max_length)
{
    if (buffer == NULL || max_length == 0U) {
        return 0U;
    }
    return (uint16_t)ring_read(&s_rx, buffer, max_length);
}

/** 查看 RX 环形缓冲下一原始字节但不移动尾指针；用于协议前视，真正推进仍需 Getc/Read。 */
int BSP_UART_Peek(void)
{
    /* 局部变量：`tail`：当前消费者尾指针快照。 */
    uint32_t tail = s_rx.tail;
    if (tail == s_rx.head) {
        return -1;
    }
    __DMB();
    return (int)s_rx.data[tail & s_rx.mask];
}

/**
 * @brief 原子丢弃软件 RX 环形缓冲与当前未完成命令行。
 * @note 不停止 DMA，也不改变硬件生产者；只清消费侧状态。
 */
void BSP_UART_RxFlush(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    s_rx.tail = s_rx.head;
    /* 同时丢弃已经进入循环 DMA落地区缓冲区、但尚未来得及复制进软件环形缓冲的残留字节，使恢复后从干净边界重新开始。 */
    if (uart_rx_dma_is_active()) {
        s_rx_dma_read_position = uart_rx_dma_write_position(&huart1);
    }
    s_line_length = 0U;
    s_line_overflow = 0U;
    __set_PRIMASK(primask);
}

/**
 * @brief 把原始接收字节解释为 CR/LF 文本命令。
 * @details 支持退格；非打印字符或超长行进入丢弃状态直到行尾，返回-1，防止残缺命令执行。

 * @param line 调用者提供的文本行缓冲区；函数只在给定容量内写入并保证成功结果以NUL结束。
 * @param max_length 调用者允许写入/读取的最大字节数；函数不会越过该容量。
 */
int BSP_UART_ReadLine(char *line, uint16_t max_length)
{
    /* 局部变量：`c`：当前从 RX 环形缓冲读取的字符值；使用 `int` 是为了同时表示 0..255 和 `BSP_UART_Getc()` 的 -1“暂无数据”。 */
    int c;

    if (line == NULL || max_length < 2U) {
        return 0;
    }

    while ((c = BSP_UART_Getc()) >= 0) {
        if (c == '\r' || c == '\n') {
            if (s_line_overflow) {
                s_line_length = 0U;
                s_line_overflow = 0U;
                line[0] = '\0';
                return -1;  /* 已经收到完整行结束符，但该行因超过允许长度而被有意丢弃；返回值用于通知上层打印错误而不是执行命令。 */
            }
            if (s_line_length == 0U) {
                continue;
            }
            if (s_line_length >= max_length) {
                s_line_length = 0U;
                line[0] = '\0';
                return -1;
            }

            uart_copy_bytes((uint8_t *)line, (const uint8_t *)s_line_buffer, s_line_length);
            line[s_line_length] = '\0';
            s_line_length = 0U;
            return 1;
        }

        if (c == '\b' || c == 0x7F) {
            if (!s_line_overflow && s_line_length != 0U) {
                --s_line_length;
            }
        } else if (c < 0x20 || c > 0x7E) {
            /* `BSP_UART_Read()/Getc()` 继续保持二进制透明；只有文本控制台的按行辅助接口拒绝不可打印字节，
             * 防止噪声/损坏输入被误执行成命令。检测到非法字节后持续丢弃直到下一个 CR/LF。 */
            ++s_rx_console_invalid_bytes;
            s_line_overflow = 1U;
        } else if (!s_line_overflow) {
            if (s_line_length < (UART_LINE_BUFFER_SIZE - 1U)) {
                s_line_buffer[s_line_length++] = (char)c;
            } else {
                /* 绝不能执行被静默截断的命令。检测到行缓冲溢出后继续丢弃输入直到下一个 CR/LF，再由应用层统一报告该行无效。 */
                s_line_overflow = 1U;
            }
        }
    }
    return 0;
}

/**
 * @brief 主循环恢复/推进点。
 * @details 处理暂存区校验、TX DMA 触发、RX 恢复。ISR 只记录必须的事件和轻量状态，
 * 重启 HAL DMA 等较复杂动作尽量留给本函数。
 */
void BSP_UART_Service(void)
{
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now;

    /* 除 HAL 错误回调外，再独立看守“启动成功但完成/错误回调永久失联”的 TX busy。超时处理只发布 abort_pending，
     * 真正 HAL_DMA_Abort/HAL_UART_AbortTransmit 仍在下面的主循环恢复链执行。 */
    now = HAL_GetTick();
    (void)uart_check_tx_inflight_timeout(now);

    /* 任一 UART 方向出现 DMA 错误都会让 STM32H7 HAL 同时清除两个外设 DMA 请求。因此在允许 `uart_tx_kick()`
     * 复用固定暂存区前，必须先静默可能仍保持 EN 的 TX 兄弟数据流。 */
    if (s_tx_dma_abort_pending != 0U) {
        if (s_tx_retry_deferred == 0U || uart_deadline_reached(now, s_tx_retry_deadline_ms)) {
            s_tx_retry_deferred = 0U;
            (void)uart_recover_tx_dma_after_uart_dma_error();
        }
    }

    /* TX 同组尚未真正 quiesce 时 uart_tx_kick() 自己会快速返回；不要因为 TX
     * 恢复退避而提前 return，否则同一次 HAL DMA 错误连带停止的 RX 会被不必要地拖延。 */
    uart_tx_kick();

    /* 错误回调首次置 recovery_pending 时仍会尽快处理；只有“上一次重启已失败”
     * 才按 10..1000ms 指数退避。这样永久故障不会在高频超级循环中反复中止/开始。 */
    if (s_rx_recovery_pending != 0U) {
        now = HAL_GetTick();
        if (s_rx_retry_deferred != 0U && !uart_deadline_reached(now, s_rx_retry_deadline_ms)) return;
        s_rx_retry_deferred = 0U;
        (void)uart_restart_rx_dma();
        return;
    }

    /* 正常健康状态不需要在几百kHz的超级循环里反复读取USART ISR/HAL RxState/DMA EN两遍。
     * 1ms兜底轮询足以捕捉“HAL 回调漏报但硬件已经wedged”的异常，同时显著减少APB寄存器访问。 */
    now = HAL_GetTick();
    if ((uint32_t)(now - s_last_health_poll_ms) >= UART_HEALTH_POLL_MS) {
        /* 局部变量：`errors`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
        uint32_t errors;
        /* 局部变量：`rx_active`：本次健康轮询对 RX DMA 三重状态（HAL RxState、USART DMAR、DMA EN）的合并结果；1 表示硬件接收链确实在运行。 */
        uint8_t rx_active;
        s_last_health_poll_ms = now;
        rx_active = uart_rx_dma_is_active();
        errors = huart1.ErrorCode | uart_hw_line_errors();
        if (((errors & (HAL_UART_ERROR_PE | HAL_UART_ERROR_FE |
                       HAL_UART_ERROR_NE | HAL_UART_ERROR_ORE)) != 0U) ||
            (((errors & HAL_UART_ERROR_DMA) != 0U) && !rx_active)) {
            uart_record_error_bits(errors);
            s_rx_recovery_pending = 1U;
        } else if (!rx_active) {
            s_rx_recovery_pending = 1U;
        }
        if (s_rx_recovery_pending != 0U) (void)uart_restart_rx_dma();
    }
}

/** 逐字段读取轻量诊断快照；不屏蔽2Mbps RX IRQ，单个32位计数读取原子，但跨字段允许相差一个事件。
 * @param diag 调用者提供的诊断结构，成功返回时写入当前计数/状态快照。
 */
void BSP_UART_GetDiagnostics(BSP_UART_Diagnostics *diag)
{
    if (diag == NULL) {
        return;
    }

    diag->tx_pending = BSP_UART_TxPending();
    diag->tx_dma_busy = s_tx_busy;
    diag->tx_dma_inflight_ms = (s_tx_busy != 0U) ? (uint32_t)(HAL_GetTick() - s_tx_dma_started_ms) : 0U;
    diag->rx_available = BSP_UART_Available();
    diag->rx_dma_active = uart_rx_dma_is_active();
    diag->rx_dropped_bytes = s_rx_dropped;
    diag->error_events = s_error_count;
    diag->parity_errors = s_error_pe;
    diag->framing_errors = s_error_fe;
    diag->noise_errors = s_error_ne;
    diag->overrun_errors = s_error_ore;
    diag->dma_errors = s_error_dma;
    diag->rx_restarts = s_rx_restarts;
    diag->rx_restart_failures = s_rx_restart_failures;
    diag->tx_start_failures = s_tx_start_failures;
    diag->tx_dma_dropped_bytes = s_tx_dma_dropped_bytes;
    diag->tx_dma_recoveries = s_tx_dma_recoveries;
    diag->tx_dma_recovery_failures = s_tx_dma_recovery_failures;
    diag->tx_dma_timeouts = s_tx_dma_timeouts;
    diag->tx_dma_starts = s_tx_dma_starts;
    diag->tx_dma_completions = s_tx_dma_completions;
    diag->tx_stage_verify_failures = s_tx_stage_verify_failures;
    diag->rx_dma_events = s_rx_dma_events;
    diag->rx_idle_events = s_rx_idle_events;
    diag->rx_ht_events = s_rx_ht_events;
    diag->rx_tc_events = s_rx_tc_events;
    diag->rx_stale_ht_events = s_rx_stale_ht_events;
    diag->rx_stale_tc_events = s_rx_stale_tc_events;
    diag->rx_position_mismatches = s_rx_position_mismatches;
    diag->rx_bytes_captured = s_rx_bytes_captured;
    diag->rx_console_invalid_bytes = s_rx_console_invalid_bytes;
    diag->tx_bytes_queued = s_tx_bytes_queued;
    diag->tx_bytes_completed = s_tx_bytes_completed;
    diag->tx_printf_dropped_messages = s_tx_printf_dropped_messages;
    diag->tx_printf_dropped_bytes = s_tx_printf_dropped_bytes;
}

/** @brief 返回 RX 软件环形缓冲因空间不足而丢弃的累计字节数；仅用于诊断，允许 32位自然回绕。 */
uint32_t BSP_UART_GetRxDroppedBytes(void)
{
    return s_rx_dropped;
}

/** @brief 返回 HAL UART 错误事件累计次数；详细 PE/FE/NE/ORE/DMA 分类请用 BSP_UART_GetDiagnostics()。 */
uint32_t BSP_UART_GetErrorCount(void)
{
    return s_error_count;
}

/** @brief 返回 TX DMA 成功启动次数，可与完成次数对照判断是否存在长期在途/异常路径。 */
uint32_t BSP_UART_GetTxDmaStartCount(void)
{
    return s_tx_dma_starts;
}

/** @brief 返回 TX DMA 正常完成回调次数。 */
uint32_t BSP_UART_GetTxDmaCompleteCount(void)
{
    return s_tx_dma_completions;
}

/** @brief 返回 ReceiveToIdle 的空闲/HT/TC 事件总计数。 */
uint32_t BSP_UART_GetRxDmaEventCount(void)
{
    return s_rx_dma_events;
}

/** @brief 返回应用层成功放入 TX 环形缓冲的累计字节数。 */
uint32_t BSP_UART_GetTxBytesQueued(void)
{
    return s_tx_bytes_queued;
}

/** @brief 返回已由 TX DMA 正常退休的累计字节数。 */
uint32_t BSP_UART_GetTxBytesCompleted(void)
{
    return s_tx_bytes_completed;
}

/** @brief 返回 BSP_Printf 因 TX 环形缓冲空间不足而整条丢弃的消息数。 */
uint32_t BSP_UART_GetTxPrintfDroppedMessages(void)
{
    return s_tx_printf_dropped_messages;
}

/** @brief 返回上述被丢弃 printf 消息对应的格式化字节累计数。 */
uint32_t BSP_UART_GetTxPrintfDroppedBytes(void)
{
    return s_tx_printf_dropped_bytes;
}

/**
 * @brief USART1 TX DMA 完成私有处理。
 * @details 只退休本次在途环形缓冲字节、发布暂存区校验待处理并累计计数；
 * 下一笔暂存区复制/DMA 开始不在回调里做。

 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 */
static void uart_on_tx_complete(UART_HandleTypeDef *huart)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`completed_length`：刚刚完成的 TX DMA 数据块长度；在原子退休区间用于推进环形缓冲尾指针。 */
    uint16_t completed_length;

    if (huart == NULL || huart->Instance != USART1) {
        return;
    }

    /* USART1 错误 IRQ 的抢占优先级高于 TX DMA complete IRQ。旧实现先推进尾指针、后清
     * s_tx_dma_length/s_tx_busy；如果高优先级错误回调恰在这个窗口抢占，它会把同一分块
     * 再退休/丢弃一次，最终破坏环形缓冲计数。这里把“验证所有权 -> 退休尾指针 -> 清忙/长度”
     * 收成一个极短的 PRIMASK 原子提交：无论完成还是错误先到，当前正在传输数据块都只退休一次。 */
    primask = __get_PRIMASK();
    __disable_irq();
    if (s_tx_busy == 0U || s_tx_dma_length == 0U) {
        __set_PRIMASK(primask);
        return;
    }

    completed_length = s_tx_dma_length;
    s_tx.tail += completed_length;
    s_tx_bytes_completed += completed_length;
    ++s_tx_dma_completions;
    s_tx_stage_verify_pending = 1U;
    s_tx_dma_length = 0U;
    s_tx_dma_started_ms = 0U;
    s_tx_busy = 0U;
    /* 只有真实 TX 完成回调才能证明发送通路健康；HAL 接受开始请求本身不算恢复成功。
     * 重试状态也属于本次所有权 retirement 的提交内容，必须在错误回调可再次运行前一致可见。 */
    uart_reset_tx_retry();
    __DMB();
    __set_PRIMASK(primask);

    /* IRQ 上下文不复制 SDRAM，也不直接启动下一次 DMA；固定暂存区的校验和重新装载由超级循环或下一次主循环
     * `BSP_UART_Write()` 负责，从而控制 ISR 最坏执行时间。 */
}

/**
 * @brief ReceiveToIdle/HT/TC 统一事件入口。
 * @details 根据 HAL_UARTEx_GetRxEventType() 区分空闲/HT/TC：HT/TC 使用固定半区/尾区
 * 边界，空闲使用 NDTR 真实位置；陈旧 HT/TC 被计数后忽略，避免重复搬运旧数据。

 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 * @param size HAL ReceiveToIdle 回调提供的 DMA 写入位置。驱动仅把它作为位置/诊断信息：HT/TC 使用固定半区边界，空闲再结合 NDTR 取得真实生产者位置。
 */
static void uart_on_rx_event(UART_HandleTypeDef *huart, uint16_t size)
{
    /* 局部变量：`event_type`：HAL 报告的 UART RX 事件类型，用于区分半传输、满传输和空闲。 */
    HAL_UART_RxEventTypeTypeDef event_type;
    /* 局部变量：`half`：UART RX DMA 循环缓冲区的一半长度，用于校验半传输事件位置。 */
    const uint16_t half = (uint16_t)(UART_RX_DMA_SIZE / 2U);
    /* 局部变量：`dma_position`：从 RX DMA 的 NDTR 换算得到的规范化生产者位置，范围 0..UART_RX_DMA_SIZE-1；用于把新字节 drain 到软件环形缓冲。 */
    uint16_t dma_position;
    /* 局部变量：`callback_position`：HAL RX 事件回调给出的 DMA 写位置，标准化后用于 drain。 */
    uint16_t callback_position;
    /* 局部变量：`made_progress`：本轮 RX 事件是否实际推进了软件读位置的布尔标志。 */
    uint8_t made_progress = 0U;

    if (huart == NULL || huart->Instance != USART1) {
        return;
    }

    ++s_rx_dma_events;
    event_type = HAL_UARTEx_GetRxEventType(huart);

    /* HAL 回调的大小可以作为诊断信息，但不能作为唯一事件顺序来源。HT/TC 是固定 DMA 边界，空闲则在线路空闲时直接读取 NDTR。
     * RX DMA 与 USART1 故意设置相同 NVIC 抢占优先级，因此两类回调不会互相嵌套并破坏单生产者软件环形缓冲或 `huart->RxEventType`。
     * 已待处理的事件仍可能按任意先后被服务，下面的陈旧边界过滤保证这种顺序差异不会造成重复抽取。 */
    callback_position = size;
    if (callback_position >= UART_RX_DMA_SIZE) {
        callback_position = 0U;
    }

    switch (event_type) {
    case HAL_UART_RXEVENT_HT:
        ++s_rx_ht_events;
        if (s_rx_dma_read_position < half) {
            uart_rx_drain_to(half);
            made_progress = 1U;
        } else {
            /* 空闲事件可能已经把数据抽取位置推进过半缓冲边界；此时迟到的 HT 已经陈旧，若再把它解释成一次回卷，
             * 会把尚未写入或上一圈残留的 SDRAM 字节复制进软件 RX 环形缓冲。 */
            ++s_rx_stale_ht_events;
        }
        break;

    case HAL_UART_RXEVENT_TC:
        ++s_rx_tc_events;
        if (s_rx_dma_read_position >= half) {
            uart_rx_drain_to(0U);
            made_progress = 1U;
        } else {
            /* 空闲可能在 DMA 回卷后才取样，并已经同时抽取“旧缓冲尾部 + 新一圈头部”；因此随后到达的 TC 已经陈旧，必须忽略。 */
            ++s_rx_stale_tc_events;
        }
        break;

    case HAL_UART_RXEVENT_IDLE:
        ++s_rx_idle_events;
        dma_position = uart_rx_dma_write_position(huart);
        if (callback_position != dma_position) {
            ++s_rx_position_mismatches;
        }
        if (dma_position != s_rx_dma_read_position) {
            made_progress = 1U;
        }
        uart_rx_drain_to(dma_position);
        break;

    default:
        /* 防御性兜底：若未来 HAL 增加新的 RX 事件类型，不让未知事件直接破坏当前边界/去重状态。 */
        dma_position = uart_rx_dma_write_position(huart);
        if (dma_position != s_rx_dma_read_position) {
            made_progress = 1U;
        }
        uart_rx_drain_to(dma_position);
        break;
    }

    /* 迟到/陈旧 IRQ 不能证明重启后的 DMA 已恢复健康；只有该回调真实推进生产边界并抽取到新接收字节后，
     * 才能清除连续失败退避状态。 */
    if (made_progress != 0U) {
        s_rx_recovery_unproven = 0U;
        uart_reset_rx_retry();
    }
}

/**
 * @brief USART1 HAL 错误回调私有处理。
 * @details 记录行/DMA 错误，标记 RX 恢复待处理；不在错误 ISR 中做长时间恢复循环。

 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 */
static void uart_on_error(UART_HandleTypeDef *huart)
{
    /* 局部变量：`errors`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint32_t errors;
    /* 局部变量：`hal_dma_error`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint8_t hal_dma_error;
    /* 局部变量：`rx_dma_error`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint8_t rx_dma_error = 0U;
    /* 局部变量：`tx_dma_error`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint8_t tx_dma_error = 0U;

    if (huart == NULL || huart->Instance != USART1) {
        return;
    }

    errors = huart->ErrorCode;

    if (huart->hdmarx != NULL && huart->hdmarx->ErrorCode != HAL_DMA_ERROR_NONE) {
        rx_dma_error = 1U;
        errors |= HAL_UART_ERROR_DMA;
    }
    if (huart->hdmatx != NULL && huart->hdmatx->ErrorCode != HAL_DMA_ERROR_NONE) {
        tx_dma_error = 1U;
        errors |= HAL_UART_ERROR_DMA;
    }
    hal_dma_error = ((errors & HAL_UART_ERROR_DMA) != 0U) ? 1U : 0U;
    uart_record_error_bits(errors);

    /* STM32H7 HAL 的关键合同：`UART_DMAError()` 会结束当前 TX 和 RX 两个 UART DMA 请求，无论最初由哪个 DMA 句柄报错。
     * 因此每一个 `HAL_UART_ERROR_DMA` 都必须触发 RX 重启，不能只检查 `hdmarx->ErrorCode`；线路 PE/FE/NE/ORE 仍按 RX 故障处理。 */
    if ((errors & (HAL_UART_ERROR_PE | HAL_UART_ERROR_FE |
                   HAL_UART_ERROR_NE | HAL_UART_ERROR_ORE)) != 0U ||
        hal_dma_error != 0U || rx_dma_error != 0U) {
        s_rx_recovery_pending = 1U;
        /* 在已经有真实正常流量证明链路健康之后出现的第一次故障立即恢复；若一次重启尚未产生任何 RX 新进展又再次故障，
         * 则视为连续失败，并对下一次中止/开始周期执行指数退避。 */
        if (s_rx_recovery_unproven != 0U) uart_schedule_rx_retry();
    }

    /* 对 `HAL_UART_ERROR_DMA`，即使真正报错的是 RX，HAL 也可能已经停止 DMAT。若此时存在在途 TX 分块，
     * 实际已经发送到线上的前缀长度无法可靠确定，兄弟 DMA数据流还可能 EN=1 却失去请求。故整块 TX 只退休/丢弃一次，
     * 再强制由主循环中止 DMA，之后暂存区才允许校验和复用。`tx_dma_error` 继续用于诊断可读性，但最终以 HAL 聚合 DMA 错误位为准。 */
    if (hal_dma_error != 0U && s_tx_busy != 0U) {
        /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (s_tx_busy != 0U) {
            if (s_tx_dma_length != 0U) {
                s_tx.tail += s_tx_dma_length;
                s_tx_dma_dropped_bytes += s_tx_dma_length;
                s_tx_stage_verify_pending = 1U;
            }
            /* 即使出现“忙=1 但长度=0”这种内部不一致状态，也必须继续阻止暂存区复用，直到主循环显式静默可能仍启用的兄弟 DMA数据流。 */
            s_tx_dma_length = 0U;
            s_tx_dma_started_ms = 0U;
            s_tx_dma_abort_pending = 1U;
            __DMB();
            s_tx_busy = 0U;
        }
        __set_PRIMASK(primask);
        uart_schedule_tx_retry();
    } else if (tx_dma_error != 0U) {
        /* 防御性处理：如果 DMA 句柄已报告错误而 HAL 聚合错误位尚未可见，也不要立即高速循环重启，仍按退避路径处理。 */
        uart_schedule_tx_retry();
    }
}

/*
 * ---------------------------------------------------------------------------
 * C 库 / 半主机重定向
 * ---------------------------------------------------------------------------
 * 目标：让 printf/putchar/getchar 最终仍复用同一套非阻塞 UART BSP，而不是启用调试器半主机
 * 或偷偷增加一套轮询 USART 发送。不同 Arm 运行期所需符号略有差异，下面分支只做最小转发。
 *
 * BSP_UART_Putc() 是尽力式非阻塞接口，所以标准库 printf 同样不能作为“可靠发送并等待完成”
 * 的协议原语；需要可靠流控时应直接使用 BSP_UART_Write() + 上层状态机/确认机制。
 * ---------------------------------------------------------------------------
 */
#if defined(__MICROLIB)
/** C 库字符输出钩子：统一转发到 BSP_UART_Putc()，不直接操作 USART。
 * @param ch C 运行库要求输出的字符；低 8 位送入 BSP UART。
 * @param f C 运行库 FILE 参数；裸机重定向不使用其宿主文件语义。
 */
int fputc(int ch, FILE *f) { (void)f; (void)BSP_UART_Putc((uint8_t)ch); return ch; }
/** C 库字符输入钩子：统一转发到非阻塞 BSP_UART_Getc()。
 * @param f C 运行库 FILE 参数；裸机重定向不使用其宿主文件语义。
 */
int fgetc(FILE *f) { (void)f; return BSP_UART_Getc(); }
#elif defined(__ARMCC_VERSION)
__asm(".global __use_no_semihosting");

FILE __stdout; /**< Arm C 库标准输出流对象；底层字符写入最终经本文件的非阻塞 UART 路径发送。 */

FILE __stdin; /**< Arm C 库标准输入流对象；保留给标准库 ABI，实际命令行输入由 UART RX 环形缓冲提供。 */
/** C 库字符输出钩子：统一转发到 BSP_UART_Putc()，不直接操作 USART。
 * @param ch C 运行库要求输出的字符；低 8 位送入 BSP UART。
 * @param f C 运行库 FILE 参数；裸机重定向不使用其宿主文件语义。
 */
int fputc(int ch, FILE *f) { (void)f; (void)BSP_UART_Putc((uint8_t)ch); return ch; }
/** C 库字符输入钩子：统一转发到非阻塞 BSP_UART_Getc()。
 * @param f C 运行库 FILE 参数；裸机重定向不使用其宿主文件语义。
 */
int fgetc(FILE *f) { (void)f; return BSP_UART_Getc(); }
/**
 * @brief Arm C 库在禁用半主机的裸机环境下的进程退出桩实现。
 * @param x 运行库传入的退出码；裸机固件没有宿主进程可返回，因此忽略。
 * @details 永久停在空循环，防止链接器回退到半主机的 `exit()` 路径；正常业务代码不应主动调用 exit()。
 */
void _sys_exit(int x) { (void)x; for (;;) {} }
/** Arm 运行期 TTY 字符输出钩子，同样复用 BSP UART。
 * @param ch C 运行库要求输出的字符；低 8 位送入 BSP UART。
 */
void _ttywrch(int ch) { (void)BSP_UART_Putc((uint8_t)ch); }
/**
 * @brief 为 Arm C 运行库提供裸机命令行兼容桩，避免回退到半主机。
 * @param cmd 运行库传入的命令行字符串指针；函数原样返回该指针。
 * @param len 兼容 ABI 传入的字符串长度；裸机实现不需要解析，因此仅显式忽略。
 * @return 原样返回 @p cmd，不分配、不复制也不修改字符串。
 */
char *_sys_command_string(char *cmd, int len) { (void)len; return cmd; }
#elif defined(__GNUC__)
/**
 * @brief C 库 write 重定向到 BSP_UART_Write。
 * @param fd C 运行库文件描述符；裸机实现不区分 stdout/stderr 的物理 UART。
 * @param ptr `_write` 时为待发送字节；`_read` 时为接收目标缓冲。
 * @param len 请求传输的字节数；<=0 时不访问 `ptr`。
 * @warning 仍然是非阻塞语义；标准库上层若假设“必然一次写完”，应优先直接用 BSP_Printf。
 */
int _write(int fd, char *ptr, int len)
{
    /* 局部变量：`total`：当前 `_write()` 已经成功送入 BSP UART 的累计字节数。 */
    int total = 0;
    (void)fd;
    while (len > 0) {
        /* 局部变量：`chunk`：当前准备提交给 DMA/UART/SPI 的连续数据块长度；不会超过底层一次传输允许的上限。 */
        uint16_t chunk = (uint16_t)((len > 65535) ? 65535 : len);
        /* 局部变量：`n`：本轮实际成功写入 UART TX 软件环形缓冲的字节数；当前 BSP 合同保证范围为 `0..chunk`。 */
        int n = BSP_UART_Write((const uint8_t *)ptr, chunk);
        total += n;
        ptr += n;
        len -= n;
        if (n < (int)chunk) break;
    }
    return total;
}
/** C 库 read 重定向到当前 RX 软件环形缓冲；无数据时不主动阻塞。
 * @param fd C 运行库文件描述符；裸机实现不区分 stdout/stderr 的物理 UART。
 * @param ptr `_write` 时为待发送字节；`_read` 时为接收目标缓冲。
 * @param len 请求传输的字节数；<=0 时不访问 `ptr`。
 */
int _read(int fd, char *ptr, int len)
{
    /* 局部变量：`c`：当前从 RX 环形缓冲读取的字符值；使用 `int` 是为了同时表示 0..255 和 `BSP_UART_Getc()` 的 -1“暂无数据”。 */
    int c;
    (void)fd;
    if (len <= 0 || ptr == NULL) return 0;
    c = BSP_UART_Getc();
    if (c < 0) return 0;
    *ptr = (char)c;
    return 1;
}
#endif

/* HAL UART 回调直接保留在 UART 驱动实现文件中，不再额外创建只做转发、没有状态所有权意义的独立翻译单元。 */
/** HAL 弱定义回调路由：只把 USART1 RX 事件交给本驱动私有状态机。
 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 * @param size HAL ReceiveToIdle 回调提供的 DMA 写入位置。驱动仅把它作为位置/诊断信息：HT/TC 使用固定半区边界，空闲再结合 NDTR 取得真实生产者位置。
 */
void HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t size)
{
    uart_on_rx_event(huart, size);
}

/** HAL 弱定义回调路由：USART1 TX 完成 -> uart_on_tx_complete()。
 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 */
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    uart_on_tx_complete(huart);
}

/** HAL 弱定义回调路由：USART1 错误 -> uart_on_error()。
 * @param huart HAL UART句柄；回调/私有处理函数只接受本工程USART1实例，其他句柄会被忽略或拒绝。
 */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    uart_on_error(huart);
}
