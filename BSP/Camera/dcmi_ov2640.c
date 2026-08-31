/**
 * @file dcmi_ov2640.c
 * @brief OV2640 RGB565 连续采集、双槽 DMA 所有权、错误恢复和运行时调参实现。
 *
 * @details
 * 本文件是摄像头 BSP 的“运行时核心”，上层应用层只应通过 dcmi_ov2640.h 的接口取得完整帧，
 * 不应直接读取 DCMI/DMA 寄存器，也不应把 `s_camera_ring` 当普通数组长期持有。驱动把一个
 * 连续采集链拆成四个相互独立但必须保持一致的层次：
 *
 * 1. **SCCB 控制面**：初始化传感器、选择 DSP/传感器寄存器组、设置 RGB565/尺寸/特效；
 * 2. **DCMI + DMA 数据面**：硬件持续把像素写入 NC SDRAM 的两个帧槽位；
 * 3. **所有权/发布**：IRQ 只把“哪一帧已经完整”发布成就绪，主循环再获取/释放；
 * 4. **健康监测与恢复**：错误回调只投递邮箱，OV2640_Service() 负责停止、退避和重启。
 *
 * @section camera_slot_state 两槽所有权状态机
 * 每个槽位只能处于 `CAMERA_SLOT_FREE`（空闲）/`CAMERA_SLOT_CAPTURING`（采集中）/`CAMERA_SLOT_READY`（就绪）/`CAMERA_SLOT_ACQUIRED`（已借用）之一：
 * - `CAMERA_SLOT_FREE`（空闲）：软件没有消费者持有，DMA 当前也没有声明正在写；
 * - `CAMERA_SLOT_CAPTURING`（采集中）：硬件正在或即将写该槽位，CPU 绝不能把它当完整帧读取；
 * - `CAMERA_SLOT_READY`（就绪）：生产者已在完整帧边界发布，尚未被应用层获取；
 * - `CAMERA_SLOT_ACQUIRED`（已借用）：应用层正在复制/处理该帧，释放前仍可能被更快的 DMA 追上。
 *
 * 由于“DMA 内存目标切换”早于“CPU 进入 HT/帧回调”，仅靠 ISR 更新状态会存在一个
 * IRQ 延迟窗口。`ov2640_hw_writing_slot()` 会直接读取 CT/NDTR，把硬件当前写入者当作最终
 * 事实；TryAcquire 和 FrameIsValid 都会再次核对它。R8 还记录获取时的双帧环 DMA 写游标，解决硬件已经
 * 覆盖完借用槽并切走、而 DCMI 帧 IRQ 尚未更新软件序号的更窄窗口。因此关闭 CPU 中断并不等于暂停 DMA，
 * 维护时不能删掉这些硬件二次检查。
 *
 * @section camera_dma_strategy DMA 两种组织方式
 * `2 * frame_words <= 65535` 时使用单数据流循环：整个 DMA 缓冲区是连续两帧，HT 表示
 * 槽0 完整、帧表示槽1 完整；超过 65535 时依赖 STM32H7 HAL_DCMI_Start_DMA() 的
 * 多路缓冲区分支，M0/M1 各对应一整帧，帧回调通过 CT 位判断刚完成的目标。
 * 两种路径共享同一所有权协议，因此公开接口不需要知道底层采用哪种 DMA 形态。
 *
 * @section camera_memory_order 内存与并发约束
 * 摄像头环形缓冲放在 MPU 标记为不可缓存的 SDRAM 区，避免 DMA->CPU 每帧失效；但
 * 不可缓存并不能替代 CPU 的执行顺序屏障。就绪/序号、错误邮箱、进展有效
 * 等跨 ISR/主循环字段仍使用 `__DMB()` 做释放/获取顺序约束。`volatile` 只防止编译器
 * 把访问消掉，不是锁，也不能暂停 DMA。
 *
 * @warning
 * 本文件假设 `OV2640_BUFFER_COUNT == 2`。若要扩成三缓冲或四缓冲，必须同时重做 HT/帧/CT
 * 映射、槽位选择、丢帧策略和 HAL 多路缓冲区约束，不能只修改宏常量。
 */
#include "dcmi_ov2640.h"
#include "dcmi_ov2640_cfg.h"
#include "sccb.h"
#include "bsp_memory.h"

#include <stddef.h>

#define OV2640_SEL_REG             0xFFU
#define OV2640_SEL_DSP             0x00U
#define OV2640_SEL_SENSOR          0x01U
#define OV2640_SENSOR_COM7         0x12U
#define OV2640_SENSOR_REG04        0x04U
#define OV2640_SENSOR_PIDH         0x0AU
#define OV2640_SENSOR_PIDL         0x0BU
#define OV2640_DSP_RESET           0xE0U

#define OV2640_PWDN_OFF() HAL_GPIO_WritePin(OV2640_PWDN_GPIO_Port, OV2640_PWDN_Pin, GPIO_PIN_RESET)
#define OV2640_PWDN_ON()  HAL_GPIO_WritePin(OV2640_PWDN_GPIO_Port, OV2640_PWDN_Pin, GPIO_PIN_SET)

/* 当前实现使用 DCMI 连续，并按两帧总字数自动选择 DMA 组织方式：
 * 1) <=65535：单数据流循环；HT 发布槽0，HAL DMA-TC 后的帧发布槽1；
 * 2) >65535：直接利用 STM32H7 HAL_DCMI_Start_DMA() 的官方多路缓冲区分支。
 *    对最大 320x240 RGB565，两帧=76800 个32位字，HAL 正好二分为 38400 个32位字/目标，
 *    M0/M1 各是一整帧；帧回调读取 DMA CT 位判断刚完成的槽位。
 * 两条路径都不覆盖 HAL 私有 TC 回调；DCMI 常驻中断只保留 ERR/OVR。 */
#define OV2640_CAPTURE_ERROR_IT_MASK (DCMI_IT_ERR | DCMI_IT_OVR)
#define OV2640_CAPTURE_ALL_IT_MASK   (DCMI_IT_FRAME | DCMI_IT_LINE | DCMI_IT_VSYNC | DCMI_IT_ERR | DCMI_IT_OVR)
#define OV2640_CAPTURE_TIMEOUT_MS    1000U
#define OV2640_RETRY_BASE_MS           50U
#define OV2640_RETRY_MAX_MS          1000U

/* 当前所有权发布逻辑、单路循环的半缓冲/满缓冲边界以及 HAL DBM 的 M0/M1 映射
 * 都是严格围绕“两槽”协议设计的。若只把公开槽位常量改大而不同时重构这些路径，会造成槽位
 * 发布、消费和 DMA 目标映射静默错位，因此禁止把“改数组大小”误当成可直接扩容。 */
#if OV2640_BUFFER_COUNT != 2U
#error "OV2640 capture ownership currently requires exactly two frame slots."
#endif

/* 把当前双帧底层存储合同固化到编译期：摄像头环形缓冲必须完整落在 4 MiB NC SDRAM，
 * 且 RGB565 帧长度必须能无余数换算成 DCMI/DMA 使用的 32 位字数。 */
MEM_STATIC_ASSERT((OV2640_MAX_FRAME_BYTES % sizeof(uint32_t)) == 0U, camera_frame_must_be_word_aligned);
MEM_STATIC_ASSERT((OV2640_BUFFER_COUNT * OV2640_MAX_FRAME_BYTES) <= MEM_SDRAM_NOCACHE_SIZE,
                  camera_ring_must_fit_noncache_sdram);

typedef enum {
    CAMERA_SLOT_FREE = 0,
    CAMERA_SLOT_CAPTURING,
    CAMERA_SLOT_READY,
    CAMERA_SLOT_ACQUIRED
} CameraSlotState;

#define CAMERA_IRQ_ERROR 0x01U

/*
 * 两块摄像头帧在 NC SDRAM 中连续排布。单路循环路径把整个数组视为一个
 * 2-帧环形缓冲；HAL 双路缓冲区路径则让 M0/M1 分别指向槽0/槽1。
 * 数组按 OV2640 320x240 最大帧预留，运行时槽1 仍严格按当前 s_frame_words 计算，
 * 因此 240x240 裁剪不会在两个有效帧之间留下空洞。
 */

static uint32_t s_camera_ring[OV2640_BUFFER_COUNT * OV2640_MAX_FRAME_WORDS] MEM_SDRAM_DMA; /**< 两帧最大 320x240 的 OV2640 DCMI DMA 原始存储区；位于 NC SDRAM，按当前 `s_frame_words` 紧密划分运行时槽位。 */

static OV2640_Frame s_public_frames[OV2640_BUFFER_COUNT]; /**< 向上层返回的两个帧描述符；只包含槽位数据地址、尺寸、序号等元数据，不复制像素。 */

static volatile uint8_t s_slot_state[OV2640_BUFFER_COUNT]; /**< 每个摄像头槽位的软件所有权状态：`CAMERA_SLOT_FREE`（空闲）/`CAMERA_SLOT_CAPTURING`（采集中）/`CAMERA_SLOT_READY`（就绪）/`CAMERA_SLOT_ACQUIRED`（已借用）；消费者获取/释放必须与硬件当前 DMA target 交叉校验。 */

static volatile uint32_t s_irq_events; /**< DCMI/DMA ISR 发布给主循环的事件位事件邮箱；服务取走后推进恢复/统计。 */

static volatile uint32_t s_irq_error; /**< ISR 锁存的摄像头错误位；具体恢复统一留给主循环。 */

static uint8_t s_initialized; /**< OV2640 SCCB 配置、尺寸和内部软件状态是否已成功初始化。 */

static volatile uint8_t s_streaming; /**< 上层请求的目标状态：1 表示希望持续采集；它不等价于硬件 DMA 此刻真的在运行。 */

static volatile uint8_t s_dma_running; /**< DCMI/DMA 当前实际运行状态；公开启动成功必须同时证明该位为 1。 */

static uint16_t s_width; /**< 当前 OV2640 输出有效宽度，单位像素。 */

static uint16_t s_height; /**< 当前 OV2640 输出有效高度，单位像素。 */

static uint32_t s_frame_words; /**< 单帧 DCMI DMA 长度，单位 32 位字；用于槽位地址、NDTR 和帧边界计算。 */

static volatile uint8_t s_dma_double_buffer; /**< 当前是否使用 HAL/硬件 DBM M0/M1 双缓冲区模式；0 表示单数据流循环两帧环。 */

static volatile uint32_t s_sequence; /**< 全局成功采集帧序号生成器；每完成一帧递增并写入对应槽位序号。 */

static volatile uint32_t s_slot_sequence[OV2640_BUFFER_COUNT]; /**< 每个槽位最近一次完成帧的序号，用于消费者判断新旧和诊断丢帧。 */

static uint32_t s_acquire_dma_cursor[OV2640_BUFFER_COUNT]; /**< 每个被应用层借用槽位在获取瞬间记录的 DMA 环形写游标，单位 32 位字；用于检测“DMA 已覆盖该槽后又离开、但帧 IRQ 尚未更新序号”的极窄窗口。 */

