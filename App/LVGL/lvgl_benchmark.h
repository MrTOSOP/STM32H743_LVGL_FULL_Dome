#ifndef LVGL_BENCHMARK_H
#define LVGL_BENCHMARK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file lvgl_benchmark.h
 * @brief LVGL 真实显示链压力跑分：FULL DBUF + 原生 DMA2D 绘制 + DMA2D 线序桥接 + 80M SPI5。
 * @details 统计真实已呈现 FPS 的平均值与 500 ms 窗口最小/最大、定时器处理函数 DWT、DMA2D
 *          整帧桥接延迟、2 s 对象树周期重建、刷新提交/背压/错误及堆水位。
 *          阶段-2 最重要的 A/B 指标是与已实测阶段-1 `handler avg=312731us / handlerCPU=88.0% / FPS=2.8`
 *          比较；桥接本身约 2.06ms，真正希望下降的是 LVGL 处理函数软件绘制时间。
 */

#define LVGL_BENCHMARK_DEFAULT_SECONDS          15U
#define LVGL_BENCHMARK_MAX_SECONDS              120U
#define LVGL_BENCHMARK_PROFILE_DEFAULT_SECONDS  30U
#define LVGL_BENCHMARK_PROFILE_MIN_SECONDS       7U
#define LVGL_BENCHMARK_PROFILE_PHASES            7U

typedef enum {
    /** 阶段-4 对照：精灵图旋转 + LVGL 9.5 原生 DMA2D 缓存/评估器。 */
    LVGL_BENCHMARK_OPT_STAGE4_STOCK = 0U,
    /** 只启用 WT/不可变感知直接 DMA2D 分派/预清理绕过。 */
    LVGL_BENCHMARK_OPT_CACHE_AWARE = 1U,
    /** 只启用 256-像素小任务阈值。 */
    LVGL_BENCHMARK_OPT_SMALL_TASK_THRESHOLD = 2U,
    /** 阶段-5B 组合测试：直接缓存感知 + 小任务阈值同时启用。 */
    LVGL_BENCHMARK_OPT_STAGE5_BOTH = 3U,
    /** 阶段-8 诊断：Stage4 原生可接管资格/缓存辅助函数 + SW/DMA2D 残余开销 DWT 分类。 */
    LVGL_BENCHMARK_OPT_RESIDUAL_PROFILE = 4U,
    /** 阶段-9 A/B：保持 363 条原生 LVGL 动画，只在一次动画定时器内合并无效区域更新。 */
    LVGL_BENCHMARK_OPT_ANIM_INV_BATCH = 5U,
    /** 阶段-9 诊断：无效区域更新批处理 + 阶段-8 残余开销/动画拆分同时开启。 */
    LVGL_BENCHMARK_OPT_ANIM_INV_BATCH_PROFILE = 6U,
    /** 阶段-10 A/B：Stage9 无效区域更新批处理 + 96 个非旋转图块预渲染 ARGB8888 SDRAM 精灵图。 */
    LVGL_BENCHMARK_OPT_TILE_SPRITE = 7U,
    /** 阶段-10 诊断：图块精灵图 + 无效区域更新批处理 + 残余开销/动画拆分。 */
    LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE = 8U,
    /** 阶段-11 A/B：128 图块状态先由 DMA2D 合成一张 ARGB8888 图层，LVGL 刷新只提交一个图块图像任务。 */
    LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR = 9U,
    /** 阶段-11 诊断：批处理合成器 + 残余开销/动画拆分。 */
    LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE = 10U,
    /** 阶段-12 A/B：把一个合成标记绘制任务展开为 128 个精灵图，直接用 DMA2D 混合到 RGB565 绘制缓冲。 */
    LVGL_BENCHMARK_OPT_DIRECT_RGB565 = 11U,
    /** 阶段-12：直接-RGB565 路径，并同时启用残余开销性能分析器拆分剩余 CPU 开销。 */
    LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE = 12U,
    /** 阶段-12 最大：直接-RGB565 + 严格动画快速重启 + `lv_timer_handler()` 截止时刻门控。 */
    LVGL_BENCHMARK_OPT_MAX = 13U,
    /** 阶段-12 最大路径，同时启用残余开销性能分析器。 */
    LVGL_BENCHMARK_OPT_MAX_PROFILE = 14U,
    /** 阶段-13 Ultra：在阶段-12 直接/高频定时器基础上，使用经合同验证的单遍专用动画工作器。 */
    LVGL_BENCHMARK_OPT_ULTRA = 15U,
    /** 阶段-13 Ultra 路径，同时启用残余开销性能分析器。 */
    LVGL_BENCHMARK_OPT_ULTRA_PROFILE = 16U,
    /** 阶段-14：阶段-13 Ultra + LCD 线序帧缓冲单深度生产者/消费者流水线。 */
    LVGL_BENCHMARK_OPT_WIRE_PIPE = 17U,
    /** 阶段-14 线序流水线，同时启用残余开销性能分析器。 */
    LVGL_BENCHMARK_OPT_WIRE_PIPE_PROFILE = 18U,
    /** 阶段-15：阶段-14 流水线 + SPI EOT ISR 中受限、可证明有界的阶段链式衔接。 */
    LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN = 19U,
    /** 阶段-15 SPI-FAST 阶段链式衔接，同时启用残余开销性能分析器。 */
    LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE = 20U,
    /** 阶段-18：阶段-17 打包 SPI 供数 + 整棵对象树周期重建时的动画列表/无效区域更新专用快速路径。 */
    LVGL_BENCHMARK_OPT_CHURN_FAST = 21U,
    /** 阶段-19：阶段-18 周期重建快速路径 + 15 ms 动画/显示节拍饱和度 A/B。 */
    LVGL_BENCHMARK_OPT_SATURATE_15 = 22U,
    /** 生产环境发布门禁：使用真机验证过的完整性能栈，并同时检查周期重建生命周期完整性。 */
    LVGL_BENCHMARK_OPT_RELEASE_RC = 23U
} LVGL_BenchmarkOptimizationMode;


