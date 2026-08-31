#ifndef LVGL_PORT_H
#define LVGL_PORT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 已真机验证的生产环境刷新节拍。15 ms 能在不改变 LVGL 动画“按时间推进”语义的前提下，
 * 充分吃满 240x320 RGB565 / SPI5 80 Mbit/s 显示链路。 */
#define LVGL_PORT_PRODUCTION_TIMER_PERIOD_MS 15U
/** 仅为历史基准测试/源码兼容保留；新产品代码统一使用 `LVGL_PORT_PRODUCTION_TIMER_PERIOD_MS`。 */
#define LVGL_PORT_RELEASE_TIMER_PERIOD_MS LVGL_PORT_PRODUCTION_TIMER_PERIOD_MS

/**
 * @def LVGL_PORT_INTERNAL_DIAGNOSTICS
 * @brief 仅供 `lvgl_port.c` / 演示 / 基准测试 / 应用层状态诊断实现使用。
 *
 * 普通业务页面不要定义此宏。未定义时，本头文件只暴露稳定的生产环境 API；
 * 阶段-5~18 的实验设置接口、性能分析器、直接合成器内部结构不会出现在业务代码的可见 API 中。
 */

/**
 * @file lvgl_port.h
 * @brief LVGL 9.5 与本项目 ST7789/SPI5 DMA 显示链之间的最小应用层移植接口。
 *
 * @details
 * 本模块刻意只保留 LVGL 运行时/tick、LVGL 内存分配器扩展、两块整屏绘制缓冲，
 * LVGL 9.5 原生 DMA2D 绘制单元的安全内存合同，以及
 * `LVGL -> DMA2D full-frame wire bridge -> LCD BSP -> SPI5 DMA` 的刷新提交所有权桥接。
 *
 * **禁止在本文件/模块继续加入具体演示页面、压力测试场景、业务控件或基准测试状态机。**
 * 这些内容分别属于 `lvgl_demo.*` 与 `lvgl_benchmark.*`。这样以后替换界面/测试负载时，
 * 不需要改动已经稳定的显示链移植层。
 *
 * 显示数据路径：
 * `LVGL SW + native DMA2D render (standard RGB565) -> 2x WT-SDRAM full draw buffers ->
 *  DMA2D M2M_PFC + output byte-swap -> LCD WB-Cached-SDRAM wire framebuffer ->
 *  SPI5 DMA @ 80 Mbit/s -> ST7789`。
 *
 * @par 所有权规则
 * - LVGL 正在渲染的绘制缓冲只能由 LVGL 写；
 * - 刷新提交回调把标准 RGB565 绘制缓冲交给 LCD BSP；DMA2D 完整复制成功且 SPI 事务接受后，
 *   `lv_display_flush_ready()` 可立即释放**源绘制缓冲**，无需等 80 Mbit/s SPI 把整帧发完；
 * - SPI5 DMA 永远只由 LCD BSP 持有；
 * - DMA2D 是“显示链分时共享外设”：LVGL 原生绘制单元只在渲染阶段同步使用，LCD BSP 只在
 *   刷新提交阶段做整帧线序 conversion；裸机单线程 + LVGL 刷新提交前等待绘制任务完成保证两阶段不重叠；
 * - 本移植层不配置/启动原生 DMA2D 绘制传输；只在 `lv_timer_handler()` 前清旧状态，并在
 *   **刷新提交回调进入、LCD 整帧桥接启动之前**截取/清除粘滞标志。这样原生绘制
 *   的 TC/错误证据不会被随后同一外设上的桥接清旗标覆盖；无刷新提交的处理函数在返回时补采一次；
 * - 所有公开接口仅由裸机协作式超级循环调用，不从 ISR 调用。
 *
 * @par 内存规则
 * 两块整屏绘制缓冲、4 MiB 扩展堆以及 LVGL 内建 `work_mem_int` 全部位于
 * 低 8 MiB **写直达 SDRAM**；这是为了让 CPU 软件绘制与 DMA2D 局部绘制安全共享缓存行。
 * `lv_global`、显示/定时器/内存分配器控制状态
 * 继续留片内 SRAM。SDRAM execution 区域为 UNINIT，因此必须在 FMC 初始化后调用初始化。
 *
 * @par 后续业务界面的最短路径
 * 完整工程中继续使用 `App_Init()` + `App_Run()` 即可；`LVGL_Port_Init()` 已自动应用通用
 * 生产环境优化。普通业务页面通常只 `#include "lvgl.h"` 并使用标准 LVGL 9.5 API，
 * 不需要 include 本头文件，更不能调用任何 `StageXX`/基准测试 tuning API。
 * 如果只抽取 LCD+LVGL 子系统，初始化顺序保持 `LCD_Init() -> LVGL_Port_Init()`，主循环只需持续
 * `LVGL_Port_Service()`；该公开服务会先推进 LCD async 状态机，再推进 LVGL 定时器/刷新提交。不要再额外
 * 调 `LCD_Service()`、不要直接调 `lv_timer_handler()`，也不要自己重写刷新提交回调或第二套 SPI 所有者。
 * 可用 `LVGL_Port_IsProductionReady()` / `LVGL_Port_GetProductionStatus()` 做统一健康检查。
 */

typedef enum {
    LVGL_PORT_INIT_NOT_RUN = 0U,
    LVGL_PORT_INIT_OK = 1U,
    LVGL_PORT_INIT_CORE_HEAP_INVALID = 2U,
    LVGL_PORT_INIT_CORE_ALLOC_FAILED = 3U,
    LVGL_PORT_INIT_CORE_HEAP_TOO_SMALL = 4U,
    LVGL_PORT_INIT_DISPLAY_CREATE_FAILED = 5U,
    /** 历史版本阶段=6 曾表示 demo 界面创建失败；演示已移出移植层，保留数值避免诊断编号漂移。 */
    LVGL_PORT_INIT_RESERVED_6 = 6U,
    LVGL_PORT_INIT_LCD_NOT_READY = 7U,
    /** 4 MiB 扩展堆未能按当前 TLSF 池上限完整注册。 */
    LVGL_PORT_INIT_EXTRA_POOL_INCOMPLETE = 8U,
    /** 阶段-2 WT SDRAM 链接器/MPU 合同不成立，禁止启动原生 DMA2D 绘制。 */
    LVGL_PORT_INIT_MEMORY_POLICY_INVALID = 9U,
    /** 阶段-5B DMA2D 绘制单元回调钩子未找到预期 DMA2D->SW 链，禁止继续基准测试。 */
    LVGL_PORT_INIT_DMA2D_OPT_HOOK_FAILED = 10U,
    /** 阶段-7 未找到 LVGL 动画/显示刷新定时器，无法建立可靠残余开销定时器拆分。 */
    LVGL_PORT_INIT_TIMER_PROFILE_HOOK_FAILED = 11U,
    /** Core/显示已建立，但通用生产环境默认策略/回读健康状态未能闭环；不得启动业务界面。 */
    LVGL_PORT_INIT_PRODUCTION_DEFAULTS_FAILED = 12U,
    /** DWT 周期计数器不可用；移植层的 DMA2D 超时/性能统计不能安全工作。 */
    LVGL_PORT_INIT_DWT_UNAVAILABLE = 13U
} LVGL_PortInitStatus;