static volatile uint8_t s_acquire_cursor_valid[OV2640_BUFFER_COUNT]; /**< `s_acquire_dma_cursor[]` 是否仍属于当前 ACQUIRED 代次；ISR 一旦确认该槽被生产者重新使用就清零。 */

static volatile uint32_t s_frames; /**< DCMI 已完成的有效采集帧累计数。 */

static volatile uint32_t s_errors; /**< 摄像头采集/恢复错误累计数。 */

static uint32_t s_start_fail; /**< 启动 DCMI/DMA 失败次数。 */

static uint32_t s_restarts; /**< 采集链路成功重启次数。 */

static volatile uint32_t s_dropped_ready; /**< 新帧到达时不得不覆盖/丢弃旧就绪槽位的累计次数。 */

static volatile uint32_t s_consumer_late; /**< 消费者持有 ACQUIRED 槽位太久、硬件已追上该槽而触发的延迟消费诊断的次数。 */

static uint32_t s_backpressure; /**< 因槽位所有权不允许继续正常推进而产生的背压次数。 */

static uint32_t s_last_error; /**< 最近一次 HAL DCMI/DMA/驱动错误码快照。 */

static uint16_t s_sensor_id; /**< 初始化时经 SCCB 读取并验证的 OV2640 芯片 ID。 */

static uint32_t s_fps_window_ms; /**< 当前摄像头 FPS 统计窗口开始时刻的 HAL Tick。 */

static uint32_t s_fps_window_frames_snapshot; /**< FPS 窗口开始时 `s_frames` 基线。 */

static uint32_t s_fps_x10; /**< 最近计算的采集 FPS×10，例如 299 表示 29.9 FPS。 */

static volatile uint32_t s_last_progress_ms; /**< 最近一次确认 DCMI 有帧进展/事件的 HAL tick，用于看门狗超时。 */

static volatile uint8_t s_progress_valid; /**< `s_last_progress_ms` 是否已经包含有效采集进展基线。 */

static uint32_t s_retry_not_before_ms; /**< 错误后下一次允许自动重启 DCMI/DMA 的最早 tick。 */

static uint32_t s_timeouts; /**< 采集看门狗判断“长时间无进展”的累计次数。 */

static volatile uint32_t s_consecutive_failures; /**< 连续启动/运行失败计数；成功采集后清零，用于限制故障重试风暴。 */

/**
 * @brief 把逻辑槽位编号换算为当前采集尺寸下的 DMA 帧起始地址。
 * @param slot 目标槽号，当前合法值仅 0 或 1；调用者在进入本辅助函数前保证范围有效。
 * @return 指向 NC SDRAM 摄像头环形缓冲中该帧第一个 32位字的指针。
 * @details
 * 数组按最大 320x240 预留，但两个运行时槽位使用 `s_frame_words` 紧密排列，而不是固定按
 * `OV2640_MAX_FRAME_WORDS` 间隔。因此 240x240 等较小裁剪时，HAL 看到的两帧仍是一个连续环形缓冲，
 * HT/TC 边界才能与实际帧边界保持一致。
 */
static uint32_t *ov2640_slot_ptr(uint8_t slot)
{
    return &s_camera_ring[(uint32_t)slot * s_frame_words];
}

/*
 * DMA 在帧边界会先切换内存目标，随后 CPU 才进入 HT/帧回调。
 * 因而仅依赖回调更新的软件 slot_state 会有一个很短的 IRQ 延迟窗口：
 * 硬件已经开始覆盖下一槽位，但该槽位仍可能显示就绪/ACQUIRED。
 * 这里直接读取 DMA 当前写目标，供消费者在关中断临界区内做第二重所有权校验。
 */
/**
 * @brief 直接读取 DMA 硬件状态，判断“此刻真正正在被 DMA 写”的摄像头槽位。
 * @return 0/1 表示当前写入者；-1 表示 DMA 未运行、句柄无效或尚未配置有效帧尺寸。
 * @details
 * DBM 路径读取 `DMA_SxCR.CT`：CT 表示当前目标。单路循环路径没有 CT，因此根据 NDTR
 * 位于两帧总长度的哪一半推导写入者。此函数故意绕过软件 `s_slot_state[]`，用来关闭 DMA 目标
 * 已切换、但 HT/帧 IRQ 尚未执行时的所有权窗口。
 * @note 即使 PRIMASK=1，DMA 仍可继续推进 NDTR/CT，所以临界区内也允许且需要调用本函数。
 */
static int8_t ov2640_hw_writing_slot(void)
{
    /* 局部变量：`hdma`：DCMI 当前绑定的 DMA 句柄借用指针；用于读取 DMA 数据流、CT/NDTR 或启动/回调状态，不转移句柄所有权。 */
    DMA_HandleTypeDef *hdma = hdcmi.DMA_Handle;
    /* 局部变量：`stream`：当前外设对应的 DMA 数据流寄存器块指针；只借用 HAL 句柄中的硬件实例，不改变句柄所有权。 */
    DMA_Stream_TypeDef *stream;
    /* 局部变量：`remaining`：DMA NDTR 或当前地址区间尚未处理的剩余数量；单位由所在函数的硬件配置决定。 */
    uint32_t remaining;

    if (!s_dma_running || hdma == NULL || hdma->Instance == NULL || s_frame_words == 0U) return -1;
    stream = (DMA_Stream_TypeDef *)hdma->Instance;

    if (s_dma_double_buffer) {
        return ((stream->CR & DMA_SxCR_CT) != 0U) ? 1 : 0;
    }

    /* 单路循环的 NDTR 覆盖两个连续帧：
     *   (frame_words, 2*frame_words] => 槽0 正在写；
     *   (0, frame_words]             => 槽1 正在写。
     * NDTR==0 是重装操作边界，下一笔 DMA 将重新进入槽0，保守按槽0 处理。 */
    remaining = stream->NDTR;
    if (remaining == 0U || remaining > s_frame_words) return 0;
    return 1;
}


/**
 * @brief 对两槽连续采集环做一次尽量自洽的硬件写游标采样。
 * @param cursor_words 成功时返回 DMA 在“槽0 后接槽1”的逻辑双帧环中的当前位置，单位 32 位字，范围 `0..2*s_frame_words-1`。
 * @param writing_slot 成功时返回该游标所属的当前硬件写槽，值只能为 0 或 1。
 * @return 1=取得可用快照；0=DMA 未运行、句柄/长度非法，或 DBM 恰在切换目标导致多次采样都无法得到一致 CT。
 * @details
 * 单路循环模式可直接由 `NDTR` 换算出整个双帧环的当前位置。DBM 模式的 `NDTR` 只描述当前
 * M0/M1 目标，因此必须把 `CT` 与 `NDTR` 组合成统一游标。读取顺序采用“CT -> NDTR -> CT”并在
 * CT 变化时重试，避免恰好跨越 M0/M1 切换点时把旧目标的 NDTR 与新目标的 CT 拼成不存在的状态。
 *
 * 这个游标不是为了替代 HAL 帧回调，而是给消费者二次校验提供一个独立于 IRQ 延迟的硬件证据：
 * 即使 DMA 已经完整覆盖某个 ACQUIRED 槽并切到另一槽，只要从获取时游标到当前游标的前向路径
 * 穿过了该槽起点，就能判定原借用帧已经失效。
 * @note DBM 在 `NDTR==0` 的瞬时边界无法可靠判断 CT/重装先后，本函数直接返回 0，让调用者保守丢弃本帧；
 *       该条件只存在于极短硬件边界，不应以猜测方式返回可能错误的所有权结论。
 */
static uint8_t ov2640_hw_ring_cursor(uint32_t *cursor_words, int8_t *writing_slot)
{
    /* 局部变量：`hdma`：DCMI 当前绑定的 DMA 句柄借用指针；仅用于读取数据流寄存器，不转移句柄所有权。 */
    DMA_HandleTypeDef *hdma = hdcmi.DMA_Handle;
    /* 局部变量：`stream`：当前 DCMI DMA 数据流寄存器块；只读 CT/NDTR，不在这里修改 DMA 配置。 */
    DMA_Stream_TypeDef *stream;
    /* 局部变量：`ring_words`：两帧逻辑环总长度，单位 32 位字。 */
    uint32_t ring_words;
    /* 局部变量：`remaining`：本次硬件采样看到的 NDTR 剩余传输字数。 */
    uint32_t remaining;
    /* 局部变量：`cr_before`：DBM 采样前读取的 DMA CR 快照，只关心 CT 当前目标位。 */
    uint32_t cr_before;
    /* 局部变量：`cr_after`：读取 NDTR 后再次读取的 DMA CR 快照；与 `cr_before` 的 CT 比较可判断采样期间是否切槽。 */
    uint32_t cr_after;
    /* 局部变量：`slot`：由稳定 CT 或单路环游标推导出的当前硬件写槽。 */
    uint8_t slot;
    /* 局部变量：`attempt`：DBM 在目标切换边界最多重试的次数，避免无界自旋。 */
    uint32_t attempt;

    if (cursor_words == NULL || writing_slot == NULL || !s_dma_running ||
        hdma == NULL || hdma->Instance == NULL || s_frame_words == 0U) return 0U;

    ring_words = s_frame_words * OV2640_BUFFER_COUNT;
    if (ring_words == 0U) return 0U;
    stream = (DMA_Stream_TypeDef *)hdma->Instance;

    if (!s_dma_double_buffer) {
        remaining = stream->NDTR;
        if (remaining > ring_words) return 0U;
        if (remaining == 0U) {
            /* 单路循环在 NDTR=0 后将立即重装到环首；按“下一笔写槽0”保守归一化到游标 0。 */
            *cursor_words = 0U;
            *writing_slot = 0;
            return 1U;
        }
        *cursor_words = ring_words - remaining;
        *writing_slot = (*cursor_words < s_frame_words) ? 0 : 1;
        return 1U;
    }

    for (attempt = 0U; attempt < 4U; ++attempt) {
        cr_before = stream->CR;
        remaining = stream->NDTR;
        cr_after = stream->CR;
        if (((cr_before ^ cr_after) & DMA_SxCR_CT) != 0U) continue;
        if (remaining == 0U || remaining > s_frame_words) return 0U;

        slot = ((cr_after & DMA_SxCR_CT) != 0U) ? 1U : 0U;
        *cursor_words = ((uint32_t)slot * s_frame_words) + (s_frame_words - remaining);
        if (*cursor_words >= ring_words) *cursor_words -= ring_words;
        *writing_slot = (int8_t)slot;
        return 1U;
    }
    return 0U;
}