typedef struct {
    uint8_t valid; /**< 1=本阶段采样结果有效；0=该阶段尚未产生可比较数据。 */
    uint8_t variant; /**< 本阶段使用的演示/性能分析变体编号；具体取值由对应枚举或调用入口解释。 */
    uint16_t reserved; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
    uint32_t elapsed_ms; /**< 从本阶段/本次基准测试起点累计的实际经过时间，单位毫秒。 */
    uint32_t presented_frames; /**< LCD 驱动真正完成并记账的显示帧数，不是 LVGL 仅提交的刷新提交数。 */
    uint32_t fps_x10; /**< 平均显示帧率乘 10 后的整数值，例如 647 表示 64.7 FPS。 */
    uint32_t handler_calls; /**< 当前性能分析阶段内 `lv_timer_handler()` 调用次数。 */
    uint32_t handler_avg_us; /**< 字段 `handler_avg_us` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t handler_max_us; /**< 字段 `handler_max_us` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t handler_busy_permille; /**< 字段 `handler_busy_permille` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t native_dma2d_handler_hits; /**< LVGL 原生 DMA2D 绘制路径：其中 `handler` 对应的命中次数。 */
    uint32_t native_dma2d_error_hits; /**< LVGL 原生 DMA2D 绘制路径：其中 `error` 对应的命中次数。 */
    uint32_t native_dma2d_busy_conflicts; /**< LVGL 原生 DMA2D 绘制路径：进入/离开原生渲染窗口时 DMA2D 仍忙的冲突次数。 */
    uint32_t task_total; /**< LVGL 绘制任务分类：与 `total` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_fill; /**< LVGL 绘制任务分类：与 `fill` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_fill_dma2d_eligible; /**< LVGL 绘制任务分类：与 `fill_dma2d_eligible` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_border; /**< LVGL 绘制任务分类：与 `border` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_shadow; /**< LVGL 绘制任务分类：与 `shadow` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_text; /**< LVGL 绘制任务分类：与 `text` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_layer; /**< LVGL 绘制任务分类：与 `layer` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_image; /**< LVGL 绘制任务分类：与 `image` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t task_other; /**< LVGL 绘制任务分类：与 `other` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
} LVGL_BenchmarkProfilePhase;

typedef struct {
    uint8_t active; /**< 1=该状态机/任务当前正在运行；0=空闲。 */
    uint8_t completed; /**< 1=本次流程已完整结束并冻结结果；0=仍在采样或尚未启动。 */
    uint8_t completed_phases; /**< 已经完整结束并冻结结果的性能分析阶段数量。 */
    uint8_t current_phase; /**< 当前正在执行的性能分析阶段下标。 */
    uint32_t requested_ms; /**< 调用者请求的总采样时长，单位毫秒。 */
    LVGL_BenchmarkProfilePhase phase[LVGL_BENCHMARK_PROFILE_PHASES]; /**< 各性能分析阶段结果数组；数组下标与阶段定义一一对应。 */
} LVGL_BenchmarkProfileResult;