/**
 * @brief 通用 LVGL 生产环境基础设施健康位。
 * @details 这些位只描述所有普通 LVGL 页面都应共享的移植层/LCD 优化链，不包含演示场景 8
 *          的 128-精灵图直接/363-动画 Ultra 专项策略。硬件参数仍由 `.ioc` 唯一维护；
 *          这里仅做运行时回读验证。
 */
enum {
    LVGL_PORT_PROD_FAIL_NOT_CONFIGURED  = (1UL << 0),
    LVGL_PORT_PROD_FAIL_NOT_INITIALIZED = (1UL << 1),
    LVGL_PORT_PROD_FAIL_DMA2D_POLICY    = (1UL << 2),
    LVGL_PORT_PROD_FAIL_INV_BATCH       = (1UL << 3),
    LVGL_PORT_PROD_FAIL_TIMER_GATE      = (1UL << 4),
    LVGL_PORT_PROD_FAIL_TIMER_RATE      = (1UL << 5),
    LVGL_PORT_PROD_FAIL_WIRE_PIPE       = (1UL << 6),
    LVGL_PORT_PROD_FAIL_SPI_FAST        = (1UL << 7),
    LVGL_PORT_PROD_FAIL_SPI_FEED        = (1UL << 8),
    LVGL_PORT_PROD_FAIL_IO_ERROR        = (1UL << 9),
    LVGL_PORT_PROD_FAIL_RENDER_ERROR    = (1UL << 10),
    LVGL_PORT_PROD_FAIL_DWT_CYCCNT      = (1UL << 11)
};

typedef struct {
    uint8_t configured;             /**< `LVGL_Port_Init()` 已成功应用通用生产环境默认策略。 */
    uint8_t initialized;            /**< 内部 LVGL 核心/显示对象图已建立；诊断字段，不等同于公开 `LVGL_Port_IsInitialized()` 的完整生产环境成功语义。 */
    uint8_t dma2d_stock;            /**< 1=LVGL 9.5 原生 DMA2D 策略；历史缓存/阈值实验未常驻。 */
    uint8_t invalidation_batching;  /**< FULL 渲染模式下对动画引起的无效区域更新进行批处理，减少逐对象脏区记账。 */
    uint8_t timer_deadline_gating;  /**< 使用 `lv_timer_handler()` 返回截止时刻跳过空轮询。 */
    uint8_t high_rate_timers;       /**< 动画/显示刷新使用生产环境高频节拍。 */
    uint8_t wire_pipeline;          /**< LCD 双线序帧缓冲单深度生产者/消费者流水线。 */
    uint8_t spi_fast_chain;         /**< SPI EOT 回调中的有界 IRQ 阶段链式衔接，用于消除短命令阶段之间的主循环空洞。 */
    uint8_t spi_feed_valid;         /**< 运行时读回 160/80 MHz + FTH4 + 4x 打包 DMA 供数合同成立。 */
    uint8_t dwt_cycle_counter;      /**< DWT CYCCNT 已由移植层建立，超时/statistics 不依赖外部模块副作用。 */
    uint8_t reserved[2]; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
    uint32_t timer_period_ms; /**< 生产环境动画/显示定时器的目标周期，单位毫秒；正常为 15。 */
    uint32_t health_mask;           /**< `LVGL_PORT_PROD_FAIL_*`；0=通用生产环境链健康。 */
    uint32_t apply_failures;        /**< 启动时应用生产环境默认策略失败次数；正常应为 0。 */
} LVGL_PortProductionStatus;


#if defined(LVGL_PORT_INTERNAL_DIAGNOSTICS)
/** 阶段-5B DMA2D 优化策略位；可组合使用。 */
enum {
    LVGL_PORT_DMA2D_OPT_CACHE_AWARE = 1U << 0,
    LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD = 1U << 1
};

#define LVGL_PORT_DMA2D_DEFAULT_FILL_MIN_PIXELS   256U
#define LVGL_PORT_DMA2D_DEFAULT_IMAGE_MIN_PIXELS  256U

typedef struct {
    const void *src; /**< ARGB8888 精灵图源像素首地址；调用期间必须保持有效且 DMA2D 可访问。 */
    uint32_t src_stride_bytes; /**< 源图像相邻两行起始地址之间的字节跨度。 */
    int16_t dst_x; /**< 精灵图左上角在目标帧缓冲中的 X 坐标，单位像素。 */
    int16_t dst_y; /**< 精灵图左上角在目标帧缓冲中的 Y 坐标，单位像素。 */
    uint16_t width; /**< 精灵图/区域宽度，单位像素。 */
    uint16_t height; /**< 精灵图/区域高度，单位像素。 */
    uint8_t opa; /**< 整体不透明度，0=完全透明，255=完全不透明。 */
    uint8_t reserved[3]; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
} LVGL_PortArgb8888Sprite;

typedef void (*LVGL_PortAnimationPostCallback)(void);

typedef struct {
    uint8_t flags; /**< DMA2D 优化策略位图，按 `LVGL_PORT_DMA2D_OPT_*` 组合。 */
    /** 1=已找到 LVGL 9.5 DMA2D 绘制单元、保存原始评估器/分派，并确认 DMA2D->SW 链。 */
    uint8_t hook_ready; /**< 1=已找到并验证 LVGL DMA2D 绘制单元评估器/分派钩子。 */
    uint8_t immutable_range_count; /**< 当前登记为只读且无需 CPU 预清理的 DMA2D 源地址区间数量。 */
    uint8_t reserved; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
    /** 小于该面积的 DMA2D-eligible 填充改由 SW 渲染器执行；0 表示不设面积下限。 */
    uint32_t fill_min_pixels; /**< DMA2D 填充任务最小面积阈值，单位像素；0=不启用阈值。 */
    /** 小于该面积的 DMA2D-eligible 图像改由 SW 渲染器执行；0 表示不设面积下限。 */
    uint32_t image_min_pixels; /**< DMA2D 图像任务最小面积阈值，单位像素；0=不启用阈值。 */
} LVGL_PortDma2dOptimization;