/**
 * @brief 判断 DMA 从获取时游标前进到当前游标的过程中是否已经进入指定借用槽。
 * @param start_cursor 获取帧时记录的双帧环游标，单位 32 位字。
 * @param end_cursor 当前双帧环游标，单位 32 位字。
 * @param acquired_slot 应用层当前借用的槽号，只允许 0 或 1。
 * @return 1=前向路径已经到达/越过该槽起点，原帧可能已被覆盖；0=尚未进入该槽。
 * @details
 * 两槽 DMA 始终按槽0 -> 槽1 -> 槽0 的方向循环。获取成功时硬件写槽必定与借用槽不同，
 * 因此“DMA 是否碰到借用槽”可简化为比较本次前向移动距离与“从获取游标到借用槽起点”的距离。
 * 该判断只负责补上帧 IRQ 极短延迟窗口；若 CPU 真被阻塞超过完整双帧环，正常帧回调已经会通过
 * `s_slot_sequence[]`/状态变化判旧句柄失效，所以这里不尝试单独统计多圈次数。
 */
static uint8_t ov2640_dma_cursor_reached_slot(uint32_t start_cursor, uint32_t end_cursor, uint8_t acquired_slot)
{
    /* 局部变量：`ring_words`：两帧逻辑环总长度，单位 32 位字。 */
    uint32_t ring_words = s_frame_words * OV2640_BUFFER_COUNT;
    /* 局部变量：`slot_start`：被借用槽在逻辑双帧环中的起始游标。 */
    uint32_t slot_start;
    /* 局部变量：`travel`：DMA 从获取点到当前点按环前向移动的模环距离。 */
    uint32_t travel;
    /* 局部变量：`to_slot`：从获取点前向走到被借用槽起点所需的模环距离。 */
    uint32_t to_slot;

    if (ring_words == 0U || acquired_slot >= OV2640_BUFFER_COUNT ||
        start_cursor >= ring_words || end_cursor >= ring_words) return 1U;

    slot_start = (uint32_t)acquired_slot * s_frame_words;
    travel = (end_cursor >= start_cursor) ? (end_cursor - start_cursor)
                                           : ((ring_words - start_cursor) + end_cursor);
    to_slot = (slot_start >= start_cursor) ? (slot_start - start_cursor)
                                            : ((ring_words - start_cursor) + slot_start);

    /* 获取成功时 start_cursor 不应位于借用槽起点；若出现该异常，宁可判失效也不冒险提交撕裂帧。 */
    if (to_slot == 0U) return 1U;
    return (travel >= to_slot) ? 1U : 0U;
}

/**
 * @brief 把“硬件已经开始写某槽位”这一事实同步回软件所有权状态。
 * @param writing_slot 已由 CT/NDTR 确认的当前 DMA 写入者。
 * @details
 * 若软件还把该槽标成就绪或 ACQUIRED，说明消费者已经跟不上生产者：计入 `consumer_late`，
 * 就绪被覆盖时还计入 `dropped_ready`。最终无条件改为 CAPTURING，确保后续应用层不会继续把该槽
 * 当稳定帧使用。这里是“硬件事实优先于软件状态”的统一收口点。
 */
static void ov2640_reconcile_hw_writer(uint8_t writing_slot)
{
    /* 局部变量：`state`：当前硬件写入槽位的软件所有权状态快照；若仍是就绪/ACQUIRED，说明消费者已经落后于 DMA，并据此记账。 */
    uint8_t state;
    if (writing_slot >= OV2640_BUFFER_COUNT) return;
    state = s_slot_state[writing_slot];
    if (state == CAMERA_SLOT_READY || state == CAMERA_SLOT_ACQUIRED) {
        ++s_consumer_late;
        if (state == CAMERA_SLOT_READY) ++s_dropped_ready;
    }
    s_acquire_cursor_valid[writing_slot] = 0U;
    s_slot_state[writing_slot] = CAMERA_SLOT_CAPTURING;
}

/**
 * @brief 摄像头驱动内部的 8位 SCCB 寄存器写适配层。
 * @param reg 当前已选择寄存器组中的寄存器地址。
 * @param value 要写入的 8位数据。
 * @return 1 表示 SCCB 完整事务得到 ACK；0 表示任一阶段失败。
 * @note 保留这一层是为了让传感器逻辑不依赖 SCCB 具体实现，后续若换硬件 I2C/SCCB 可集中替换。
 */
static uint8_t ov2640_write(uint8_t reg, uint8_t value)
{
    return SCCB_WriteReg(reg, value);
}

/**
 * @brief 摄像头驱动内部的 8位 SCCB 寄存器读适配层。
 * @param reg 当前寄存器组中的寄存器地址。
 * @param value 成功时接收寄存器值；不能为空。
 * @return 1=读取成功，0=通信失败或输出参数非法。
 */
static uint8_t ov2640_read(uint8_t reg, uint8_t *value)
{
    return SCCB_ReadRegChecked(reg, value);
}

/**
 * @brief 顺序执行以 `{register,value}` 组成、以 `{0,0}` 结束的 OV2640 配置表。
 * @param table 配置表首地址；NULL 直接判失败。
 * @return 1=全部条目均写成功；0=某一条 SCCB 写失败，后续条目不再执行。
 * @details
 * OV2640 初始化表存在寄存器组-select 和顺序依赖，因此这里采用快速失败严格按表顺序写入，不能为了
 * “加速”随意重排、合并或并行化。终止条件只检查寄存器==0，与现有厂商 table 合同保持一致。
 */
static uint8_t ov2640_write_table(const uint8_t (*table)[2])
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    if (table == NULL) return 0U;
    for (i = 0U; table[i][0] != 0U; ++i) {
        if (!ov2640_write(table[i][0], table[i][1])) return 0U;
    }
    return 1U;
}

/**
 * @brief 传感器上电/软复位阶段使用的毫秒级阻塞延时封装。
 * @param ms 延时时间，单位毫秒。
 * @details 只用于初始化/复位的低频控制路径；视频采集运行期不应加入 HAL_Delay，否则会饿死应用层超级循环。
 */
static void ov2640_delay_ms(uint32_t ms)
{
    HAL_Delay(ms);
}

/**
 * @brief 通过 PWDN 硬件时序和 COM7 软件复位把 OV2640 恢复到可配置基线。
 * @return 1=PWDN 时序完成且 COM7 复位写入成功；0=SCCB 写失败。
 * @details
 * 先拉高 PWDN 再释放，随后切到传感器寄存器组写 COM7=0x80。最后保留稳定时间，让内部 PLL/DSP
 * 完成复位；调用者必须在此之后再读 PID、写初始化表。
 */
static uint8_t ov2640_reset_sensor(void)
{
    OV2640_PWDN_ON();
    ov2640_delay_ms(5U);
    OV2640_PWDN_OFF();
    ov2640_delay_ms(8U);

    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_SENSOR)) return 0U;
    if (!ov2640_write(OV2640_SENSOR_COM7, 0x80U)) return 0U;
    ov2640_delay_ms(10U);
    return 1U;
}

/**
 * @brief 读取 OV2640 PIDH/PIDL 并组合成 16位传感器 ID。
 * @return 正常常见为 0x2640/0x2642；SCCB 任一步失败时返回 0。
 * @details 函数会显式切回传感器寄存器组，避免上一次 DSP 参数访问留下错误寄存器组导致误读。
 */
uint16_t OV2640_ReadID(void)
{
    /* 局部变量：`high`：OV2640 PIDH 寄存器读出的芯片 ID 高 8 位；仅在本次识别事务中使用。 */
    uint8_t high = 0U;
    /* 局部变量：`low`：OV2640 PIDL 寄存器读出的芯片 ID 低 8 位；与 `high` 组合成最终 16 位传感器 ID。 */
    uint8_t low = 0U;

    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_SENSOR)) return 0U;
    if (!ov2640_read(OV2640_SENSOR_PIDH, &high)) return 0U;
    if (!ov2640_read(OV2640_SENSOR_PIDL, &low)) return 0U;
    return (uint16_t)(((uint16_t)high << 8U) | low);
}

/**
 * @brief 配置 OV2640 DSP 输出尺寸寄存器 0x5A/0x5B/0x5C。
 * @param width 目标宽度，必须非零且 4 像素对齐。
 * @param height 目标高度，必须非零且 4 像素对齐。
 * @return 1=全部寄存器写成功；0=尺寸非法或 SCCB 失败。
 * @details
 * OV2640 这些尺寸寄存器以 1/4 像素为编码单位，因此先除以 4，再把高位拆入 0x5C。当前初始化先让
 * 传感器/DSP 输出 320x240，再用 DCMI 裁剪取得最终视图；不要把本函数与 MCU 侧裁剪混为一谈。
 */
static uint8_t ov2640_set_framesize(uint16_t width, uint16_t height)
{
    /* 局部变量：`w4`：OV2640 DSP 窗口宽度换算成以 4 像素为单位的寄存器值。 */
    uint16_t w4;
    /* 局部变量：`h4`：OV2640 DSP 窗口高度换算成以 4 像素为单位的寄存器值。 */
    uint16_t h4;

    if (width == 0U || height == 0U || (width & 3U) != 0U || (height & 3U) != 0U) return 0U;
    w4 = (uint16_t)(width / 4U);
    h4 = (uint16_t)(height / 4U);

    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_DSP)) return 0U;
    if (!ov2640_write(0x5AU, (uint8_t)(w4 & 0xFFU))) return 0U;
    if (!ov2640_write(0x5BU, (uint8_t)(h4 & 0xFFU))) return 0U;
    if (!ov2640_write(0x5CU, (uint8_t)(((w4 >> 8U) & 0x03U) | ((h4 >> 6U) & 0x04U)))) return 0U;
    if (!ov2640_write(OV2640_DSP_RESET, 0x00U)) return 0U;
    return 1U;
}

/* DCMI RGB565 水平裁剪计数的是8位 PCLK字节。居中裁剪 N 个像素意味着起点偏移
 * ((传感器-宽度)/2)*2 = 传感器-宽度个 PCLK，因此 X0=像素差正好成立。 */
/**
 * @brief 配置 STM32 DCMI 硬件裁剪，使 320x240 RGB565 数据中心裁剪为应用层需要的视图。
 * @param view_width 最终采集宽度，必须不大于 sensor_width 且 4 像素对齐。
 * @param view_height 最终采集高度，必须不大于 sensor_height 且 4 像素对齐。
 * @param sensor_width OV2640 当前输出宽度，当前为 320。
 * @param sensor_height OV2640 当前输出高度，当前为 240。
 * @return 1=HAL 裁剪参数写入并成功使能；0=参数非法或 HAL 配置失败。
 * @details
 * DCMI 的水平计数针对 8位 PCLK 字节，因此 RGB565 每像素占两个 PCLK；`xsize` 使用“字节数-1”。
 * 垂直方向按行计数，`y0=(sensor_height-view_height)/2` 是零基坐标的精确中心，不应再减 1。
 */