typedef struct {
    uint8_t active; /**< 1=该状态机/任务当前正在运行；0=空闲。 */
    uint8_t completed; /**< 1=本次流程已完整结束并冻结结果；0=仍在采样或尚未启动。 */
    uint8_t passed; /**< 1=本次发布门禁满足预设通过条件；0=未通过或结果尚未形成。 */
    uint8_t rotation_variant; /**< 0=实时变换基线；1=SDRAM 精灵图旋转优化。 */
    uint8_t optimization_mode; /**< `LVGL_BenchmarkOptimizationMode`；live 基线固定记为 Stage4 原生。 */
    uint16_t reserved; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
    uint32_t duration_ms; /**< 本次基准测试目标持续时间，单位毫秒。 */
    uint32_t elapsed_ms; /**< 从本阶段/本次基准测试起点累计的实际经过时间，单位毫秒。 */
    uint32_t presented_frames; /**< LCD 驱动真正完成并记账的显示帧数，不是 LVGL 仅提交的刷新提交数。 */
    uint32_t fps_x10; /**< 平均显示帧率乘 10 后的整数值，例如 647 表示 64.7 FPS。 */
    uint32_t fps_min_x10; /**< 500 ms 采样窗口内观察到的最低 FPS×10。 */
    uint32_t fps_max_x10; /**< 500 ms 采样窗口内观察到的最高 FPS×10。 */
    uint32_t fps_samples; /**< 有效 FPS 时间窗样本数量。 */
    uint32_t timer_calls; /**< 基准测试窗口内 `lv_timer_handler()` 调用次数。 */
    uint32_t handler_avg_us; /**< 字段 `handler_avg_us` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t handler_max_us; /**< 字段 `handler_max_us` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t handler_busy_permille; /**< 字段 `handler_busy_permille` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    /** 处理函数窗口内确实观察到原生 LVGL DMA2D 传输完成的次数。 */
    uint32_t native_dma2d_handler_hits; /**< LVGL 原生 DMA2D 绘制路径：其中 `handler` 对应的命中次数。 */
    uint32_t native_dma2d_error_hits; /**< LVGL 原生 DMA2D 绘制路径：其中 `error` 对应的命中次数。 */
    uint32_t native_dma2d_busy_conflicts; /**< LVGL 原生 DMA2D 绘制路径：进入/离开原生渲染窗口时 DMA2D 仍忙的冲突次数。 */
    uint32_t native_dma2d_tasks_eligible; /**< LVGL 原生 DMA2D 绘制路径：与 `tasks_eligible` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_threshold_reject_fill; /**< LVGL 原生 DMA2D 绘制路径：与 `threshold_reject_fill` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_threshold_reject_image; /**< LVGL 原生 DMA2D 绘制路径：与 `threshold_reject_image` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_threshold_reject_pixels; /**< LVGL 原生 DMA2D 绘制路径：其中 `threshold_reject` 对应的像素数量。 */
    uint32_t native_dma2d_transfers; /**< LVGL 原生 DMA2D 绘制路径：硬件传输次数。 */
    uint32_t native_dma2d_transfer_pixels; /**< LVGL 原生 DMA2D 绘制路径：其中 `transfer` 对应的像素数量。 */
    uint32_t native_dma2d_transfer_r2m; /**< LVGL 原生 DMA2D 绘制路径：与 `transfer_r2m` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_transfer_pfc; /**< LVGL 原生 DMA2D 绘制路径：与 `transfer_pfc` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_transfer_blend; /**< LVGL 原生 DMA2D 绘制路径：与 `transfer_blend` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t native_dma2d_clean_calls; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean` 对应的调用次数。 */
    uint32_t native_dma2d_clean_scan_bytes; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean_scan` 对应的字节数量。 */
    uint32_t native_dma2d_clean_skipped_wt; /**< LVGL 原生 DMA2D 绘制路径：因源位于 WT SDRAM 而跳过预清理的位置数量。 */
    uint32_t native_dma2d_clean_skipped_immutable; /**< LVGL 原生 DMA2D 绘制路径：因源已登记不可变而跳过预清理的位置数量。 */
    uint32_t native_dma2d_clean_skipped_bytes; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean_skipped` 对应的字节数量。 */
    uint32_t native_dma2d_clean_forwarded; /**< LVGL 原生 DMA2D 绘制路径：仍转发到原生缓存清理辅助函数的位置数量。 */
    uint32_t native_dma2d_clean_forwarded_avg_us; /**< LVGL 原生 DMA2D 绘制路径：其中 `clean_forwarded` 对应的平均耗时，单位微秒。 */

    /** 阶段-6 SW 分派性能分析器窗口。cycles 已在 finalize 转换成总 us。 */
    uint32_t sw_profile_dispatch_calls; /**< 软件绘制单元性能分析器：其中 `dispatch` 对应的调用次数。 */
    /** 全部原始 SW 分派 CPU（包含空闲/无任务），用于处理函数加法分解。 */
    uint32_t sw_profile_dispatch_us; /**< 软件绘制单元性能分析器：原始分派累计 CPU 时间，单位微秒。 */
    uint32_t sw_profile_tasks; /**< 软件绘制单元性能分析器：任务数量。 */
    /** 仅成功执行任务的 SW 分派 CPU；用于任务分类校验，不用于处理函数总账重复相加。 */
    uint32_t sw_profile_total_us; /**< 软件绘制单元性能分析器：累计耗时，单位微秒。 */
    uint32_t sw_profile_peek_us; /**< 软件绘制单元性能分析器：性能分析器为识别任务额外调用任务只读探查的累计时间，单位微秒。 */
    uint32_t sw_profile_fill_round_tasks; /**< 软件绘制单元性能分析器：其中 `fill_round` 对应的任务数量。 */
    uint32_t sw_profile_fill_round_us; /**< 软件绘制单元性能分析器：与 `fill_round_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_fill_other_tasks; /**< 软件绘制单元性能分析器：其中 `fill_other` 对应的任务数量。 */
    uint32_t sw_profile_fill_other_us; /**< 软件绘制单元性能分析器：与 `fill_other_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_border_tasks; /**< 软件绘制单元性能分析器：其中 `border` 对应的任务数量。 */
    uint32_t sw_profile_border_us; /**< 软件绘制单元性能分析器：与 `border_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_shadow_tasks; /**< 软件绘制单元性能分析器：其中 `shadow` 对应的任务数量。 */
    uint32_t sw_profile_shadow_us; /**< 软件绘制单元性能分析器：与 `shadow_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_text_tasks; /**< 软件绘制单元性能分析器：其中 `text` 对应的任务数量。 */
    uint32_t sw_profile_text_us; /**< 软件绘制单元性能分析器：与 `text_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_image_tasks; /**< 软件绘制单元性能分析器：其中 `image` 对应的任务数量。 */
    uint32_t sw_profile_image_us; /**< 软件绘制单元性能分析器：与 `image_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_layer_tasks; /**< 软件绘制单元性能分析器：其中 `layer` 对应的任务数量。 */
    uint32_t sw_profile_layer_us; /**< 软件绘制单元性能分析器：与 `layer_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t sw_profile_other_tasks; /**< 软件绘制单元性能分析器：其中 `other` 对应的任务数量。 */
    uint32_t sw_profile_other_us; /**< 软件绘制单元性能分析器：与 `other_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */

    /** 阶段-6 DMA2D 性能分析器：分派/设置/失效都是 CPU 时间，可做处理函数加法分解。 */
    uint32_t dma2d_profile_completed; /**< DMA2D 绘制单元性能分析器：完成次数。 */
    uint32_t dma2d_profile_busy_polls; /**< DMA2D 绘制单元性能分析器：其中 `busy` 对应的轮询次数。 */
    uint32_t dma2d_profile_dispatch_us; /**< DMA2D 绘制单元性能分析器：原始分派累计 CPU 时间，单位微秒。 */
    uint32_t dma2d_profile_setup_us; /**< DMA2D 绘制单元性能分析器：DMA2D 参数配置累计 CPU 时间，单位微秒。 */
    uint32_t dma2d_profile_fill_setup_us; /**< DMA2D 绘制单元性能分析器：DMA2D 填充参数配置累计 CPU 时间，单位微秒。 */
    uint32_t dma2d_profile_image_setup_us; /**< DMA2D 绘制单元性能分析器：DMA2D 图像参数配置累计 CPU 时间，单位微秒。 */
    uint32_t dma2d_profile_invalidate_us; /**< DMA2D 绘制单元性能分析器：DMA2D 完成后目标缓存失效的累计 CPU 时间，单位微秒。 */
    uint32_t dma2d_profile_setup_max_us; /**< DMA2D 绘制单元性能分析器：其中 `setup` 对应的观测到的最大耗时，单位微秒。 */
    uint32_t dma2d_profile_invalidate_max_us; /**< DMA2D 绘制单元性能分析器：其中 `invalidate` 对应的观测到的最大耗时，单位微秒。 */
    /** 活动跨度可与 SW 并行，不属于可相加 CPU 时间。 */
    uint32_t dma2d_profile_active_avg_us; /**< DMA2D 绘制单元性能分析器：其中 `active` 对应的平均耗时，单位微秒。 */
    uint32_t dma2d_profile_active_max_us; /**< DMA2D 绘制单元性能分析器：其中 `active` 对应的观测到的最大耗时，单位微秒。 */

    /** 阶段-6/7：整个基准测试窗口内的处理函数 CPU 时间拆分，单位为微秒。 */
    uint32_t handler_total_us; /**< 整个基准测试窗口内 `lv_timer_handler()` 的累计耗时，单位微秒。 */
    /** 历史阶段-6 平面余量：扣除 SW/DMA2D/桥接后的剩余时间，仅为兼容旧结果和历史对比而保留。 */
    uint32_t residual_unattributed_us; /**< 扣除已分类 SW/DMA2D/桥接后仍无法归因的历史残余开销时间，单位微秒。 */
    /** 阶段-7：精确拆分 `lv_timer_handler()` 的顶层定时器。动画与刷新回调是顺序执行的同级子项；
     * `refresh_other` 表示显示刷新回调扣除其内部 SW 分派、性能分析器只读探查、DMA2D 分派
     * 以及处理函数内桥接 CPU 时间后的剩余部分。 */
    uint32_t anim_timer_calls; /**< LVGL 动画定时器：调用次数。 */
    uint32_t anim_timer_us; /**< LVGL 动画定时器：与 `us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_timer_max_us; /**< LVGL 动画定时器：观测到的最大耗时，单位微秒。 */
    uint32_t refr_timer_calls; /**< LVGL 显示刷新定时器：调用次数。 */
    uint32_t refr_timer_us; /**< LVGL 显示刷新定时器：与 `us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t refr_timer_max_us; /**< LVGL 显示刷新定时器：观测到的最大耗时，单位微秒。 */
    uint32_t timer_core_other_us; /**< 扣除动画/刷新顶层定时器后，处理函数核心调度自身的累计时间，单位微秒。 */
    uint32_t refresh_other_us; /**< 刷新定时器扣除内部 SW/DMA2D/桥接等已知子项后的剩余时间，单位微秒。 */

    /** 阶段-8：精确拆分动画定时器内部子项。执行/路径周期可以直接相加；
     * `anim_engine_other` 表示动画定时器总 CPU 时间扣除这些回调后的动画引擎自身开销。 */
    uint32_t anim_exec_calls; /**< 动画子系统：其中 `exec` 对应的调用次数。 */
    uint32_t anim_exec_total_us; /**< 动画子系统：其中 `exec` 对应的累计耗时，单位微秒。 */
    uint32_t anim_tile_size_live_calls; /**< 动画子系统：其中 `tile_size_live` 对应的调用次数。 */
    uint32_t anim_tile_size_live_us; /**< 动画子系统：与 `tile_size_live_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_tile_size_sprite_calls; /**< 动画子系统：其中 `tile_size_sprite` 对应的调用次数。 */
    uint32_t anim_tile_size_sprite_us; /**< 动画子系统：与 `tile_size_sprite_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_tile_opa_live_calls; /**< 动画子系统：其中 `tile_opa_live` 对应的调用次数。 */
    uint32_t anim_tile_opa_live_us; /**< 动画子系统：与 `tile_opa_live_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_tile_opa_sprite_calls; /**< 动画子系统：其中 `tile_opa_sprite` 对应的调用次数。 */
    uint32_t anim_tile_opa_sprite_us; /**< 动画子系统：与 `tile_opa_sprite_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_tile_x_calls; /**< 动画子系统：其中 `tile_x` 对应的调用次数。 */
    uint32_t anim_tile_x_us; /**< 动画子系统：与 `tile_x_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_sprite_rotation_calls; /**< 动画子系统：其中 `sprite_rotation` 对应的调用次数。 */
    uint32_t anim_sprite_rotation_us; /**< 动画子系统：与 `sprite_rotation_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_label_x_calls; /**< 动画子系统：其中 `label_x` 对应的调用次数。 */
    uint32_t anim_label_x_us; /**< 动画子系统：与 `label_x_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_label_opa_calls; /**< 动画子系统：其中 `label_opa` 对应的调用次数。 */
    uint32_t anim_label_opa_us; /**< 动画子系统：与 `label_opa_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_path_calls; /**< 动画子系统：其中 `path` 对应的调用次数。 */
    uint32_t anim_path_total_us; /**< 动画子系统：其中 `path` 对应的累计耗时，单位微秒。 */
    uint32_t anim_path_ease_calls; /**< 动画子系统：其中 `path_ease` 对应的调用次数。 */
    uint32_t anim_path_ease_us; /**< 动画子系统：与 `path_ease_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_path_bounce_calls; /**< 动画子系统：其中 `path_bounce` 对应的调用次数。 */
    uint32_t anim_path_bounce_us; /**< 动画子系统：与 `path_bounce_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_path_linear_calls; /**< 动画子系统：其中 `path_linear` 对应的调用次数。 */
    uint32_t anim_path_linear_us; /**< 动画子系统：与 `path_linear_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_engine_other_us; /**< 动画定时器扣除执行/路径回调后动画引擎自身的剩余时间，单位微秒。 */

    /** 阶段-9：动画无效区域更新批处理的诊断统计。 */
    uint32_t anim_invalidation_batch_calls; /**< 动画失效区域批处理：调用次数。 */
    uint32_t anim_invalidation_batch_full_invalidates; /**< 动画失效区域批处理：批处理结束后执行整屏无效区域更新的次数。 */
    uint32_t anim_invalidation_batch_fallbacks; /**< 动画失效区域批处理：安全回退次数。 */

    /** 阶段-11：直接 ARGB8888 图块合成器的诊断统计。 */
    uint32_t batch_compose_calls; /**< ARGB8888 批量合成器：调用次数。 */
    uint32_t batch_compose_clear_transfers; /**< ARGB8888 批量合成器：其中 `clear` 对应的硬件传输次数。 */
    uint32_t batch_compose_blend_transfers; /**< ARGB8888 批量合成器：其中 `blend` 对应的硬件传输次数。 */
    uint32_t batch_compose_pixels; /**< ARGB8888 批量合成器：像素数量。 */
    uint32_t batch_compose_errors; /**< ARGB8888 批量合成器：错误次数。 */
    uint32_t batch_compose_total_us; /**< ARGB8888 批量合成器：累计耗时，单位微秒。 */
    uint32_t batch_compose_wait_us; /**< ARGB8888 批量合成器：与 `wait_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t batch_compose_avg_us; /**< ARGB8888 批量合成器：平均耗时，单位微秒。 */
    uint32_t batch_compose_wait_avg_us; /**< ARGB8888 批量合成器：其中 `wait` 对应的平均耗时，单位微秒。 */
    uint32_t batch_compose_max_us; /**< ARGB8888 批量合成器：观测到的最大耗时，单位微秒。 */

    /** 阶段-12：直接-to-RGB565 合成器的诊断统计。 */
    uint32_t direct_rgb565_marker_tasks; /**< 直接-RGB565 合成器：其中 `marker` 对应的任务数量。 */
    uint32_t direct_rgb565_blend_transfers; /**< 直接-RGB565 合成器：其中 `blend` 对应的硬件传输次数。 */
    uint32_t direct_rgb565_pixels; /**< 直接-RGB565 合成器：像素数量。 */
    uint32_t direct_rgb565_errors; /**< 直接-RGB565 合成器：错误次数。 */
    uint32_t direct_rgb565_total_us; /**< 直接-RGB565 合成器：累计耗时，单位微秒。 */
    uint32_t direct_rgb565_wait_us; /**< 直接-RGB565 合成器：与 `wait_us` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t direct_rgb565_invalidate_us; /**< 直接-RGB565 合成器：DMA2D 完成后目标缓存失效的累计 CPU 时间，单位微秒。 */
    uint32_t direct_rgb565_avg_us; /**< 直接-RGB565 合成器：平均耗时，单位微秒。 */
    uint32_t direct_rgb565_wait_avg_us; /**< 直接-RGB565 合成器：其中 `wait` 对应的平均耗时，单位微秒。 */
    uint32_t direct_rgb565_max_us; /**< 直接-RGB565 合成器：观测到的最大耗时，单位微秒。 */

    /** 阶段-12 最大：调度器/动画专项诊断统计。 */
    uint32_t anim_fast_restart_passes; /**< 动画快速重启专项路径：与 `passes` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_fast_restart_armed; /**< 动画快速重启专项路径：与 `armed` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_fast_restart_fallbacks; /**< 动画快速重启专项路径：安全回退次数。 */
    uint32_t anim_fast_restart_seen; /**< 动画快速重启专项路径：观察到有效目标的次数。 */
    uint32_t timer_gate_skips; /**< 定时器截止时刻门控：跳过次数。 */
    uint32_t timer_gate_runs; /**< 定时器截止时刻门控：实际运行次数。 */
    uint32_t timer_gate_last_wait_ms; /**< 定时器截止时刻门控：最近一次截止时刻计算得到的等待时间，单位毫秒。 */

    /** 阶段-13 Ultra：专用动画引擎诊断统计。 */
    uint32_t anim_ultra_ticks; /**< Ultra 动画引擎：与 `ticks` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_ultra_revalidations; /**< Ultra 动画引擎：与 `revalidations` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t anim_ultra_fallbacks; /**< Ultra 动画引擎：安全回退次数。 */
    uint32_t anim_ultra_seen; /**< Ultra 动画引擎：观察到有效目标的次数。 */

    /** 阶段-14：线序-顺序帧缓冲流水线诊断统计。 */
    uint32_t wire_pipeline_accept_busy; /**< 线序帧缓冲单深度流水线：SPI 正忙时仍成功把新帧桥接到另一块空闲线序帧缓冲的次数。 */
    uint32_t wire_pipeline_accept_idle; /**< 线序帧缓冲单深度流水线：SPI 空闲时立即接受并启动新帧的次数。 */
    uint32_t wire_pipeline_deferred; /**< 线序帧缓冲单深度流水线：与 `deferred` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t wire_pipeline_queued_starts; /**< 线序帧缓冲单深度流水线：从单深度已排队帧缓冲成功接力启动 SPI 的次数。 */
    uint32_t wire_pipeline_queue_full; /**< 线序帧缓冲单深度流水线：生产者发现单深度队列已满的次数。 */
    uint32_t wire_pipeline_drops; /**< 线序帧缓冲单深度流水线：与 `drops` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */

    /** 阶段-15：SPI EOT ISR 阶段链式诊断统计。 */
    uint32_t fast_spi_phase_chains; /**< SPI EOT 快速链式：SPI EOT ISR 直接接续下一短阶段的次数。 */
    uint32_t fast_spi_frames_completed; /**< SPI EOT 快速链式：其中 `frames` 对应的完成次数。 */
    uint32_t fast_spi_queued_handoffs; /**< SPI EOT 快速链式：最终 EOT ISR 直接把已排队帧切为活动帧的次数。 */
    uint32_t fast_spi_errors; /**< SPI EOT 快速链式：错误次数。 */
    uint32_t fast_spi_frame_avg_us; /**< SPI EOT 快速链式：整帧事务平均耗时，单位微秒。 */
    uint32_t fast_spi_frame_max_us; /**< SPI EOT 快速链式：观测到的整帧事务最大耗时，单位微秒。 */
    uint32_t fast_spi_command_avg_us; /**< SPI EOT 快速链式：其中 `command` 对应的平均耗时，单位微秒。 */
    uint32_t fast_spi_pixel_avg_us; /**< SPI EOT 快速链式：其中 `pixel` 对应的平均耗时，单位微秒。 */
    uint32_t fast_spi_chain_gap_avg_us; /**< SPI EOT 快速链式：其中 `chain_gap` 对应的平均耗时，单位微秒。 */
    uint32_t fast_spi_pixel_effective_kbps; /**< SPI EOT 快速链式：其中 `pixel` 对应的按真实像素阶段折算的有效 SPI 吞吐率，单位 kbit/s。 */
    uint32_t fast_spi_command_phases; /**< SPI EOT 快速链式：已完成的 CASET/RASET/RAMWR 等命令阶段数量。 */
    uint32_t fast_spi_pixel_chunks; /**< SPI EOT 快速链式：已完成的像素 DMA 数据块数量。 */

    /** 阶段-17：运行时读取 SPI45 实际时钟、DMA 打包与 FIFO 配置真值。 */
    uint32_t spi_kernel_hz; /**< SPI5/DMA 运行时合同：与 `kernel_hz` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_baud_hz; /**< SPI5/DMA 运行时合同：与 `baud_hz` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_wire_ideal_us; /**< SPI5/DMA 运行时合同：其中 `wire` 对应的按当前 SPI 线速发送一整帧的理论最低线时，单位微秒。 */
    uint32_t spi_fifo_threshold_data; /**< SPI5 FIFO 阈值的 HAL/寄存器配置值，用于核对 FTH4 合同。 */
    uint32_t spi_dma_mem_data_bytes; /**< SPI5/DMA 运行时合同：其中 `dma_mem_data` 对应的字节数量。 */
    uint32_t spi_dma_periph_data_bytes; /**< SPI5/DMA 运行时合同：其中 `dma_periph_data` 对应的字节数量。 */
    uint32_t spi_dma_packing_factor; /**< SPI5/DMA 运行时合同：与 `dma_packing_factor` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_dma_fifo_enabled; /**< SPI5/DMA 运行时合同：与 `dma_fifo_enabled` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_dma_fifo_threshold; /**< SPI5/DMA 运行时合同：与 `dma_fifo_threshold` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_dma_mem_burst; /**< SPI5/DMA 运行时合同：与 `dma_mem_burst` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_dma_periph_burst; /**< SPI5/DMA 运行时合同：与 `dma_periph_burst` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_hal_errors; /**< SPI5/DMA 运行时合同：其中 `hal` 对应的错误次数。 */
    uint32_t spi_hal_error_last; /**< SPI5/DMA 运行时合同：与 `hal_error_last` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t spi_dma_errors; /**< SPI5/DMA 运行时合同：其中 `dma` 对应的错误次数。 */
    uint32_t spi_dma_error_last; /**< SPI5/DMA 运行时合同：与 `dma_error_last` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */

    /** 普通处理函数与每次 2s 重建后第一笔处理函数分离。 */
    uint32_t steady_handler_calls; /**< 非周期重建首帧的稳态 `lv_timer_handler()`：调用次数。 */
    uint32_t steady_handler_avg_us; /**< 非周期重建首帧的稳态 `lv_timer_handler()`：平均耗时，单位微秒。 */
    uint32_t steady_handler_max_us; /**< 非周期重建首帧的稳态 `lv_timer_handler()`：观测到的最大耗时，单位微秒。 */
    uint32_t post_churn_handler_calls; /**< 对象树重建后的第一笔 `lv_timer_handler()`：调用次数。 */
    uint32_t post_churn_handler_avg_us; /**< 对象树重建后的第一笔 `lv_timer_handler()`：平均耗时，单位微秒。 */
    uint32_t post_churn_handler_max_us; /**< 对象树重建后的第一笔 `lv_timer_handler()`：观测到的最大耗时，单位微秒。 */

    uint32_t dma2d_bridge_calls; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：调用次数。 */
    uint32_t dma2d_bridge_avg_us; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：平均耗时，单位微秒。 */
    uint32_t dma2d_bridge_max_us; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：观测到的最大耗时，单位微秒。 */
    /** 阶段-6：精确区分桥接 CPU 周期是否发生在 lv_timer_handler 计时窗口内。 */
    uint32_t dma2d_bridge_in_handler_us; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：发生在 `lv_timer_handler()` 计时窗口内的累计耗时，单位微秒。 */
    uint32_t dma2d_bridge_outside_handler_us; /**< RGB565→线序 RGB565 全帧 DMA2D 桥接：发生在 `lv_timer_handler()` 计时窗口外的累计耗时，单位微秒。 */
    uint32_t flush_requests; /**< LVGL 刷新提交提交链：与 `requests` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t flush_submitted; /**< LVGL 刷新提交提交链：与 `submitted` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t flush_completed; /**< LVGL 刷新提交提交链：完成次数。 */
    uint32_t flush_deferred; /**< LVGL 刷新提交提交链：与 `deferred` 指标对应的诊断统计值；具体分组语义见本结构体上方的阶段说明。 */
    uint32_t flush_errors; /**< LVGL 刷新提交提交链：错误次数。 */
    uint32_t lcd_errors; /**< 基准测试窗口内 LCD BSP 新增的错误数量。 */
    uint32_t heap_free_before; /**< 基准测试开始前 LVGL 堆总空闲容量，单位字节。 */
    uint32_t heap_free_after; /**< 基准测试结束后 LVGL 堆总空闲容量，单位字节。 */
    uint32_t heap_free_min; /**< 基准测试运行期间观察到的最低堆空闲容量，单位字节。 */
    uint32_t heap_big_before; /**< 基准测试开始前最大连续空闲块，单位字节。 */
    uint32_t heap_big_after; /**< 基准测试结束后最大连续空闲块，单位字节。 */
    uint32_t stress_rebuilds; /**< 压力对象树完整重建次数。 */
    uint32_t churn_avg_us; /**< 整棵压力对象树一次销毁+重建的平均耗时，单位微秒。 */
    uint32_t churn_max_us; /**< 整棵压力对象树一次销毁+重建的最大耗时，单位微秒。 */
    uint32_t churn_fast_rebuilds; /**< 启用周期重建快速路径后完成的对象树重建次数。 */
    uint32_t churn_fast_bulk_deletes; /**< 快速周期重建中批量脱离动画的累计调用次数。 */
    uint32_t churn_fast_scanless_starts; /**< 快速周期重建中新动画无需扫描旧链表即可启动的累计次数。 */
    uint32_t churn_fast_invalidation_batches; /**< 快速周期重建中合并无效区域更新的累计次数。 */
    uint32_t churn_fast_fallbacks; /**< 快速周期重建合同不满足而进入安全回退的次数。 */
    uint32_t churn_fast_bulk_delete_avg_us; /**< 批量脱离动画的平均耗时，单位微秒。 */
    uint32_t churn_fast_bulk_delete_max_us; /**< 批量脱离动画的最大耗时，单位微秒。 */
    uint32_t churn_fast_obj_clean_avg_us; /**< `lv_obj_clean()` 的平均耗时，单位微秒。 */
    uint32_t churn_fast_obj_clean_max_us; /**< `lv_obj_clean()` 的最大耗时，单位微秒。 */
    uint32_t churn_fast_scene_build_avg_us; /**< 压力对象树重建阶段的平均耗时，单位微秒。 */
    uint32_t churn_fast_scene_build_max_us; /**< 压力对象树重建阶段的最大耗时，单位微秒。 */
    uint16_t stress_objects_min; /**< 基准测试期间观察到的压力对象数量最低值，用于证明对象树没有异常丢失。 */
    uint16_t stress_anims_min; /**< 基准测试期间观察到的真实动画数量最低值，用于证明动画生命周期完整。 */
    uint32_t stress_integrity_failures; /**< 压力对象/动画数量或生命周期合同被破坏的累计次数。 */
} LVGL_BenchmarkResult;