#endif /* LVGL_PORT_INTERNAL_DIAGNOSTICS：移植层内部诊断接口结束。 */

typedef struct {
    uint32_t total_size; /**< LVGL 内存分配器可管理的总容量快照，单位字节。 */
    uint32_t free_size; /**< LVGL 内存分配器当前总空闲容量，单位字节。 */
    uint32_t free_biggest_size; /**< LVGL 内存分配器当前最大连续空闲块，单位字节。 */
    uint32_t probe_address; /**< 用于验证 LVGL 主堆所在区域的探针地址。 */
    uint32_t extra_pool_address; /**< 第一个成功注册的额外 LVGL 堆池首地址；未注册时为 0。 */
    uint8_t extra_pool_count; /**< 当前已经成功加入 LVGL 内存分配器的额外池数量。 */
    uint8_t extra_pool_target_count; /**< 按配置期望加入 LVGL 内存分配器的额外池数量。 */
    uint8_t init_status; /**< 最近一次移植层初始化状态码，取值为 `LVGL_PortInitStatus`。 */
    /** 1=运行时读取 MPU Region3，确认低 8 MiB WT 覆盖属性已经真正生效。 */
    uint8_t wt_mpu_ready; /**< 1=运行时 MPU 回读确认 LVGL 低 8 MiB SDRAM 为写直达。 */
    uint16_t pool_guard_count; /**< 额外 TLSF pool 周围已建立的 32B red-zone 数；完整初始化应为 pool 数 + 1。 */
    uint8_t pool_guard_last_bad; /**< 最近一次损坏的 red-zone 编号；0xFF=当前/历史未发现损坏。 */
    uint8_t pool_guard_reserved; /**< 结构体对齐保留，当前无业务语义。 */
    uint32_t pool_guard_failures; /**< 固定地址 red-zone 检查累计失败次数；任何非零值都表示发生过 pool 边界越界写。 */
    uint32_t tlsf_pool_limit; /**< 当前 LVGL/TLSF 单个池可接受的容量上限，单位字节。 */
    uint32_t extra_pool_chunk_size; /**< 每个额外 LVGL 堆池的固定分块容量，单位字节。 */
} LVGL_PortMemoryInfo;

#if defined(LVGL_PORT_INTERNAL_DIAGNOSTICS)
/**
 * @brief 显示桥接统计；只描述移植层自己的定时器/刷新提交行为，不包含演示/基准测试业务统计。
 */