static uint8_t ov2640_config_crop(uint16_t view_width, uint16_t view_height,
                                  uint16_t sensor_width, uint16_t sensor_height)
{
    /* 局部变量：`x0`：摄像头裁剪窗口起始 X 坐标，单位像素。 */
    uint32_t x0;
    /* 局部变量：`y0`：摄像头裁剪窗口起始 Y 坐标，单位像素。 */
    uint32_t y0;
    /* 局部变量：`xsize`：摄像头硬件裁剪窗口编码后的宽度字段。 */
    uint32_t xsize;
    /* 局部变量：`ysize`：摄像头硬件裁剪窗口编码后的高度字段。 */
    uint32_t ysize;

    if (view_width > sensor_width || view_height > sensor_height) return 0U;
    if ((view_width & 3U) != 0U || (view_height & 3U) != 0U) return 0U;

    x0 = (uint32_t)(sensor_width - view_width);
    /* DCMI 裁剪起点使用从 0 开始的坐标，垂直精确居中应直接取差值的一半 `diff/2`。
     * 这里不能再减 1；减 1 会把窗口向上平移，并在差值很小时产生无符号下溢。 */
    y0 = (uint32_t)(sensor_height - view_height) / 2U;
    xsize = (uint32_t)view_width * 2U - 1U;
    ysize = (uint32_t)view_height - 1U;

    if (HAL_DCMI_ConfigCrop(&hdcmi, x0, y0, xsize, ysize) != HAL_OK) return 0U;
    return (HAL_DCMI_EnableCrop(&hdcmi) == HAL_OK) ? 1U : 0U;
}

/**
 * @brief 清空双槽所有权、公开帧描述符和 ISR/重试运行时状态。
 * @details
 * 这是“软件状态回到未采集基线”的集中实现，不执行 HAL_DCMI_Stop，也不重置统计总计数。通常在
 * OV2640_Init() 早期使用；硬件收尾必须走 `ov2640_normalize_capture_hw()`，不能只清这些变量。
 */
static void ov2640_reset_runtime_state(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    for (i = 0U; i < OV2640_BUFFER_COUNT; ++i) {
        s_slot_state[i] = CAMERA_SLOT_FREE;
        s_slot_sequence[i] = 0U;
        s_acquire_dma_cursor[i] = 0U;
        s_acquire_cursor_valid[i] = 0U;
        s_public_frames[i].data = NULL;
        s_public_frames[i].bytes = 0U;
        s_public_frames[i].width = 0U;
        s_public_frames[i].height = 0U;
        s_public_frames[i].sequence = 0U;
        s_public_frames[i].slot = (uint8_t)i;
    }
    s_irq_events = 0U;
    s_irq_error = 0U;
    s_dma_running = 0U;
    s_dma_double_buffer = 0U;
    s_last_progress_ms = 0U;
    s_progress_valid = 0U;
    s_retry_not_before_ms = 0U;
}

/**
 * @brief 根据连续失败次数计算摄像头重启的指数退避时间。
 * @return 当前应等待的毫秒数，范围从 OV2640_RETRY_BASE_MS 到 OV2640_RETRY_MAX_MS。
 * @details 第一次失败用基线，随后按 2^n 增长并限制 shift/cap，避免持续故障时超级循环疯狂停止/开始 DCMI。
 */
static uint32_t ov2640_retry_delay_ms(void)
{
    /* 局部变量：`shift`：重试次数对应的指数退避移位量，已在使用前夹紧到安全上限。 */
    uint32_t shift;
    /* 局部变量：`delay`：当前错误恢复/重试使用的退避延时，单位毫秒；通常会按上限指数增加。 */
    uint32_t delay;
    if (s_consecutive_failures == 0U) shift = 0U;
    else shift = s_consecutive_failures - 1U;
    if (shift > 5U) shift = 5U;
    delay = OV2640_RETRY_BASE_MS << shift;
    return (delay > OV2640_RETRY_MAX_MS) ? OV2640_RETRY_MAX_MS : delay;
}

/**
 * @brief 把下一次允许启动 DCMI 的时间点设置为“当前 tick + 指数退避”。
 * @details 截止时刻使用 uint32_t tick 自然回卷语义；服务函数用无符号半空间比较判断到期，
 *          因而跨 0xFFFFFFFF -> 0 回绕也不会把短退避误判成超长等待。
 */
static void ov2640_schedule_retry(void)
{
    s_retry_not_before_ms = HAL_GetTick() + ov2640_retry_delay_ms();
}

/**
 * @brief 将 DCMI/DMA 从任意忙/错误/部分运行状态收敛到可安全重新启动的静止状态。
 * @details
 * **顺序是关键合同**：先清 `s_dma_running`/进展有效并 DMB，阻止已经待处理的 HT/帧回调
 * 在收尾窗口继续发布就绪；随后才调用 HAL_DCMI_Stop、关闭全部 DCMI IRQ 并清待处理标志。
 * 如果把 `s_dma_running=0` 移到 HAL_Stop 之后，停止过程中到达的回调可能重新暴露正在回收的槽位。
 * @note 本函数不改变上层 `s_streaming` 请求；错误恢复时可保持连续采集=1，让服务后续重启。
 */
static void ov2640_normalize_capture_hw(void)
{
    /* 停止硬件之前先让软件所有权进入静默状态。执行 `HAL_DCMI_Stop()` 回收流期间，已经挂起的
     * HT/帧回调仍可能进入，因此必须先关闭“允许发布帧”的软件门控，保证恢复过程中不会再有槽位
     * 被错误发布成就绪。 */
    s_dma_running = 0U;
    s_progress_valid = 0U;
    __DMB();

    (void)HAL_DCMI_Stop(&hdcmi);
    __HAL_DCMI_DISABLE_IT(&hdcmi, OV2640_CAPTURE_ALL_IT_MASK);
    __HAL_DCMI_CLEAR_FLAG(&hdcmi, DCMI_FLAG_FRAMERI | DCMI_FLAG_OVRRI | DCMI_FLAG_ERRRI |
                                  DCMI_FLAG_LINERI | DCMI_FLAG_VSYNCRI);
}

/* DMA 循环 2-帧环形缓冲的两个边界 IRQ 都是“完整一帧已落入 NC SDRAM”。
 * 回调只做几次32位计数/状态赋值，不调用 HAL、不打印、不启动下一次 DMA。 */
/**
 * @brief 在完整帧边界由 ISR 发布已完成槽位，并标记下一写入者槽位。
 * @param completed_slot 刚刚完整写完、可以成为就绪的槽号。
 * @param writing_slot DMA 已经切换并开始写入的槽号。
 * @details
 * 生产者先处理 writing_slot 的“追上消费者”情况，再给已完成槽位分配单调递增序号，DMB 后
 * 才暴露就绪。最后更新帧/进展，并把 consecutive_failures 清零——只有真实完整帧到达才证明
 * 采集路径已恢复，单纯 HAL_Start 返回 OK 不算健康证据。
 * @warning ISR 热路径必须保持短小：不能在这里打印、停止/开始 DCMI、做整帧复制或调用阻塞 HAL。
 */
static void ov2640_publish_dma_frame(uint8_t completed_slot, uint8_t writing_slot)
{
    /* 局部变量：`seq`：准备发布的新摄像头帧序号，用于最新帧选择。 */
    uint32_t seq;
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now = HAL_GetTick();

    if (!s_streaming || !s_dma_running) return;

    /* 如果下一轮已经追上一个仍被消费者持有/尚未消费的槽位，硬件实际上已经开始覆盖它。
     * 记录 consumer_late，并把所有权改成 CAPTURING；应用层的 FrameIsValid() 会让这次拷贝作废。 */
    if (s_slot_state[writing_slot] == CAMERA_SLOT_ACQUIRED || s_slot_state[writing_slot] == CAMERA_SLOT_READY) {
        ++s_consumer_late;
        if (s_slot_state[writing_slot] == CAMERA_SLOT_READY) ++s_dropped_ready;
    }
    /* 一旦硬件已经进入下一写槽，该槽此前任何 ACQUIRED 代次的游标快照都立即作废。
     * 这样状态机保持“CAPTURING 槽绝不携带有效消费者游标”的单向不变量。 */
    s_acquire_cursor_valid[writing_slot] = 0U;
    s_slot_state[writing_slot] = CAMERA_SLOT_CAPTURING;

    /* completed_slot 可能是生产者刚刚覆盖完的旧 ACQUIRED 槽；在发布新序号前先让旧获取游标失效。 */
    s_acquire_cursor_valid[completed_slot] = 0U;
    seq = ++s_sequence;
    /* 释放发布：序号/像素有效载荷必须先可见，再暴露就绪所有权。
     * NC SDRAM 的 DMA 写入已经完成到这个帧边界；这里的 DMB 主要约束 CPU 对序号/状态的
     * 发布顺序，禁止编译器/CPU 把就绪提前到有效载荷元数据之前。 */
    s_slot_sequence[completed_slot] = seq;
    __DMB();
    s_slot_state[completed_slot] = CAMERA_SLOT_READY;
    ++s_frames;
    s_last_progress_ms = now;
    __DMB();
    s_progress_valid = 1U;
    /* 只有真正收到完整帧，才说明采集路径已恢复健康；Start_DMA 返回 HAL_OK 还不够。 */
    s_consecutive_failures = 0U;
    __DMB();
}

/**
 * @brief 单路循环模式的 DMA Half-Complete 回调：发布环形缓冲前半帧槽0。
 * @param hdma 触发回调的 DMA 句柄；不是 hdcmi 所绑定的数据流时立即忽略。
 * @details 该回调只在两帧总长度不超过 65535 的路径安装；此时 NDTR 到一半恰好表示槽0 完整、槽1 开始写。
 */
static void ov2640_dma_half_complete(DMA_HandleTypeDef *hdma)
{
    if (hdma != hdcmi.DMA_Handle) return;
    /* NDTR 到一半：槽0 已完整，DMA 已开始写槽1。 */
    ov2640_publish_dma_frame(0U, 1U);
}

/**
 * @brief 初始化 OV2640 传感器、RGB565 配置档、DCMI 裁剪、两槽描述符与摄像头运行时状态。
 * @param width 应用层希望 DCMI 最终输出的宽度，1..320 且必须 4 像素对齐。
 * @param height 应用层希望 DCMI 最终输出的高度，1..240 且必须 4 像素对齐。
 * @return `OV2640_STATUS_OK`=初始化成功；`OV2640_STATUS_ERROR`=参数/内存/SCCB/HAL 任一步失败。
 * @pre CubeMX 已初始化 GPIO、DCMI、DMA 和 FMC；NC SDRAM 必须可访问，SCCB 引脚必须为开漏并有外部上拉。
 * @post 成功时只完成配置，**不会自动启动连续采集**；调用 OV2640_StartStreaming() 才启动 DMA。
 * @details 若入口时旧采集链仍处于活动/忙，会先安全停止 DCMI/DMA 再重建软件状态，避免重复初始化丢失硬件所有权。
 * 随后验证帧/环形缓冲字数是否满足 H7 DMA/HAL 分流合同，再复位并识别传感器，顺序写 SVGA + RGB565 表，
 * 让 DSP 输出 320x240，最后由 DCMI 中心裁剪。初始化结束时所有统计和重试状态归零，并建立两个只读
 * `OV2640_Frame` 描述符指向对应 NC SDRAM 槽位。
 */