/**
 * @brief 初始化 LVGL 基准测试状态机和内部结果快照。
 * @details 只重置诊断状态，不启动跑分、不切换页面，也不改变生产环境优化开关；正常产品启动可调用一次。
 */
void LVGL_Benchmark_Init(void);

/**
 * @brief 启动非阻塞跑分。调用者应先切到 LVGL 页面并暂停其它会独占显示链的测试。
 * @param seconds 本次跑分目标时长，单位秒；合法范围为 1..`LVGL_BENCHMARK_MAX_SECONDS`。
 * @return 1=成功启动；0=LVGL/演示未准备好、参数非法或已有测试运行。
 */
uint8_t LVGL_Benchmark_Start(uint32_t seconds);

/**
 * @brief 启动精灵图-旋转基准测试，并选择阶段-5B A/B、阶段-8 残余开销性能分析器或阶段-9 无效区域更新批处理。
 * @param seconds 本次跑分目标时长，单位秒；合法范围与普通基准测试一致。
 * @param mode 要启用的历史 A/B 或发布候选优化组合；必须是 `LVGL_BenchmarkOptimizationMode` 有效枚举值。
 * @return 1=参数和运行环境满足合同并成功启动；0=已有测试运行、环境未就绪或模式非法。
 * @details `STAGE4_STOCK` 与旧 `lvgl bench opt N` 完全同语义；`RESIDUAL_PROFILE` 保持原生可接管资格/缓存辅助函数，
 *          同时对软件与 DMA2D 分派做 DWT 分类；阶段-9 批处理只改变 FULL 渲染无效区域更新记账，
 *          不减少动画描述符、回调或最终视觉状态。
 */