typedef struct {
    uint32_t timer_handler_calls; /**< 字段 `timer_handler_calls` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    /** 最近一次 `lv_timer_handler()` 的 DWT 周期，用于外部基准测试采样。 */
    uint32_t timer_handler_cycles_last; /**< 字段 `timer_handler_cycles_last` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    /** 启动后观察到的 `lv_timer_handler()` 最大 DWT 周期。 */
    uint32_t timer_handler_cycles_max; /**< 字段 `timer_handler_cycles_max` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    /** 启动后所有 `lv_timer_handler()` 调用的精确累计 DWT 周期；只在主循环读写。 */
    uint64_t timer_handler_cycles_total; /**< 字段 `timer_handler_cycles_total` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    /** 至少一次原生 LVGL DMA2D 传输在该处理函数窗口内完成的处理函数次数。 */
    uint32_t native_dma2d_handler_hits; /**< LVGL 原生 DMA2D 绘制路径：其中 `handler` 对应的命中次数。 */
    /** 原生 LVGL DMA2D 处理函数窗口观察到 CE/CAE/TE 硬件错误的次数。 */
    uint32_t native_dma2d_error_hits; /**< LVGL 原生 DMA2D 绘制路径：其中 `error` 对应的命中次数。 */
    /** 渲染窗口开始/结束时 DMA2D 仍忙，表示分时共享合同被破坏。 */
    uint32_t native_dma2d_busy_conflicts; /**< LVGL 原生 DMA2D 绘制路径：进入/离开原生渲染窗口时 DMA2D 仍忙的冲突次数。 */
    /** 阈值/组合模式中，包装器确认“原生 DMA2D 本来会接管”的任务数量。 */
    uint32_t native_dma2d_tasks_eligible; /**< LVGL 原生 DMA2D 绘制路径：与 `tasks_eligible` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    /** 面积阈值把 DMA2D-eligible 填充/图像退回 SW 的数量。 */
    uint32_t native_dma2d_threshold_reject_fill; /**< LVGL 原生 DMA2D 绘制路径：与 `threshold_reject_fill` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_threshold_reject_image; /**< LVGL 原生 DMA2D 绘制路径：与 `threshold_reject_image` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_threshold_reject_pixels; /**< LVGL 原生 DMA2D 绘制路径：其中 `threshold_reject` 对应的像素数量。 */
    /** 阈值/缓存/组合诊断分派观察到的原生 DMA2D 填充/图像任务；一任务对应一传输。 */
    uint32_t native_dma2d_transfers; /**< LVGL 原生 DMA2D 绘制路径：硬件传输次数。 */
    uint32_t native_dma2d_transfer_pixels; /**< LVGL 原生 DMA2D 绘制路径：其中 `transfer` 对应的像素数量。 */
    uint32_t native_dma2d_transfer_r2m; /**< LVGL 原生 DMA2D 绘制路径：与 `transfer_r2m` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_transfer_pfc; /**< LVGL 原生 DMA2D 绘制路径：与 `transfer_pfc` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_transfer_blend; /**< LVGL 原生 DMA2D 绘制路径：与 `transfer_blend` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    /** 阶段-5B 直接快速路径省掉的 LVGL 原生预清理位置与原生等价扫描字节。
     *  `clean_calls` 不是 SCB 函数实际调用次数，而是“若走原生辅助函数本应发生的清理位置”数量。 */
    uint32_t native_dma2d_clean_calls; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean` 对应的调用次数。 */
    uint32_t native_dma2d_clean_scan_bytes; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean_scan` 对应的字节数量。 */
    uint32_t native_dma2d_clean_skipped_wt; /**< LVGL 原生 DMA2D 绘制路径：因源位于 WT SDRAM 而跳过预清理的位置数量。 */
    uint32_t native_dma2d_clean_skipped_immutable; /**< LVGL 原生 DMA2D 绘制路径：因源已登记不可变而跳过预清理的位置数量。 */
    uint32_t native_dma2d_clean_skipped_bytes; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean_skipped` 对应的字节数量。 */
    /** 保留字段：非快速-路径原生回退的未来诊断；阶段-5B 压力基准测试通常为 0。 */
    uint32_t native_dma2d_clean_forwarded; /**< LVGL 原生 DMA2D 绘制路径：仍转发到原生缓存清理辅助函数的位置数量。 */
    uint64_t native_dma2d_clean_forwarded_cycles; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean_forwarded` 对应的累计 DWT 周期数。 */

    /** 阶段-6 残余开销性能分析器：仅在显式基准测试模式下包装 SW + DMA2D 分派。 */
    uint32_t sw_profile_dispatch_calls; /**< 软件绘制单元性能分析器：其中 `dispatch` 对应的调用次数。 */
    /** 原始 SW 分派的全部 CPU 周期（包含空闲/无任务调用）；用于处理函数加法分解。 */
    uint64_t sw_profile_dispatch_cycles; /**< 软件绘制单元性能分析器：其中 `dispatch` 对应的累计 DWT 周期数。 */
    uint32_t sw_profile_tasks; /**< 软件绘制单元性能分析器：任务数量。 */
    uint32_t sw_profile_fill_round_tasks; /**< 软件绘制单元性能分析器：其中 `fill_round` 对应的任务数量。 */
    uint32_t sw_profile_fill_other_tasks; /**< 软件绘制单元性能分析器：其中 `fill_other` 对应的任务数量。 */
    uint32_t sw_profile_border_tasks; /**< 软件绘制单元性能分析器：其中 `border` 对应的任务数量。 */
    uint32_t sw_profile_shadow_tasks; /**< 软件绘制单元性能分析器：其中 `shadow` 对应的任务数量。 */
    uint32_t sw_profile_text_tasks; /**< 软件绘制单元性能分析器：其中 `text` 对应的任务数量。 */
    uint32_t sw_profile_image_tasks; /**< 软件绘制单元性能分析器：其中 `image` 对应的任务数量。 */
    uint32_t sw_profile_layer_tasks; /**< 软件绘制单元性能分析器：其中 `layer` 对应的任务数量。 */
    uint32_t sw_profile_other_tasks; /**< 软件绘制单元性能分析器：其中 `other` 对应的任务数量。 */
    uint64_t sw_profile_cycles_total; /**< 软件绘制单元性能分析器：累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    /** 性能分析器为识别任务额外执行一次 lv_draw_get_available_task() 的诊断开销。 */
    uint64_t sw_profile_peek_cycles; /**< 软件绘制单元性能分析器：其中 `peek` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_fill_round_cycles; /**< 软件绘制单元性能分析器：其中 `fill_round` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_fill_other_cycles; /**< 软件绘制单元性能分析器：其中 `fill_other` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_border_cycles; /**< 软件绘制单元性能分析器：其中 `border` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_shadow_cycles; /**< 软件绘制单元性能分析器：其中 `shadow` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_text_cycles; /**< 软件绘制单元性能分析器：其中 `text` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_image_cycles; /**< 软件绘制单元性能分析器：其中 `image` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_layer_cycles; /**< 软件绘制单元性能分析器：其中 `layer` 对应的累计 DWT 周期数。 */
    uint64_t sw_profile_other_cycles; /**< 软件绘制单元性能分析器：其中 `other` 对应的累计 DWT 周期数。 */

    /** 阶段-6 原生 DMA2D 原生等价分派性能分析器。分派 cycles 是可相加 CPU 时间；
     *  active_span 是启动后到调度器观察到完成的墙钟跨度，可能与 SW 渲染器并行，禁止与 CPU 项直接相加。 */
    uint32_t dma2d_profile_completed; /**< DMA2D 绘制单元性能分析器：完成次数。 */
    uint32_t dma2d_profile_busy_polls; /**< DMA2D 绘制单元性能分析器：其中 `busy` 对应的轮询次数。 */
    uint64_t dma2d_profile_dispatch_cycles; /**< DMA2D 绘制单元性能分析器：其中 `dispatch` 对应的累计 DWT 周期数。 */
    uint64_t dma2d_profile_setup_cycles; /**< DMA2D 绘制单元性能分析器：其中 `setup` 对应的累计 DWT 周期数。 */
    uint64_t dma2d_profile_fill_setup_cycles; /**< DMA2D 绘制单元性能分析器：其中 `fill_setup` 对应的累计 DWT 周期数。 */
    uint64_t dma2d_profile_image_setup_cycles; /**< DMA2D 绘制单元性能分析器：其中 `image_setup` 对应的累计 DWT 周期数。 */
    uint64_t dma2d_profile_invalidate_cycles; /**< DMA2D 绘制单元性能分析器：其中 `invalidate` 对应的累计 DWT 周期数。 */
    uint64_t dma2d_profile_active_span_cycles; /**< DMA2D 绘制单元性能分析器：其中 `active_span` 对应的累计 DWT 周期数。 */
    uint32_t dma2d_profile_setup_cycles_max; /**< DMA2D 绘制单元性能分析器：其中 `setup` 对应的观测到的最大单次 DWT 周期数。 */
    uint32_t dma2d_profile_invalidate_cycles_max; /**< DMA2D 绘制单元性能分析器：其中 `invalidate` 对应的观测到的最大单次 DWT 周期数。 */
    uint32_t dma2d_profile_active_span_cycles_max; /**< DMA2D 绘制单元性能分析器：其中 `active_span` 对应的观测到的最大单次 DWT 周期数。 */

    /** 阶段-7/8：动画/显示刷新定时器包装回调的 CPU 周期。二者在 `lv_timer_handler()` 中顺序执行、互为同级子项，
     * 因此可从处理函数总周期中直接扣除，得到其它顶层开销。 */
    uint32_t anim_timer_profile_calls; /**< LVGL 动画定时器：其中 `profile` 对应的调用次数。 */
    uint64_t anim_timer_profile_cycles; /**< LVGL 动画定时器：其中 `profile` 对应的累计 DWT 周期数。 */
    uint32_t anim_timer_profile_cycles_max; /**< LVGL 动画定时器：其中 `profile` 对应的观测到的最大单次 DWT 周期数。 */
    uint32_t refr_timer_profile_calls; /**< LVGL 显示刷新定时器：其中 `profile` 对应的调用次数。 */
    uint64_t refr_timer_profile_cycles; /**< LVGL 显示刷新定时器：其中 `profile` 对应的累计 DWT 周期数。 */
    uint32_t refr_timer_profile_cycles_max; /**< LVGL 显示刷新定时器：其中 `profile` 对应的观测到的最大单次 DWT 周期数。 */

    /** 阶段-9 FULL-渲染优化：动画回调更新控件状态期间暂时抑制逐动画的无效-area 记账，
     * 动画通过结束后只对当前活动屏幕做一次整屏无效区域更新。 */
    uint32_t anim_invalidation_batch_calls; /**< 动画失效区域批处理：调用次数。 */
    uint32_t anim_invalidation_batch_full_invalidates; /**< 动画失效区域批处理：批处理结束后执行整屏无效区域更新的次数。 */
    uint32_t anim_invalidation_batch_fallbacks; /**< 动画失效区域批处理：安全回退次数。 */

    /** 阶段-11 仅基准测试使用的 ARGB8888 批处理合成器。它在刷新之前、动画定时器内同步占用 DMA2D，
     * 把 128 个图块图像任务合并成一个 LVGL 图像任务。 */
    uint32_t batch_compose_calls; /**< ARGB8888 批量合成器：调用次数。 */
    uint32_t batch_compose_clear_transfers; /**< ARGB8888 批量合成器：其中 `clear` 对应的硬件传输次数。 */
    uint32_t batch_compose_blend_transfers; /**< ARGB8888 批量合成器：其中 `blend` 对应的硬件传输次数。 */
    uint32_t batch_compose_pixels; /**< ARGB8888 批量合成器：像素数量。 */
    uint32_t batch_compose_errors; /**< ARGB8888 批量合成器：错误次数。 */
    uint64_t batch_compose_cycles_total; /**< ARGB8888 批量合成器：累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    uint64_t batch_compose_wait_cycles_total; /**< ARGB8888 批量合成器：其中 `wait` 对应的累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    uint32_t batch_compose_cycles_max; /**< ARGB8888 批量合成器：观测到的最大单次 DWT 周期数。 */

    /** 阶段-12 直接-to-RGB565 合成器：把一个合成 LVGL 图像任务展开为 128 次精灵图混合，
     * 直接写入当前 RGB565 绘制缓冲，从数据路径中彻底移除整屏 ARGB8888 中间图层。 */
    uint32_t direct_rgb565_marker_tasks; /**< 直接-RGB565 合成器：其中 `marker` 对应的任务数量。 */
    uint32_t direct_rgb565_blend_transfers; /**< 直接-RGB565 合成器：其中 `blend` 对应的硬件传输次数。 */
    uint32_t direct_rgb565_pixels; /**< 直接-RGB565 合成器：像素数量。 */
    uint32_t direct_rgb565_errors; /**< 直接-RGB565 合成器：错误次数。 */
    uint32_t direct_rgb565_target_rejects; /**< 目标虽像整屏 layer 但并非固定 A/B FULL render buffer，因 ownership 不可证明而拒绝 DMA2D 直写的次数。 */
    uint32_t direct_rgb565_safe_disables; /**< Direct draw-dispatch 失败后，在 `lv_timer_handler()` 退出安全点自动撤销专用路径的次数。 */
    uint32_t direct_rgb565_failure_invalidates; /**< Direct 已启动 DMA2D 后失败时，abort 后额外执行目标整帧 cache invalidate 的次数。 */
    uint64_t direct_rgb565_cycles_total; /**< 直接-RGB565 合成器：累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    uint64_t direct_rgb565_wait_cycles_total; /**< 直接-RGB565 合成器：其中 `wait` 对应的累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    uint64_t direct_rgb565_invalidate_cycles_total; /**< 直接-RGB565 合成器：其中 `invalidate` 对应的累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    uint32_t direct_rgb565_cycles_max; /**< 直接-RGB565 合成器：观测到的最大单次 DWT 周期数。 */

    /** 阶段-12 最大：动画重启时跳过冗余列表扫描的诊断统计。 */
    uint32_t anim_fast_restart_passes; /**< 动画快速重启专项路径：与 `passes` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_fast_restart_armed; /**< 动画快速重启专项路径：与 `armed` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_fast_restart_fallbacks; /**< 动画快速重启专项路径：安全回退次数。 */
    uint32_t anim_fast_restart_seen; /**< 动画快速重启专项路径：观察到有效目标的次数。 */

    /** 阶段-13 Ultra 专用动画 engine 诊断。只有完整验证 363-动画压力合同后才允许启用；
     * 所有真实 `lv_anim_t`、路径回调、执行回调、持续时间、延迟与反向时序都保持原对象/原语义。 */
    uint32_t anim_ultra_ticks; /**< Ultra 动画引擎：与 `ticks` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_ultra_revalidations; /**< Ultra 动画引擎：与 `revalidations` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_ultra_fallbacks; /**< Ultra 动画引擎：安全回退次数。 */
    uint32_t anim_ultra_runtime_aborts; /**< Ultra 已开始推进当前 tick 后检测到动画列表/计数漂移，因而停用专用工作器并从下一 tick 恢复 stock 的次数。 */
    uint32_t anim_ultra_seen; /**< Ultra 动画引擎：观察到有效目标的次数。 */

    /** 阶段-12 最大：外层服务根据下一个定时器截止时刻进行门控的诊断统计。 */
    uint32_t timer_gate_skips; /**< 定时器截止时刻门控：跳过次数。 */
    uint32_t timer_gate_runs; /**< 定时器截止时刻门控：实际运行次数。 */
    uint32_t timer_gate_last_wait_ms; /**< 定时器截止时刻门控：最近一次截止时刻计算得到的等待时间，单位毫秒。 */

    uint32_t flush_requests; /**< LVGL 刷新提交提交链：与 `requests` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t flush_deferred; /**< LVGL 刷新提交提交链：与 `deferred` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t flush_submitted; /**< LVGL 刷新提交提交链：与 `submitted` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    /** DMA2D 已复制到 LCD 内部帧缓冲且 LCD 已接受；表示 LVGL 源绘制缓冲已释放。 */
    uint32_t flush_completed; /**< LVGL 刷新提交提交链：完成次数。 */
    uint32_t flush_errors; /**< LVGL 刷新提交提交链：错误次数。 */
    /** 调用 DMA2D 整帧桥接的次数；用于基准测试证明硬件桥确实被执行。 */
    uint32_t dma2d_bridge_calls; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：调用次数。 */
    /** 最近一次桥接调用（含缓存交接 + DMA2D 复制 + SPI 首阶段提交）的 DWT 周期。 */
    uint32_t dma2d_bridge_cycles_last; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：最近一次调用/事务的 DWT 周期数。 */
    uint32_t dma2d_bridge_cycles_max; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：观测到的最大单次 DWT 周期数。 */
    uint64_t dma2d_bridge_cycles_total; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：累计 DWT 周期数；使用 64 位避免长时间运行溢出。 */
    /** 阶段-6：桥接可能在刷新提交回调（处理函数内）或下一次服务的待处理提交（处理函数外）执行。 */
    uint64_t dma2d_bridge_cycles_in_handler_total; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：与 `cycles_in_handler_total` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint64_t dma2d_bridge_cycles_outside_handler_total; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：与 `cycles_outside_handler_total` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */

    /** 阶段-14 线序流水线：SPI 正在发送一块线序帧缓冲时，桥接可并行填充另一块空闲帧缓冲。 */
    uint32_t wire_pipeline_accept_busy; /**< 线序帧缓冲单深度流水线：SPI 正忙时仍成功把新帧桥接到另一块空闲线序帧缓冲的次数。 */
    uint32_t wire_pipeline_accept_idle; /**< 线序帧缓冲单深度流水线：SPI 空闲时立即接受并启动新帧的次数。 */
    uint32_t wire_pipeline_deferred; /**< 线序帧缓冲单深度流水线：与 `deferred` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t wire_pipeline_queued_starts; /**< 线序帧缓冲单深度流水线：从单深度已排队帧缓冲成功接力启动 SPI 的次数。 */
    uint32_t wire_pipeline_queue_full; /**< 线序帧缓冲单深度流水线：生产者发现单深度队列已满的次数。 */
    uint32_t wire_pipeline_drops; /**< 线序帧缓冲单深度流水线：与 `drops` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
} LVGL_PortStats;
#endif /* LVGL_PORT_INTERNAL_DIAGNOSTICS：移植层内部诊断接口结束。 */

/**
 * @brief 初始化 LVGL 核心/内存分配器/显示/绘制缓冲区，并自动应用已验证的通用生产环境优化。
 * @details 成功后普通页面无需再打开任何阶段标志，即默认获得原生 DMA2D、FULL 动画
 *          无效区域更新批处理、15 ms 定时器、截止时刻门、线序流水线、SPI EOT 链式衔接与 FTH4 打包
 *          供数。演示/业务页面只需继续使用标准 LVGL API；场景 8 专项直接/Ultra 由演示自己管理。
 *          成功后移植层默认进入活动，单独抽取 LCD+LVGL 子系统时只需持续调用 `LVGL_Port_Service()`；
 *          该公开服务已包含 `LCD_Service()`。只有与其它帧缓冲渲染器共用同一面板时，
 *          内部调度层才需要显式切换所有者。
 * @return 1=核心/显示/生产环境默认策略/运行时健康状态全部成立；0=初始化尚未完成或生产环境健康状态非零。
 * @note 已成功初始化后重复调用会直接返回当前生产环境就绪状态，不会重复 `lv_init()`。
 */
uint8_t LVGL_Port_Init(void);

/**
 * @brief 读取通用生产环境优化链的统一状态；不会修改 RCC/MPU/DMA/SPI 配置。
 * @param out_status 输出生产环境状态结构；为 NULL 时安全返回。
 */
void LVGL_Port_GetProductionStatus(LVGL_PortProductionStatus *out_status);

/** @return 1=`LVGL_Port_Init()` 已应用默认策略且当前通用生产环境健康状态为 0。 */
uint8_t LVGL_Port_IsProductionReady(void);

/**
 * @brief 独立使用/普通集成唯一需要高频调用的显示运行时入口。
 * @details 函数内部固定先调用 `LCD_Service()`，再推进待处理刷新提交、截止时刻门与 `lv_timer_handler()`。
 *          因此 `LCD_Init() + LVGL_Port_Init()` 成功后，普通 LVGL 集成不要再单独调用 `LCD_Service()`，
 *          也不要直接调用 `lv_timer_handler()`；否则会绕开本移植层的调度/诊断合同。若 `lv_init()` 后的
 *          Production defaults/健康门禁失败形成不可重试的 sticky half-init，本入口仍可被主循环调用但会保持 LVGL runtime 惰性，
 *          不推进 timer/flush；失败原因通过 `LVGL_Port_GetInitStatus()` 保留。
 */
void LVGL_Port_Service(void);

/** @return 1=最近一次 `LVGL_Port_Init()` 已完整成功（包含生产环境默认策略/健康状态）；半初始化粘滞 failure 返回0。 */
uint8_t LVGL_Port_IsInitialized(void);

/**
 * @brief 只读判断当前 CPU 是否正在 `lv_timer_handler()` 调用栈内。
 * @return 1=正在 LVGL timer/display/input/event callback 调度期间；0=已经返回主循环安全点。
 * @details 普通页面无需调用；`app_lvgl.c` 用它把页面 teardown 自动延迟到 handler 完整返回后，
 *          避免从事件/timer callback 内释放整个页面 owner。
 */
uint8_t LVGL_Port_IsTimerHandlerActive(void);
/**
 * @brief 读取最近一次 LVGL 移植层初始化阶段的细分状态码。
 * @return `LVGL_PortInitStatus` 枚举值；`LVGL_PORT_INIT_OK` 仅在完整生产环境初始化成功后发布，其余值用于定位核心、显示或生产策略失败阶段。
 * @note 这是只读诊断接口，不会重新初始化 LVGL，也不会改变当前显示所有权。
 */
LVGL_PortInitStatus LVGL_Port_GetInitStatus(void);

/**
 * @brief 取得当前内存分配器快照；初始化成功后会实时调用 `lv_mem_monitor()` 更新空闲容量与最大连续空闲块。
 * @param out_info 输出内存信息结构；为 NULL 时安全返回。
 */
void LVGL_Port_GetMemoryInfo(LVGL_PortMemoryInfo *out_info);

#if defined(LVGL_PORT_INTERNAL_DIAGNOSTICS)

/**
 * @brief 内部多-渲染器所有者开关；成功初始化后默认活动。
 * @details 普通独立使用不需要也不应调用；仅应用层/演示在 LCD 被 DSP/摄像头/自检临时接管时使用。
 */
/** @param active 非 0=允许 LVGL 拥有显示运行时；0=暂停 LVGL 定时器/刷新，供其它渲染器临时接管 LCD。 */
void LVGL_Port_SetActive(uint8_t active);
/** @return 1=LVGL 当前被内部调度层设为活动显示所有者；0=暂停。 */
uint8_t LVGL_Port_IsActive(void);

/**
 * @brief 完整多-渲染器应用层的内部运行时入口；调用前必须已经执行过 `LCD_Service()`。
 * @details 只推进 LVGL 自身，不再次服务 LCD。用于保留本工程已验证的
 *          `LCD -> UART -> Camera -> Demo -> LVGL` 协作式顺序；普通独立使用禁止调用。仅 `LVGL_PORT_INIT_OK`
 *          状态会真正推进 timer/flush，sticky half-init 在固定 service point 中保持惰性。
 */
void LVGL_Port_ServiceAfterLCD(void);

/**
 * @brief 检查额外 TLSF pool 之间的固定 32B red-zone，不遍历 allocator 链表。
 * @return 1=LVGL 未初始化或全部 red-zone 完整；0=发现 pool 边界越界写或 allocator 已被锁存为不可信。
 * @note 这是长时间运行自动守护应使用的接口；读取量很小，也不会跟随已损坏的 TLSF next/free 指针。
 */
uint8_t LVGL_Port_TestAllocatorPoolGuards(void);

/**
 * @brief 人工/受控场景下执行一次 LVGL/TLSF 深度结构完整性检查。
 * @return 1=LVGL 尚未初始化或 red-zone + `lv_mem_test()` 均通过；0=已检测到完整性失败。
 * @warning `lv_mem_test()` 会遍历 TLSF 内部链表。如果元数据指针已经严重损坏，深检本身可能在返回错误前触发 Fault；
 *          因此该接口不再由长稳主循环周期自动调用，只保留给启动检查和人工诊断。
 */
uint8_t LVGL_Port_TestAllocatorIntegrity(void);

/**
 * @section lvgl_port_internal_diag 内部诊断与调优接口
 * 下列接口只服务历史基准测试、系统状态诊断和压力专项合成器。
 * 生产环境业务页面禁止调用；普通页面性能优化已由 `LVGL_Port_Init()` 自动应用。
 */
/** @brief 取得显示移植层统计快照。 @param out_stats 输出统计结构；为 NULL 时安全返回。 */
void LVGL_Port_GetStats(LVGL_PortStats *out_stats);

/**
 * @brief 设置原生 DMA2D 阶段-5B 策略；只改变评估器/分派缓存策略，不改变 DMA2D 所有者/IRQ。
 * @param flags `LVGL_PortDma2dOptimizationFlags` 位图；仅内部 A/B 诊断使用。
 * @param fill_min_pixels 填充任务进入 DMA2D 的诊断像素阈值。
 * @param image_min_pixels 图像任务进入 DMA2D 的诊断像素阈值。
 * @note 阶段-5B 真机结果已证明直接缓存策略与 256 像素阈值都没有可测收益；阶段-6 产品默认恢复原生 DMA2D，二者仅保留为诊断 A/B。
 */
void LVGL_Port_SetDma2dOptimization(uint8_t flags, uint32_t fill_min_pixels, uint32_t image_min_pixels);

/** @brief 读取当前阶段-5B DMA2D 策略与钩子状态。 @param out_info 输出策略结构；为 NULL 时安全返回。 */
void LVGL_Port_GetDma2dOptimization(LVGL_PortDma2dOptimization *out_info);

/**
 * @brief 开/关阶段-6 残余开销性能分析器。
 * @param enabled 非 0=开启残余开销 DWT 性能分析包装；0=恢复不带分析开销的生产分派。
 * @details 开启后保持原生 DMA2D 可接管资格/缓存辅助函数语义，同时包装软件分派和一份
 *          原生等价 DMA2D 分派，用 DWT 拆出软件 CPU、DMA2D 设置/后置失效/分派 CPU
 *          以及调度器观察到的 DMA2D 活动墙钟跨度。仅用于显式基准测试，不作为产品默认路径。
 */
void LVGL_Port_SetResidualProfiling(uint8_t enabled);
/** @return 1=阶段-6 残余开销性能分析包装当前开启；0=关闭。 */
uint8_t LVGL_Port_IsResidualProfiling(void);

/**
 * @brief 阶段-11：注册一个可选回调，在 `lv_anim_refr_now()` 完成后立即执行。
 * @param cb 动画刷新后回调；NULL=注销。
 * @details 回调只会在协作式 `lv_timer_handler()` 上下文运行，禁止在其中启动新的异步硬件所有者。
 */
void LVGL_Port_SetAnimationPostCallback(LVGL_PortAnimationPostCallback cb);

/**
 * @brief 阶段-11：同步清空并把 ARGB8888 精灵图合成到 WT-SDRAM 的 ARGB8888 图层。
 * @param dest WT-SDRAM ARGB8888 目标图层首地址；调用期间由 DMA2D 独占写入。
 * @param width 目标图层有效宽度，单位像素。
 * @param height 目标图层有效高度，单位像素。
 * @param stride_bytes 目标相邻两行首地址的跨度，单位字节，必须容纳 `width * 4` 且为 4B/ARGB8888 像素整倍数。
 * @param sprites 精灵图命令数组，只读借用；其中像素源必须已登记为不可变 DMA2D 源。
 * @param sprite_count 命令数组元素数量。
 * @return 1=全部合成完成；0=参数/内存合同不满足或 DMA2D 任务失败。
 * @details 宽度字节数、二维 offset/footprint 与负坐标裁剪全部先做 checked arithmetic；stride 不是整像素倍数、
 *          指针整数加法可能回绕或区域越界时均 fail closed，不把截断后的 offset 下发 DMA2D。
 *          所有源必须事先注册为不可变 DMA2D 源；目标像素在整个过程保持 DMA2D 所有权。
 *          CPU 从不读取该图层的像素，因此本函数不做 CPU 缓存失效。
 */
uint8_t LVGL_Port_Dma2dComposeArgb8888(void *dest, uint32_t width, uint32_t height, uint32_t stride_bytes,
                                       const LVGL_PortArgb8888Sprite *sprites, uint32_t sprite_count);

/**
 * @brief 阶段-12：注册/启用一个合成图像源，其 DMA2D 任务会被替换为 128 次 ARGB8888 精灵图直接混合，直接写入当前 RGB565 绘制缓冲。
 * @param enabled 非 0=启用直接 RGB565 批处理拦截；0=关闭并清除登记。
 * @param marker_src 用来识别唯一合成图像任务的标记源地址；仅比较身份，不取得内存所有权。
 * @param sprites 直接合成命令数组，只读借用；其生命周期必须覆盖启用期间。
 * @param sprite_count 精灵图命令数量；必须与压力场景已验证合同一致。
 * @return 1=请求被接受；0=参数/资源合同不成立。
 * @details 命令只是 CPU 所有的元数据，可在每次动画刷新后更新；命令指向的像素源必须继续保持已登记不可变。
 */
uint8_t LVGL_Port_SetDirectRgb565Batch(uint8_t enabled, const void *marker_src,
                                       const LVGL_PortArgb8888Sprite *sprites, uint32_t sprite_count);
/** @return 1=阶段-12 直接 RGB565 批处理请求当前已启用；0=关闭。 */
uint8_t LVGL_Port_IsDirectRgb565BatchEnabled(void);

/**
 * @brief 阶段-12 最大：控制严格合同下的动画快速重启路径。
 * @param enabled 非 0=请求快速重启动画；0=关闭。
 * @param expected_count 预期活动动画总数；运行时必须精确匹配才使用快速路径。
 * @details 只有“当前全部运行中动画”完整匹配静态无限循环反向基准测试合同时，才允许跳过 LVGL 内部重复的并发动画重新扫描；任何不匹配都恢复原生语义。
 */
void LVGL_Port_SetAnimationFastRestart(uint8_t enabled, uint16_t expected_count);
/** @return 1=动画快速重启请求已开启；最终是否命中仍取决于运行时合同验证。 */
uint8_t LVGL_Port_IsAnimationFastRestartEnabled(void);

/**
 * @brief 阶段-13 Ultra：针对静态压力 Mixer 动画列表，用经合同证明的 O(N) 单遍刷新替代通用 LVGL 动画工作器。
 * @param enabled 非 0=请求启用 Ultra 单遍动画工作器；0=关闭。
 * @param expected_count 必须精确匹配的活动动画总数。
 * @details 每一个真实 `lv_anim_t` 都继续处于活动，原路径/执行回调仍照常执行；若本次刷新发现任何合同不匹配，立即回退原生工作器。
 */
void LVGL_Port_SetUltraAnimationEngine(uint8_t enabled, uint16_t expected_count);
/** @return 1=Ultra 动画引擎请求已开启；最终是否执行由精确动画合同决定。 */
uint8_t LVGL_Port_IsUltraAnimationEngineEnabled(void);
/**
 * @brief 只读返回阶段-13 基准测试生命周期优化所依赖的合同是否仍然成立。
 * @return 仅当 Ultra 已启用、最近一次完整动画-列表验证仍有效、且验证后列表没有发生变化时返回 1；否则返回 0。
 */
uint8_t LVGL_Port_IsUltraAnimationContractValid(void);

/**
 * @brief 阶段-12 最大：按 `lv_timer_handler()` 返回的下一个定时器到期延迟进行截止时刻门控。
 * @param enabled 非 0=遵守 LVGL 返回的下次到期时刻；0=每次服务都允许调用定时器处理函数。
 * @details 已经待处理的 LCD 刷新提交仍然每轮服务都会推进，不受定时器门影响。
 */
void LVGL_Port_SetTimerDeadlineGating(uint8_t enabled);
/** @return 1=定时器截止时刻门控当前开启；0=关闭。 */
uint8_t LVGL_Port_IsTimerDeadlineGating(void);
/**
 * @param enabled 非 0=请求把已验证的演示高频定时器切到指定周期；0=恢复默认周期。
 * @param period_ms 目标周期，单位毫秒；只有内部允许的安全范围才会接受。
 * @return 1=请求成功应用；0=动画合同/参数不满足。
 */
uint8_t LVGL_Port_SetHighRateTimers(uint8_t enabled, uint32_t period_ms);
/** @return 1=高频定时器覆盖请求当前已启用；0=使用默认定时器周期。 */
uint8_t LVGL_Port_IsHighRateTimersEnabled(void);
/** @return 当前高频定时器覆盖周期，单位毫秒；未启用时返回移植层记录的当前请求周期。 */
uint32_t LVGL_Port_GetHighRateTimerPeriodMs(void);

/**
 * @brief 阶段-14：允许 LCD BSP 在当前 SPI 帧后面排队一块已由 DMA2D 准备好的线序帧缓冲。
 * @param enabled 非 0=允许单深度线序帧缓冲排队；0=恢复严格“一次仅一帧”提交。
 */
void LVGL_Port_SetWirePresentPipeline(uint8_t enabled);
/** @return 1=线序帧缓冲单深度流水线当前开启；0=关闭。 */
uint8_t LVGL_Port_IsWirePresentPipelineEnabled(void);

/** @return 1=当前调用栈正位于阶段-8 包装后的 LVGL 动画定时器内部；0=其它上下文。 */
uint8_t LVGL_Port_IsInsideAnimationTimerProfile(void);

/**
 * @brief 阶段-9：在 FULL 渲染模式下批处理动画引起的无效区域更新。
 * @param enabled 非 0=启用 FULL 模式动画无效区域更新批处理；0=保持 LVGL 原生逐动画无效区域更新。
 * @details 启用后，动画定时器临时关闭显示无效区域更新，原样执行全部原生 LVGL 动画，
 *          然后恢复无效区域更新，并只对活动屏幕做一次整屏无效区域更新。
 *          如果显示不是 FULL 渲染，或进入函数前无效区域更新本来就已关闭，则完全保持原生行为。
 */
void LVGL_Port_SetAnimationInvalidationBatching(uint8_t enabled);
/** @return 1=FULL 模式动画无效区域更新批处理当前开启；0=关闭。 */
uint8_t LVGL_Port_IsAnimationInvalidationBatching(void);

/**
 * @brief 把一个 WB/WT 静态像素区一次性清理后登记为不可变 DMA2D 源；阶段-5B 直接图像快速路径据此跳过重复源清理。
 * @param address 要登记的静态像素区首地址。
 * @param length 登记范围长度，单位字节；必须完整落在允许的 SDRAM 区且地址运算不得回绕。
 * @return 1=清理并登记成功；0=参数/内存区域/登记容量不满足。
 * @warning 登记成功后调用者不得再写该像素范围；描述符/控制状态应放在范围外。
 */
uint8_t LVGL_Port_RegisterImmutableDma2dSource(const void *address, size_t length);


#endif /* LVGL_PORT_INTERNAL_DIAGNOSTICS：移植层内部诊断接口结束。 */

#ifdef __cplusplus
}
#endif

#endif /* LVGL_PORT_H：LVGL 移植层公开头文件保护结束。 */