int8_t OV2640_Init(uint16_t width, uint16_t height)
{
    /* 局部变量：`frame_bytes`：一帧 RGB565 图像的总字节数，即 `width * height * 2`；用于推导 DCMI/DMA 的 32 位传输字数。 */
    uint32_t frame_bytes;
    /* 局部变量：`ring_words`：摄像头双缓冲连续 DMA 环形缓冲的总 32 位字数量，提交 HAL DCMI DMA 时作为长度参数。 */
    uint32_t ring_words;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    s_initialized = 0U;
    s_streaming = 0U;

    /* OV2640_Init() 是公开 API，允许调用者在重新配置/恢复场景再次初始化。旧实现先把
     * s_dma_running 清零，再重置软件状态，却没有先停止可能仍在运行的 DCMI/DMA；这会丢失
     * 硬件所有权，使 DMA 在传感器 SCCB 重配置期间继续写 NC SDRAM。先把任何活动/忙
     * 采集链收敛到静止状态，再清软件槽位/运行时状态；首次上电初始化时 HAL 就绪路径无额外动作。 */
    if (s_dma_running != 0U ||
        HAL_DCMI_GetState(&hdcmi) != HAL_DCMI_STATE_READY ||
        (hdcmi.DMA_Handle != NULL && HAL_DMA_GetState(hdcmi.DMA_Handle) != HAL_DMA_STATE_READY)) {
        ov2640_normalize_capture_hw();
    }
    ov2640_reset_runtime_state();

    if (width == 0U || height == 0U || width > OV2640_SENSOR_WIDTH || height > OV2640_SENSOR_HEIGHT) return OV2640_STATUS_ERROR;
    if ((width & 3U) != 0U || (height & 3U) != 0U) return OV2640_STATUS_ERROR;

    frame_bytes = (uint32_t)width * (uint32_t)height * OV2640_BYTES_PER_PIXEL;
    if ((frame_bytes & 3U) != 0U) return OV2640_STATUS_ERROR;
    s_frame_words = frame_bytes / 4U;
    ring_words = s_frame_words * OV2640_BUFFER_COUNT;

    /* 单个 frame_words 必须能落进 DMA 数据流的16bit NDTR。两帧总长可以超过65535：
     * HAL_DCMI_Start_DMA() 会自动走官方多路缓冲区分支。当前最大320x240时
     * frame_words=38400、ring_words=76800，HAL 二分后 M0/M1 各一整帧。
     * 限制 ring_words<=2*65535，确保 HAL 只二分一次，内存目标边界永远等于帧边界。 */
    if (s_frame_words == 0U || s_frame_words > 0xFFFFUL ||
        ring_words == 0U || ring_words > (2UL * 0xFFFFUL)) return OV2640_STATUS_ERROR;
    s_dma_double_buffer = (uint8_t)((ring_words > 0xFFFFUL) ? 1U : 0U);
    if (!BSP_Memory_DMA12CanAccess(s_camera_ring, sizeof(s_camera_ring))) return OV2640_STATUS_ERROR;

    if (!ov2640_reset_sensor()) return OV2640_STATUS_ERROR;
    s_sensor_id = OV2640_ReadID();
    if (s_sensor_id != 0x2640U && s_sensor_id != 0x2642U) return OV2640_STATUS_ERROR;

    if (!ov2640_write_table(OV2640_SVGA_Config)) return OV2640_STATUS_ERROR;
    if (!ov2640_write_table(OV2640_RGB565_Config)) return OV2640_STATUS_ERROR;
    if (!ov2640_set_framesize(OV2640_SENSOR_WIDTH, OV2640_SENSOR_HEIGHT)) return OV2640_STATUS_ERROR;
    if (!ov2640_config_crop(width, height, OV2640_SENSOR_WIDTH, OV2640_SENSOR_HEIGHT)) return OV2640_STATUS_ERROR;

    __HAL_DCMI_DISABLE_IT(&hdcmi, OV2640_CAPTURE_ALL_IT_MASK);
    __HAL_DCMI_CLEAR_FLAG(&hdcmi, DCMI_FLAG_FRAMERI | DCMI_FLAG_OVRRI | DCMI_FLAG_ERRRI |
                                  DCMI_FLAG_LINERI | DCMI_FLAG_VSYNCRI);

    s_width = width;
    s_height = height;
    for (i = 0U; i < OV2640_BUFFER_COUNT; ++i) {
        s_public_frames[i].data = ov2640_slot_ptr((uint8_t)i);
        s_public_frames[i].bytes = frame_bytes;
        s_public_frames[i].width = width;
        s_public_frames[i].height = height;
        s_public_frames[i].slot = (uint8_t)i;
    }

    s_frames = 0U;
    s_errors = 0U;
    s_start_fail = 0U;
    s_restarts = 0U;
    s_dropped_ready = 0U;
    s_consumer_late = 0U;
    s_backpressure = 0U;
    s_last_error = 0U;
    s_sequence = 0U;
    s_fps_window_ms = HAL_GetTick();
    s_fps_window_frames_snapshot = 0U;
    s_fps_x10 = 0U;
    s_last_progress_ms = 0U;
    s_progress_valid = 0U;
    s_retry_not_before_ms = 0U;
    s_timeouts = 0U;
    s_consecutive_failures = 0U;
    s_initialized = 1U;
    return OV2640_STATUS_OK;
}

/**
 * @brief 按当前帧长度启动 DCMI 连续 + 两帧 DMA 环形缓冲，并安装正确的完成事件回调。
 * @return 1=HAL_DCMI_Start_DMA 成功且软件已进入运行中；0=配置非法、HAL 状态异常或启动失败。
 * @details
 * 若两帧总长度 <=65535，安装 XferHalfCpltCallback 发布槽0；若更大则让 HAL 自己进入 DBM，M0/M1
 * 每个目标各一帧，不安装 HT 回调。HAL 句柄不是就绪时先归一化，避免在残留忙/错误
 * 状态上叠加新开始。失败时会记录错误、递增 consecutive_failures、安排下一次退避重试。
 * @warning 不覆盖 HAL 私有 TC/M1TC 回调；它们负责把 DMA 完成事件转成 DCMI 帧事件。
 */
static uint8_t ov2640_start_continuous_ring(void)
{
    /* 局部变量：`st`：本次 HAL 调用返回状态；仅用于决定当前步骤成功、重试或错误恢复分支。 */
    HAL_StatusTypeDef st;
    /* 局部变量：`hdma`：DCMI 当前绑定的 DMA 句柄借用指针；用于读取 DMA 数据流、CT/NDTR 或启动/回调状态，不转移句柄所有权。 */
    DMA_HandleTypeDef *hdma = hdcmi.DMA_Handle;
    /* 局部变量：`ring_words`：摄像头双缓冲连续 DMA 环形缓冲的总 32 位字数量，提交 HAL DCMI DMA 时作为长度参数。 */
    uint32_t ring_words = s_frame_words * OV2640_BUFFER_COUNT;

    if (hdma == NULL || hdma->Init.Mode != DMA_CIRCULAR ||
        s_frame_words == 0U || s_frame_words > 0xFFFFUL ||
        ring_words > (2UL * 0xFFFFUL)) {
        /* 永久性配置错误或错误生成的工程配置同样必须限速；否则 `OV2640_Service()` 会在每一轮
         * 超级循环都重新尝试开始，形成持续的 HAL 中止/开始风暴并挤占其它实时服务。 */
        ++s_start_fail;
        ++s_consecutive_failures;
        s_last_error = 0x40000001UL;
        ov2640_schedule_retry();
        return 0U;
    }

    if (HAL_DCMI_GetState(&hdcmi) != HAL_DCMI_STATE_READY || HAL_DMA_GetState(hdma) != HAL_DMA_STATE_READY) {
        ov2640_normalize_capture_hw();
        ++s_restarts;
    }

    __HAL_DCMI_DISABLE_IT(&hdcmi, OV2640_CAPTURE_ALL_IT_MASK);
    __HAL_DCMI_CLEAR_FLAG(&hdcmi, DCMI_FLAG_FRAMERI | DCMI_FLAG_OVRRI | DCMI_FLAG_ERRRI |
                                  DCMI_FLAG_LINERI | DCMI_FLAG_VSYNCRI);
    __HAL_DCMI_ENABLE_IT(&hdcmi, OV2640_CAPTURE_ERROR_IT_MASK);

    /* 单路循环需要 HT 把第一半区(槽0)发布出来；HAL 多路缓冲区每个 M0/M1
     * 完成事件都会由 DCMI HAL 开启帧 IRQ，不需要 HT。TC/M1TC 回调始终归 HAL。 */
    hdma->XferHalfCpltCallback = s_dma_double_buffer ? NULL : ov2640_dma_half_complete;
    hdma->XferM1HalfCpltCallback = NULL;
    s_slot_state[0] = CAMERA_SLOT_CAPTURING;
    s_slot_state[1] = s_dma_double_buffer ? CAMERA_SLOT_CAPTURING : CAMERA_SLOT_FREE;

    st = HAL_DCMI_Start_DMA(&hdcmi, DCMI_MODE_CONTINUOUS,
                            (uint32_t)(uintptr_t)s_camera_ring, ring_words);
    if (st != HAL_OK) {
        /* DBM 开始失败时两个槽位都不能残留 CAPTURING，否则状态/后续所有权
         * 会显示“DMA未运行但有缓冲区正在采集”的假状态。 */
        s_slot_state[0] = CAMERA_SLOT_FREE;
        s_slot_state[1] = CAMERA_SLOT_FREE;
        s_acquire_cursor_valid[0] = 0U;
        s_acquire_cursor_valid[1] = 0U;
        ++s_start_fail;
        ++s_consecutive_failures;
        s_last_error = HAL_DCMI_GetError(&hdcmi);
        ov2640_normalize_capture_hw();
        ++s_restarts;
        ov2640_schedule_retry();
        return 0U;
    }

    /* <=65535：HT 发布槽0，HAL-TC→帧发布槽1。
     * >65535：HAL 自动开启 DBM，M0/M1 每完成一帧都会由 HAL-TC/M1TC→帧发布。 */
    s_dma_running = 1U;
    s_last_progress_ms = HAL_GetTick();
    __DMB();
    s_progress_valid = 1U;
    return 1U;
}

/**
 * @brief 请求并启动连续摄像头连续采集。
 * @return OK=硬件已经在运行或本次启动成功；错误=未初始化、启动失败，或仅保留采集请求但 DMA 尚未恢复。
 * @details
 * `s_streaming` 表示上层“希望持续采集”的请求，`s_dma_running` 表示硬件当前实际运行状态。首次开始
 * 失败时仍保留连续采集=1，OV2640_Service() 会按指数退避继续恢复，所以调用者不需要在主循环里暴力重试。
 */