uint8_t LVGL_Benchmark_StartOptimizedMode(uint32_t seconds, LVGL_BenchmarkOptimizationMode mode);


/** @brief 用户主动停止当前基准测试；已经采集到的窗口仍按“部分结果”完成汇总。 */
void LVGL_Benchmark_Stop(void);

/**
 * @brief 每次 LVGL 运行时服务（public `LVGL_Port_Service()` 或应用层内部 `ServiceAfterLCD()`）后调用一次，
 *        用于采集刚完成的处理函数周期与检查结束条件。
 */
void LVGL_Benchmark_Service(void);

/** @return 1=普通/优化基准测试正在运行；0=空闲或当前只有其它诊断模式。 */
uint8_t LVGL_Benchmark_IsActive(void);

/**
 * @brief 启动消融式渲染剖析。总时长会平均分给 7 个压力 Mixer 变体。
 * @param seconds 总剖析时长，单位秒；必须不少于 `LVGL_BENCHMARK_PROFILE_MIN_SECONDS`，各阶段按总时长分摊。
 * @return 1=剖析成功启动；0=环境未就绪、参数非法或已有测试占用基准测试状态机。
 * @details 性能分析模式关闭 2 s 内存分配器周期重建，避免把对象重建时间混进渲染对比；每个变体仍保持
 *          146 个对象 / 363 条动画。`DRAW_TASK_ADDED` 事件只在性能分析中启用，因此普通基准测试
 *          不承担额外事件开销。
 */
uint8_t LVGL_Benchmark_StartProfile(uint32_t seconds);

/** @return 1=消融式渲染剖析当前正在运行；0=未运行。 */
uint8_t LVGL_Benchmark_IsProfileActive(void);

/**
 * @brief 复制最近一次已完成或当前正在累计的基准测试结果快照。
 * @param out_result 输出结构指针；为 NULL 时函数安全返回，不写任何内存。
 */
void LVGL_Benchmark_GetResult(LVGL_BenchmarkResult *out_result);

#ifdef __cplusplus
}
#endif

#endif /* LVGL_BENCHMARK_H：LVGL 基准测试内部诊断头文件保护结束。 */