int8_t OV2640_StartStreaming(void)
{
    if (!s_initialized) return OV2640_STATUS_ERROR;
    /* `s_streaming` 表示上层“希望持续采集”的目标状态，而 `s_dma_running` 才表示 DCMI/DMA 当前确实在工作。
     * 如果前一次启动失败，`OV2640_Service()` 可能仍在按退避策略重试；此时公开 API 不能仅凭连续采集=1 就误报启动成功。 */
    if (s_streaming) return s_dma_running ? OV2640_STATUS_OK : OV2640_STATUS_ERROR;
    s_streaming = 1U;
    s_retry_not_before_ms = 0U;
    s_fps_window_ms = HAL_GetTick();
    s_fps_window_frames_snapshot = s_frames;
    s_fps_x10 = 0U;
    if (!ov2640_start_continuous_ring()) {
        /* 启动失败时保留连续采集请求，服务函数会按退避策略继续恢复。 */
        return OV2640_STATUS_ERROR;
    }
    return OV2640_STATUS_OK;
}

/**
 * @brief 取消连续采集请求并把 DCMI/DMA、邮箱、重试和槽位所有权全部收敛到停止态。
 * @details
 * 先清 `s_streaming` 阻止后续自动重启；若 HAL/DMA 仍忙则走归一化。随后在短 PRIMASK 临界区清
 * 错误邮箱，最后把两个槽位标为 `CAMERA_SLOT_FREE`（空闲）。停止后旧的 `OV2640_Frame*` 不再具有有效所有权，应用层不应继续使用。
 */
void OV2640_StopStreaming(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;

    s_streaming = 0U;
    if (s_dma_running || HAL_DCMI_GetState(&hdcmi) != HAL_DCMI_STATE_READY ||
        (hdcmi.DMA_Handle != NULL && HAL_DMA_GetState(hdcmi.DMA_Handle) != HAL_DMA_STATE_READY)) {
        ov2640_normalize_capture_hw();
    }

    __HAL_DCMI_DISABLE_IT(&hdcmi, OV2640_CAPTURE_ALL_IT_MASK);
    __HAL_DCMI_CLEAR_FLAG(&hdcmi, DCMI_FLAG_FRAMERI | DCMI_FLAG_OVRRI | DCMI_FLAG_ERRRI |
                                  DCMI_FLAG_LINERI | DCMI_FLAG_VSYNCRI);
    primask = __get_PRIMASK();
    __disable_irq();
    s_irq_events = 0U;
    s_irq_error = 0U;
    if (primask == 0U) __enable_irq();

    s_last_progress_ms = 0U;
    s_progress_valid = 0U;
    s_retry_not_before_ms = 0U;
    s_consecutive_failures = 0U;
    s_fps_x10 = 0U;
    for (i = 0U; i < OV2640_BUFFER_COUNT; ++i) {
        s_slot_state[i] = CAMERA_SLOT_FREE;
        s_acquire_cursor_valid[i] = 0U;
    }
}

/**
 * @brief 摄像头协作式服务函数：消费 ISR 错误邮箱、执行看门狗、计算 FPS 并按退避恢复 DMA。
 * @details
 * 必须在应用层超级循环中高频调用。ISR 只发布错误码/事件，本函数在主循环上下文执行 HAL_DCMI_Stop/启动，
 * 避免中断里重入复杂 HAL 状态机。健康判断使用“最近完整帧进度”而不是 HAL 忙状态，因为连续模式下
 * DCMI/DMA 长期忙本来就是正常。超过 1 秒没有 HT/帧才视为超时。
 * @note 正常帧不需要每帧停止/开始；如果未来修改成单帧快照模式，应重新设计看门狗和所有权。
 */
void OV2640_Service(void)
{
    /* 局部变量：`events`：主循环一次性取出的摄像头 ISR 事件位集合；消费后按位处理帧/错误。 */
    uint32_t events;
    /* 局部变量：`error`：当前错误码/错误状态临时值，用于本轮判定或记账。 */
    uint32_t error;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now = HAL_GetTick();

    primask = __get_PRIMASK();
    __disable_irq();
    events = s_irq_events;
    /* 获取邮箱：只有看到事件后才读取对应有效载荷，和错误回调的发布 DMB 配对。 */
    __DMB();
    error = s_irq_error;
    s_irq_events = 0U;
    s_irq_error = 0U;
    if (primask == 0U) __enable_irq();

    if ((events & CAMERA_IRQ_ERROR) != 0U) {
        ++s_errors;
        ++s_consecutive_failures;
        s_last_error = error;
        ov2640_normalize_capture_hw();
        ++s_restarts;
        s_slot_state[0] = CAMERA_SLOT_FREE;
        s_slot_state[1] = CAMERA_SLOT_FREE;
        s_acquire_cursor_valid[0] = 0U;
        s_acquire_cursor_valid[1] = 0U;
        ov2640_schedule_retry();
    }

    /* 连续模式正常运行时 HAL 状态/DMA 状态都长期保持忙，这不是故障。
     * 看门狗只看“最后一次完整帧(HT/帧)进度”；如果超过1秒没有任何完整帧，才执行停止并重启。 */
    if (s_streaming && s_dma_running && s_progress_valid &&
        (uint32_t)(now - s_last_progress_ms) > OV2640_CAPTURE_TIMEOUT_MS) {
        ++s_timeouts;
        ++s_errors;
        ++s_consecutive_failures;
        s_last_error = 0x80000000UL | (HAL_DCMI_GetError(&hdcmi) & 0x7FFFFFFFUL);
        ov2640_normalize_capture_hw();
        ++s_restarts;
        s_slot_state[0] = CAMERA_SLOT_FREE;
        s_slot_state[1] = CAMERA_SLOT_FREE;
        s_acquire_cursor_valid[0] = 0U;
        s_acquire_cursor_valid[1] = 0U;
        ov2640_schedule_retry();
    }

    if ((uint32_t)(now - s_fps_window_ms) >= 1000U) {
        /* 局部变量：`elapsed`：摄像头 FPS 统计窗口实际持续时间，单位毫秒；采用无符号差值允许 HAL Tick 自然回卷。 */
        uint32_t elapsed = now - s_fps_window_ms;
        /* 局部变量：`frames_now`：当前累计完成采集的帧数快照；与上一个 1 秒窗口基线相减计算摄像头 FPS。 */
        uint32_t frames_now = s_frames;
        /* 局部变量：`delta`：当前 FPS 统计窗口内新增的完整帧数量，用于与窗口毫秒数换算 `fps_x10`。 */
        uint32_t delta = frames_now - s_fps_window_frames_snapshot;
        s_fps_x10 = (uint32_t)(((uint64_t)delta * 10000ULL + elapsed / 2U) / elapsed);
        s_fps_window_ms = now;
        s_fps_window_frames_snapshot = frames_now;
    }

    if (!s_streaming || s_dma_running) return;
    if ((uint32_t)(now - s_retry_not_before_ms) >= 0x80000000UL) return;
    (void)ov2640_start_continuous_ring();
}

/**
 * @brief 在 32 位序号自然回卷条件下判断 a 是否比 b 更新。
 * @param a 候选序号。
 * @param b 参考序号。
 * @return 1=a 在模 2^32 序列空间中更新；0=不是。
 * @details 只要任意两次待比较帧之间不可能相隔 2^31 帧，就可以把 `(a-b)` 落在
 *          `(0, 2^31)` 定义为“a 更新”。这里用纯无符号运算，避免实现定义的整数转换。
 */
static uint8_t ov2640_sequence_is_newer(uint32_t a, uint32_t b)
{
    /* 局部变量：`delta`：模 2^32 序列空间中的无符号差 `a-b`；落在 `(0,2^31)` 即表示 a 比 b 更新。 */
    uint32_t delta = (uint32_t)(a - b);
    return (delta != 0U && delta < 0x80000000UL) ? 1U : 0U;
}

/**
 * @brief 非阻塞取得“当前最新且尚未被 DMA 追上”的完整摄像头帧。
 * @return 指向驱动内部只读帧描述符；没有安全就绪帧时返回 NULL。
 * @details
 * 在短 PRIMASK 临界区中先用 CT/NDTR 修正真实写入者，再从就绪槽选择序号更新的一帧；如果两帧都就绪，
 * 主动丢弃较旧帧以降低实时预览延迟。标 ACQUIRED 前后各再次检查硬件写入者，因为 CPU 关中断期间 DMA 仍可切槽。
 * 返回后应用层应尽快复制/处理，然后调用 OV2640_FrameIsValid() 二次验证并最终 OV2640_ReleaseFrame()。
 * @warning 返回指针不是永久缓冲区所有权；生产者永远不会因消费者慢而停住，超时后 DMA 可以覆盖该槽位。
 */
const OV2640_Frame *OV2640_TryAcquireFrame(void)
{
    /* 局部变量：`newest`：当前扫描到的最新可发布摄像头帧槽位下标；-1 表示尚未找到。 */
    int8_t newest = -1;
    /* 局部变量：`older`：与 newest 比较时暂存的次新帧槽位下标；用于正确丢弃过期帧。 */
    int8_t older = -1;
    /* 局部变量：`hw_writer`：根据 DCMI DMA CT/NDTR 推断的硬件正在写入的帧槽位；该槽绝不能发布给 CPU。 */
    int8_t hw_writer;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`acquire_cursor`：把帧交给应用层前记录的 DMA 双帧环硬件游标，供复制完成后二次验证。 */
    uint32_t acquire_cursor;
    /* 局部变量：`cursor_writer`：与 acquire_cursor 同一次硬件快照对应的实际写槽。 */
    int8_t cursor_writer;

    primask = __get_PRIMASK();
    __disable_irq();

    /* DMA 目标会早于 HT/帧 IRQ 的软件发布状态切换。先把硬件当前写入者
     * 反映到所有权，消除“IRQ 延迟期间就绪/ACQUIRED 其实已在被覆盖”的窗口。 */
    hw_writer = ov2640_hw_writing_slot();
    if (hw_writer >= 0) ov2640_reconcile_hw_writer((uint8_t)hw_writer);

    for (i = 0U; i < OV2640_BUFFER_COUNT; ++i) {
        if (s_slot_state[i] != CAMERA_SLOT_READY) continue;
        /* 与生产者的就绪发布 DMB 配对：看到就绪后再读取序号/随后像素。 */
        __DMB();
        if (newest < 0 || ov2640_sequence_is_newer(s_slot_sequence[i], s_slot_sequence[(uint8_t)newest])) {
            older = newest;
            newest = (int8_t)i;
        } else {
            older = (int8_t)i;
        }
    }
    if (newest < 0) {
        if (primask == 0U) __enable_irq();
        return NULL;
    }

    /* 在真正交所有权前再读一次硬件目标。若恰好跨过帧边界，放弃这一轮，
     * 绝不把已经开始被 DMA 改写的帧交给应用层。 */
    hw_writer = ov2640_hw_writing_slot();
    if (hw_writer == newest) {
        ov2640_reconcile_hw_writer((uint8_t)newest);
        if (primask == 0U) __enable_irq();
        return NULL;
    }

    if (older >= 0 && older != newest && s_slot_state[(uint8_t)older] == CAMERA_SLOT_READY) {
        s_slot_state[(uint8_t)older] = CAMERA_SLOT_FREE;
        ++s_dropped_ready;
    }

    s_slot_state[(uint8_t)newest] = CAMERA_SLOT_ACQUIRED;
    s_public_frames[(uint8_t)newest].sequence = s_slot_sequence[(uint8_t)newest];
    __DMB();

    /* 关中断并不能暂停 DMA；在发布后仍需最后确认目标没有切到本槽位。随后记录统一硬件写游标，
     * 让 FrameIsValid() 不只知道“现在写谁”，还知道 DMA 自获取后是否曾经跨入过该槽。 */
    hw_writer = ov2640_hw_writing_slot();
    if (hw_writer == newest) {
        ov2640_reconcile_hw_writer((uint8_t)newest);
        if (primask == 0U) __enable_irq();
        return NULL;
    }
    if (!ov2640_hw_ring_cursor(&acquire_cursor, &cursor_writer) || cursor_writer == newest) {
        /* 无法得到自洽硬件快照时不把不确定所有权交给应用层。恢复为就绪后，下一次获取会先
         * 再读一次硬件写槽并按需要纠正成 CAPTURING，因此不会把正在写的槽直接交出去。 */
        s_slot_state[(uint8_t)newest] = CAMERA_SLOT_READY;
        s_acquire_cursor_valid[(uint8_t)newest] = 0U;
        if (primask == 0U) __enable_irq();
        return NULL;
    }
    s_acquire_dma_cursor[(uint8_t)newest] = acquire_cursor;
    __DMB();
    s_acquire_cursor_valid[(uint8_t)newest] = 1U;

    /* 获取屏障：所有权与硬件游标快照已在临界区内锁定，再读取 DMA 写入的帧数据。 */
    __DMB();
    if (primask == 0U) __enable_irq();
    return &s_public_frames[(uint8_t)newest];
}

/**
 * @brief 在应用层完成整帧复制后复核获取的摄像头帧是否仍保持同一序号且尚未被 DMA 覆盖。
 * @param frame 必须是 OV2640_TryAcquireFrame() 返回的当前内部描述符，不能伪造或复制后改槽位。
 * @return 1=仍可安全提交刚复制出的 LCD 帧缓冲；0=DMA 已追上/序号改变/参数非法，应丢弃本次结果。
 * @details 这是解决“CPU 复制速度偶尔低于摄像头生产者”时撕裂/混帧的最后防线。除了状态/序号和当前写槽，
 * 还比较获取前后 DMA 硬件写游标，覆盖“DMA 已把借用槽写完并离开、但 DCMI 帧 IRQ 尚未发布新序号”的边界，
 * 因此不能因为已有 ACQUIRED 状态就省略。
 */
uint8_t OV2640_FrameIsValid(const OV2640_Frame *frame)
{
    /* 局部变量：`valid`：当前摄像头帧句柄是否仍满足代次/槽位/硬件写入者合同的布尔结果。 */
    uint8_t valid = 0U;
    /* 局部变量：`hw_writer`：根据 DCMI DMA CT/NDTR 推断的硬件正在写入的帧槽位；该槽绝不能发布给 CPU。 */
    int8_t hw_writer;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`slot`：当前缓存/双缓冲/队列槽位下标；有效范围由对应固定容量限定。 */
    uint8_t slot;
    /* 局部变量：`current_cursor`：复制完成时重新采样的 DMA 双帧环硬件游标。 */
    uint32_t current_cursor;
    /* 局部变量：`cursor_writer`：与 current_cursor 同一次硬件快照对应的实际写槽。 */
    int8_t cursor_writer;
    if (frame == NULL) return 0U;
    slot = frame->slot;
    if (slot >= OV2640_BUFFER_COUNT || frame != &s_public_frames[slot]) return 0U;
    primask = __get_PRIMASK();
    __disable_irq();
    if (s_slot_state[slot] == CAMERA_SLOT_ACQUIRED && s_slot_sequence[slot] == frame->sequence &&
        s_acquire_cursor_valid[slot] != 0U) {
        /* 第一层仍保留“此刻正在写谁”的直接判断，用最短路径识别 DMA 已经追上借用槽。 */
        hw_writer = ov2640_hw_writing_slot();
        if (hw_writer == (int8_t)slot) {
            ov2640_reconcile_hw_writer(slot);
        } else if (!ov2640_hw_ring_cursor(&current_cursor, &cursor_writer)) {
            /* 硬件正处于无法取得自洽快照的极短边界时，正确性优先：本帧保守作废。 */
            s_acquire_cursor_valid[slot] = 0U;
        } else if (cursor_writer == (int8_t)slot) {
            ov2640_reconcile_hw_writer(slot);
        } else if (ov2640_dma_cursor_reached_slot(s_acquire_dma_cursor[slot], current_cursor, slot)) {
            /* 关键补丁：即使 DMA 已覆盖完整个借用槽并再次切到另一槽，而 DCMI 帧 IRQ 还没有来得及
             * 更新序号/状态，硬件游标的前向路径仍能证明旧帧已经失效。 */
            ++s_consumer_late;
            s_acquire_cursor_valid[slot] = 0U;
        } else {
            valid = 1U;
        }
    }
    if (primask == 0U) __enable_irq();
    return valid;
}

/**
 * @brief 归还通过 TryAcquire 获得的摄像头槽位。
 * @param frame 当前内部描述符；NULL、越界或非本模块描述符都会安全忽略。
 * @details 只有状态仍为 `CAMERA_SLOT_ACQUIRED` 且序号与获取时一致才改为空闲；若生产者回调已经把状态改为
 * `CAMERA_SLOT_CAPTURING`，本函数不会倒退所有权。必须注意：PRIMASK 只屏蔽 CPU 中断，不能暂停 DMA；
 * 若硬件恰好在“最后一次有效性检查 -> Release”之间切槽，软件可能短暂显示为空闲。这个瞬态不能被当作可消费证据，
 * 下一次 `OV2640_TryAcquireFrame()` 会在扫描就绪帧前重新读取 CT/NDTR，并把真实硬件写槽重新校正为采集中。
 */
void OV2640_ReleaseFrame(const OV2640_Frame *frame)
{
    /* 局部变量：`slot`：当前缓存/双缓冲/队列槽位下标；有效范围由对应固定容量限定。 */
    uint8_t slot;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    if (frame == NULL) return;
    slot = frame->slot;
    if (slot >= OV2640_BUFFER_COUNT || frame != &s_public_frames[slot]) return;
    primask = __get_PRIMASK();
    __disable_irq();
    s_acquire_cursor_valid[slot] = 0U;
    if (s_slot_state[slot] == CAMERA_SLOT_ACQUIRED && s_slot_sequence[slot] == frame->sequence) {
        s_slot_state[slot] = CAMERA_SLOT_FREE;
    }
    if (primask == 0U) __enable_irq();
}

/**
 * @brief 获取摄像头运行统计和当前 HAL/DCMI/DMA 状态快照。
 * @param stats 调用者提供的输出结构；NULL 时直接返回。
 * @details 统计用于 UART/状态与现场诊断，不是同步原语。多数计数由 ISR 与主循环共同更新，因此字段之间不承诺严格同一时刻原子快照。
 * `capture_age_ms` 在 DMA 活动时用于进展看门狗：首帧之前从 DMA 启动时刻计，收到完整帧后从最近帧边界计。
 */
void OV2640_GetStats(OV2640_Stats *stats)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`ready`：当前摄像头是否至少有一帧可安全获取的布尔结果。 */
    uint8_t ready = 0U;
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now;
    if (stats == NULL) return;
    for (i = 0U; i < OV2640_BUFFER_COUNT; ++i) if (s_slot_state[i] == CAMERA_SLOT_READY) ++ready;
    now = HAL_GetTick();
    stats->frames = s_frames;
    stats->fps_x10 = s_fps_x10;
    stats->errors = s_errors;
    stats->start_fail = s_start_fail;
    stats->restarts = s_restarts;
    stats->dropped_ready = s_dropped_ready;
    stats->consumer_late = s_consumer_late;
    stats->backpressure = s_backpressure;
    stats->timeouts = s_timeouts;
    stats->last_error = s_last_error;
    stats->capture_age_ms = (s_dma_running && s_progress_valid) ? (now - s_last_progress_ms) : 0U;
    stats->dcmi_state = (uint8_t)HAL_DCMI_GetState(&hdcmi);
    stats->dma_state = (uint8_t)((hdcmi.DMA_Handle != NULL) ? HAL_DMA_GetState(hdcmi.DMA_Handle) : 0xFFU);
    stats->sensor_id = s_sensor_id;
    stats->width = s_width;
    stats->height = s_height;
    stats->initialized = s_initialized;
    stats->streaming = s_streaming;
    stats->capture_active = s_dma_running;
    stats->ready_count = ready;
    stats->dma_strategy = s_dma_double_buffer;
}

/**
 * @brief 查询传感器/DCMI 裁剪软件初始化是否成功完成。
 * @return 1=OV2640_Init() 成功；0=尚未初始化或上次初始化失败。
 * @note 该标志不代表 DMA 正在采集，运行状态请看 OV2640_IsStreaming()/Stats.capture_active。
 */
uint8_t OV2640_IsInitialized(void) { return s_initialized; }
/**
 * @brief 查询上层是否保持“持续采集”请求。
 * @return 1=连续采集请求有效；0=已停止。
 * @note 连续采集=1 时硬件也可能暂时因错误退避而 `capture_active=0`，服务会继续尝试恢复。
 */
uint8_t OV2640_IsStreaming(void) { return s_streaming; }

/**
 * @brief 对传感器 REG04 做读-改-写，用于镜像/翻转而不破坏其它位。
 * @param set_mask 需要置 1 的位。
 * @param clear_mask 需要清 0 的位；与 set_mask 重叠时最终 clear 生效。
 * @return 摄像头状态码。
 * @details 先切传感器寄存器组再读取旧值，避免用常量整字节覆盖 REG04 中其它已验证配置。
 */
static int8_t ov2640_update_reg04(uint8_t set_mask, uint8_t clear_mask)
{
    /* 局部变量：`reg`：当前准备读改写的 OV2640 寄存器值；先保留无关位再修改目标位。 */
    uint8_t reg = 0U;
    if (!s_initialized) return OV2640_STATUS_ERROR;
    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_SENSOR)) return OV2640_STATUS_ERROR;
    if (!ov2640_read(OV2640_SENSOR_REG04, &reg)) return OV2640_STATUS_ERROR;
    reg = (uint8_t)((reg | set_mask) & (uint8_t)~clear_mask);
    return ov2640_write(OV2640_SENSOR_REG04, reg) ? OV2640_STATUS_OK : OV2640_STATUS_ERROR;
}

/**
 * @brief 开关 OV2640 水平镜像。
 * @param enable 非零=开启，0=关闭。
 * @return 摄像头状态码。
 * @note 只修改 REG04 的水平镜像相关位；应用层层当前会在必要时先 StopStreaming 再调参，以避免中途改变帧几何语义。
 */
int8_t OV2640_SetHorizontalMirror(uint8_t enable)
{
    return enable ? ov2640_update_reg04(0x80U, 0U) : ov2640_update_reg04(0U, 0x80U);
}

/**
 * @brief 开关 OV2640 垂直翻转。
 * @param enable 非零=开启，0=关闭。
 * @return 摄像头状态码。
 * @details 使用 REG04 已验证的组合位掩码，并通过读-改-写保留其它扫描配置。
 */
int8_t OV2640_SetVerticalFlip(uint8_t enable)
{
    return enable ? ov2640_update_reg04(0x50U, 0U) : ov2640_update_reg04(0U, 0x50U);
}

/**
 * @brief 设置 OV2640 DSP 饱和度等级。
 * @param level 离散等级 -2..+2，0 为中性基线。
 * @return OK=参数合法且全部间接 DSP 寄存器写成功；错误=未初始化、越界或 SCCB 失败。
 * @details 0x7C/0x7D 是 DSP 参数选择/数据通道，写入顺序具有语义，不应拆散或重排。
 */
int8_t OV2640_SetSaturation(int8_t level)
{
    /* 局部变量：`value`：把用户饱和度等级 -2..+2 映射为 OV2640 DSP 间接参数编码的只读查找表。 */
    static const uint8_t value[5] = {0x28U, 0x38U, 0x48U, 0x58U, 0x68U};
    /* 局部变量：`v`：用户饱和度档位转换后的 OV2640 DSP 寄存器编码值。 */
    uint8_t v;
    if (level < -2 || level > 2 || !s_initialized) return OV2640_STATUS_ERROR;
    v = value[(uint8_t)(level + 2)];
    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_DSP)) return OV2640_STATUS_ERROR;
    if (!ov2640_write(0x7CU, 0x00U) || !ov2640_write(0x7DU, 0x02U) ||
        !ov2640_write(0x7CU, 0x03U) || !ov2640_write(0x7DU, v) || !ov2640_write(0x7DU, v)) return OV2640_STATUS_ERROR;
    return OV2640_STATUS_OK;
}

/**
 * @brief 设置 OV2640 DSP 亮度等级。
 * @param level 亮度离散等级，合法范围为 -2..+2，0 表示中性基线。
 * @return 摄像头状态码。
 * @details 通过 DSP 间接寄存器序列选择 brightness 参数并写离散值；不是 MCU 侧对 RGB565 做后处理。
 */
int8_t OV2640_SetBrightness(int8_t level)
{
    /* 局部变量：`value`：把用户亮度等级 -2..+2 映射为 OV2640 DSP 间接参数编码的只读查找表。 */
    static const uint8_t value[5] = {0x00U, 0x10U, 0x20U, 0x30U, 0x40U};
    /* 局部变量：`v`：用户亮度档位转换后的 OV2640 DSP 寄存器编码值。 */
    uint8_t v;
    if (level < -2 || level > 2 || !s_initialized) return OV2640_STATUS_ERROR;
    v = value[(uint8_t)(level + 2)];
    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_DSP)) return OV2640_STATUS_ERROR;
    if (!ov2640_write(0x7CU, 0x00U) || !ov2640_write(0x7DU, 0x04U) ||
        !ov2640_write(0x7CU, 0x09U) || !ov2640_write(0x7DU, v) || !ov2640_write(0x7DU, 0x00U)) return OV2640_STATUS_ERROR;
    return OV2640_STATUS_OK;
}

/**
 * @brief 设置 OV2640 DSP 对比度等级。
 * @param level 对比度离散等级，合法范围为 -2..+2，0 表示中性基线。
 * @return 摄像头状态码。
 * @details 每个等级对应一对参数 a/b，完整序列必须全部 ACK 才报告成功。
 */
int8_t OV2640_SetContrast(int8_t level)
{
    /* 局部变量：`a`：对比度 5 档对应的第一组 OV2640 寄存器查表值。 */
    static const uint8_t a[5] = {0x18U, 0x1CU, 0x20U, 0x24U, 0x28U};
    /* 局部变量：`b`：对比度 5 档对应的第二组 OV2640 寄存器查表值；与 `a` 同下标成对写入。 */
    static const uint8_t b[5] = {0x34U, 0x2AU, 0x20U, 0x16U, 0x0CU};
    /* 局部变量：`idx`：把用户档位映射到查表数组的安全下标。 */
    uint8_t idx;
    if (level < -2 || level > 2 || !s_initialized) return OV2640_STATUS_ERROR;
    idx = (uint8_t)(level + 2);
    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_DSP)) return OV2640_STATUS_ERROR;
    if (!ov2640_write(0x7CU, 0x00U) || !ov2640_write(0x7DU, 0x04U) ||
        !ov2640_write(0x7CU, 0x07U) || !ov2640_write(0x7DU, 0x20U) ||
        !ov2640_write(0x7CU, a[idx]) || !ov2640_write(0x7DU, b[idx]) || !ov2640_write(0x7DU, 0x06U)) return OV2640_STATUS_ERROR;
    return OV2640_STATUS_OK;
}

/**
 * @brief 设置 OV2640 DSP 颜色特效（正常/负片/黑白/黑白负片）。
 * @param effect `OV2640_Effect` 枚举值。
 * @return 摄像头状态码；未知枚举值直接返回错误。
 * @details 特效在传感器DSP 内完成，摄像头输出仍保持 RGB565 帧大小与 DMA 布局不变。
 */
int8_t OV2640_SetEffect(OV2640_Effect effect)
{
    /* 局部变量：`mode`：根据公开 `OV2640_Effect` 映射出的传感器 DSP 特效寄存器值；只有枚举合法后才会写入 SCCB。 */
    uint8_t mode;
    if (!s_initialized) return OV2640_STATUS_ERROR;
    switch (effect) {
        case OV2640_EFFECT_NORMAL:      mode = 0x00U; break;
        case OV2640_EFFECT_NEGATIVE:    mode = 0x40U; break;
        case OV2640_EFFECT_BW:          mode = 0x18U; break;
        case OV2640_EFFECT_BW_NEGATIVE: mode = 0x58U; break;
        default: return OV2640_STATUS_ERROR;
    }
    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_DSP)) return OV2640_STATUS_ERROR;
    if (!ov2640_write(0x7CU, 0x00U) || !ov2640_write(0x7DU, mode) ||
        !ov2640_write(0x7CU, 0x05U) || !ov2640_write(0x7DU, 0x80U) ||
        !ov2640_write(0x7DU, 0x80U)) return OV2640_STATUS_ERROR;
    return OV2640_STATUS_OK;
}

/**
 * @brief 开关 OV2640 内建颜色-bar 测试图，用于排查传感器/DCMI/LCD 数据链。
 * @param enable 非零=打开测试条，0=恢复真实成像。
 * @return 摄像头状态码。
 * @details 对传感器 COM7 bit1 做读-改-写；若彩条稳定而真实图像异常，可优先检查曝光/镜头/传感器配置而非 DMA。
 */
int8_t OV2640_SetColorBar(uint8_t enable)
{
    /* 局部变量：`reg`：当前准备读改写的 OV2640 寄存器值；先保留无关位再修改目标位。 */
    uint8_t reg = 0U;
    if (!s_initialized) return OV2640_STATUS_ERROR;
    if (!ov2640_write(OV2640_SEL_REG, OV2640_SEL_SENSOR)) return OV2640_STATUS_ERROR;
    if (!ov2640_read(OV2640_SENSOR_COM7, &reg)) return OV2640_STATUS_ERROR;
    reg = (uint8_t)(reg & (uint8_t)~0x02U);
    if (enable) reg = (uint8_t)(reg | 0x02U);
    return ov2640_write(OV2640_SENSOR_COM7, reg) ? OV2640_STATUS_OK : OV2640_STATUS_ERROR;
}

/**
 * @brief HAL DCMI 帧 IRQ 回调：把刚完成的物理目标映射成逻辑槽位并发布。
 * @param handle 触发事件的 DCMI 句柄；只有全局 hdcmi 被处理。
 * @details
 * DBM 下 CT 表示“当前正在写”的目标，所以完成槽是 CT^1；单路循环下帧只在整个两帧环形缓冲 TC 后出现，
 * 固定表示槽1 完成、槽0 已开始写。回调只调用轻量发布，不在 IRQ 中做 HAL 停止/开始。
 */
void HAL_DCMI_FrameEventCallback(DCMI_HandleTypeDef *handle)
{
    /* 局部变量：`hdma`：DCMI 当前绑定的 DMA 句柄借用指针；用于读取 DMA 数据流、CT/NDTR 或启动/回调状态，不转移句柄所有权。 */
    DMA_HandleTypeDef *hdma;
    if (handle != &hdcmi) return;
    hdma = handle->DMA_Handle;

    if (s_dma_double_buffer && hdma != NULL) {
        /* DMA DBM 的 CT 位表示“当前正在写哪个内存目标”。因此：
         * CT=1 => M1正在写，刚完成的是M0(槽0)；CT=0 => 刚完成M1(槽1)。 */
        /* 局部变量：`writing_slot`：当前缓存/双缓冲/队列槽位下标；有效范围由对应固定容量限定。 */
        uint8_t writing_slot = ((((DMA_Stream_TypeDef *)hdma->Instance)->CR & DMA_SxCR_CT) != 0U) ? 1U : 0U;
        /* 局部变量：`completed_slot`：当前缓存/双缓冲/队列槽位下标；有效范围由对应固定容量限定。 */
        uint8_t completed_slot = (uint8_t)(writing_slot ^ 1U);
        ov2640_publish_dma_frame(completed_slot, writing_slot);
    } else {
        /* 单路循环的帧只会在整个2-帧环形缓冲 TC之后出现：槽1刚完成、槽0开始写。 */
        ov2640_publish_dma_frame(1U, 0U);
    }
}

/**
 * @brief HAL DCMI 错误回调：仅把 ErrorCode 发布到 ISR->main 邮箱。
 * @param handle 触发错误的 DCMI 句柄；非 hdcmi 事件忽略。
 * @details 先写有效载荷 `s_irq_error`，DMB 后再置 CAMERA_IRQ_ERROR；OV2640_Service() 读取事件后配对获取 DMB，
 * 再在主循环中执行收尾/重启。这样可避免在 IRQ 上下文重入 HAL 状态机。
 */
void HAL_DCMI_ErrorCallback(DCMI_HandleTypeDef *handle)
{
    if (handle != &hdcmi) return;
    s_irq_error = handle->ErrorCode;
    /* 释放发布错误有效载荷，再置事件位；服务取走邮箱后才做 HAL 停止/恢复。 */
    __DMB();
    s_irq_events |= CAMERA_IRQ_ERROR;
    __DMB();
}
