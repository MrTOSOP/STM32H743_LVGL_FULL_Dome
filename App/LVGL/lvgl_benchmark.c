/**
 * @file lvgl_benchmark.c
 * @brief STM32H743 + LVGL 9.5 的项目内自包含压力跑分。
 *
 * @details
 * 与“只创建几个控件再看 FPS”的轻量测试不同，本测试锁定 `Stress Mixer`：146 个 LVGL 对象、
 * 363 条并行动画，叠加透明度/圆角/边框/阴影/文字/尺寸与位置变化；每 2 秒还会完整销毁并
 * 重建该压力对象树，额外覆盖内存分配器/对象生命周期。由于移植层使用 FULL 渲染模式，任何
 * 动画无效区域更新都会走真实的：LVGL SW + 原生 DMA2D 绘制 -> WT SDRAM 绘制/图层缓冲区 ->
 * DMA2D 全屏字节交换/复制 -> LCD 内部 WB 线序帧缓冲 -> 80 Mbit/s SPI5 DMA -> ST7789 链路。
 *
 * 本模块不直接调用 LCD HAL/DMA，不拥有帧缓冲；仅采样移植层/LCD 的公开统计与 DWT 周期。
 * `lvgl bench opt N` 保留相同 2s 周期重建与 146/363 压力，只把高频旋转改成 WB-SDRAM 预计算精灵图，
 * 用于无性能分析器探针的真实优化 A/B。`lvgl bench profile N` 是诊断模式：在总 N 秒内依次运行 7 个同规模压力 Mixer 变体，
 * 用消融法定位阴影 / 圆角 / 文字 / 旋转的成本，并通过 DRAW_TASK_ADDED 统计任务组成与
 * LVGL 9.5 DMA2D 填充规则的“可接管比例”。性能分析关闭 2s 周期重建，避免内存分配器重建污染渲染比较。
 */

#define LVGL_DEMO_INTERNAL_DIAGNOSTICS 1
#define LVGL_PORT_INTERNAL_DIAGNOSTICS 1
#include "lvgl_benchmark.h"

#include "bsp_uart.h"
#define LCD_INTERNAL_DIAGNOSTICS 1
#include "lcd.h"
#undef LCD_INTERNAL_DIAGNOSTICS
#include "lvgl_demo.h"
#include "lvgl_port.h"
#include "main.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LVGL_BENCHMARK_HEAP_SAMPLE_MS   250U
#define LVGL_BENCHMARK_FPS_SAMPLE_MS    500U
#define LVGL_BENCHMARK_CHURN_MS        2000U

_Static_assert(LVGL_BENCHMARK_PROFILE_PHASES == LVGL_DEMO_PROFILE_COUNT,
               "LVGL benchmark profile phase count must match LVGL demo profile variants.");

static LVGL_BenchmarkResult s_result; /**< 当前普通基准测试 run 的完整结果结构；开始时清零，服务过程中增量填充，结束后作为只读结果返回。 */
static LVGL_PortStats s_base_port; /**< 基准测试起点的移植层统计快照；最终结果通过“当前值-基线值”得到窗口内增量。 */
static uint32_t s_base_lcd_frames; /**< 基准测试起点 LCD 成功已呈现帧计数。 */
static uint32_t s_base_lcd_errors; /**< 基准测试起点 LCD 错误计数，用于保证测试期间没有隐藏显示故障。 */
static uint32_t s_base_stress_rebuilds; /**< 基准测试起点压力场景重建计数；用于验证 2 s 周期重建实际发生次数。 */
static uint32_t s_started_ms; /**< 当前基准测试窗口开始 HAL tick，单位 ms。 */
static uint32_t s_last_heap_sample_ms; /**< 上次堆健康状态/usage 采样 tick；按固定周期降低诊断自身开销。 */
static uint32_t s_last_fps_sample_ms; /**< 上次短窗口 FPS 采样 tick。 */
static uint32_t s_last_fps_sample_frames; /**< 上次 FPS 采样时的累计帧基线。 */
static uint32_t s_last_churn_ms; /**< 上次触发压力->压力重建的 tick；用于维持 2 s 固定周期重建节拍。 */
static uint32_t s_last_timer_calls_seen; /**< 上次服务已处理到的移植层定时器-处理函数 call 计数，用于增量采样。 */
static uint32_t s_last_dma2d_calls_seen; /**< 上次服务已处理到的 DMA2D 分派 call 计数，用于窗口最大值/增量统计。 */
static uint32_t s_dma2d_cycles_max_window; /**< 当前基准测试窗口内观察到的单次 DMA2D 分派最大 DWT 周期。 */
static uint64_t s_handler_cycles_total; /**< 当前基准测试窗口 `lv_timer_handler()` CPU 周期总和；64 位避免长窗口累计溢出。 */
static uint32_t s_handler_cycles_max_window; /**< 窗口内单次 `lv_timer_handler()` 最大 DWT 周期。 */
static uint64_t s_churn_cycles_total; /**< 所有压力重建/周期重建操作的 DWT 周期总和。 */
static uint32_t s_churn_cycles_max; /**< 单次周期重建/重建的最大 DWT 周期。 */
static uint32_t s_churn_samples; /**< 已经完成并纳入统计的周期重建次数。 */
static uint8_t s_post_churn_pending; /**< 刚执行周期重建后置 1，用于把紧随其后的处理函数样本归类到周期重建后窗口。 */
static uint64_t s_steady_handler_cycles_total; /**< 非周期重建后稳态处理函数样本的周期总和。 */
static uint32_t s_steady_handler_cycles_max; /**< 稳态处理函数单次最大周期。 */
static uint32_t s_steady_handler_calls; /**< 稳态处理函数样本数量。 */
static uint64_t s_post_churn_handler_cycles_total; /**< 周期重建后首批处理函数样本周期总和，用于隔离重建后的瞬时成本。 */
static uint32_t s_post_churn_handler_cycles_max; /**< 周期重建后处理函数单次最大周期。 */
static uint32_t s_post_churn_handler_calls; /**< 周期重建后处理函数样本数量。 */
static uint8_t s_initialized; /**< 基准测试模块自身是否已完成一次性初始化；不代表当前有测试正在运行。 */
/* 基准测试/性能分析临时覆盖产品态 DMA2D 策略；结束或失败路径必须恢复。 */
static LVGL_PortDma2dOptimization s_saved_dma2d_opt; /**< 进入基准测试前保存的移植层 DMA2D 策略，退出/失败路径必须原样恢复。 */
static uint8_t s_dma2d_opt_saved; /**< `s_saved_dma2d_opt` 是否包含有效快照；防止未保存就执行恢复。 */
static uint8_t s_saved_residual_profile; /**< 进入测试前残余开销性能分析器开关快照。 */
static uint8_t s_saved_anim_inv_batch; /**< 进入测试前动画无效区域更新批处理开关快照。 */
static uint8_t s_saved_anim_fast_restart; /**< 进入测试前动画快速重启开关快照。 */
static uint8_t s_saved_anim_ultra; /**< 进入测试前 Ultra 工作器开关快照。 */
static uint8_t s_saved_timer_gate; /**< 进入测试前定时器截止时刻门控开关快照。 */
static uint8_t s_saved_high_rate_timers; /**< 进入测试前 high-rate 定时器开关快照。 */
static uint32_t s_saved_high_rate_period_ms; /**< 进入测试前 high-rate 定时器周期，单位 ms。 */
static uint8_t s_saved_wire_pipeline; /**< 进入测试前 LCD 线序单深度流水线开关快照。 */
static uint8_t s_saved_fast_spi_chain; /**< 进入测试前 SPI-FAST EOT 链式衔接开关快照。 */
static LCD_FastSpiStats s_base_fast_spi; /**< 基准测试起点 SPI-FAST 统计基线，用差值计算窗口内阶段/帧时序。 */
static LCD_SpiBusStats s_base_spi_bus; /**< 基准测试起点 SPI/DMA 硬件真值/错误统计基线。 */

static LVGL_BenchmarkProfileResult s_profile_result; /**< 多阶段残余开销性能分析的最终结果结构。 */
static LVGL_PortStats s_profile_base_port; /**< 当前性能分析阶段开始时的移植层统计基线。 */
static uint32_t s_profile_base_lcd_frames; /**< 当前性能分析阶段开始时的 LCD 帧基线。 */
static uint32_t s_profile_started_ms; /**< 整个多阶段性能分析的开始 tick。 */
static uint32_t s_profile_phase_started_ms; /**< 当前性能分析阶段的开始 tick。 */
static uint32_t s_profile_phase_duration_ms; /**< 单个性能分析阶段的目标持续时间，单位 ms。 */
static uint32_t s_profile_last_timer_calls_seen; /**< 性能分析采样已处理到的定时器-处理函数 call 计数。 */
static uint32_t s_profile_handler_cycles_max; /**< 当前性能分析阶段观察到的处理函数单次最大 DWT 周期。 */

static void bench_restore_dma2d_policy(void);

/**
 * @brief 把 32 位 DWT 周期数按当前 SystemCoreClock 换算为微秒。
 * @param cycles DWT 周期数。
 * @return 按 `SystemCoreClock` 换算并四舍五入/截断后的微秒数；频率无效时使用模块安全回退值。
 */
static uint32_t bench_cycles_to_us(uint32_t cycles)
{
    if (SystemCoreClock == 0U) return 0U;
    return (uint32_t)((((uint64_t)cycles * 1000000ULL) + ((uint64_t)SystemCoreClock / 2ULL)) /
                      (uint64_t)SystemCoreClock);
}

/**
 * @brief 把 64 位累计 DWT 周期数按当前 SystemCoreClock 换算为饱和 32 位微秒值。
 * @param cycles DWT 周期数。
 * @return 64 位 DWT 周期累计值换算得到的微秒数；超过 32 位输出范围时按实现规则饱和。
 */
static uint32_t bench_cycles64_to_us(uint64_t cycles)
{
    /* 局部变量：`us`：DWT 周期数换算后的微秒中间值，使用 64 位避免长时间统计溢出。 */
    uint64_t us;
    if (SystemCoreClock == 0U) return 0U;
    us = ((cycles * 1000000ULL) + ((uint64_t)SystemCoreClock / 2ULL)) / (uint64_t)SystemCoreClock;
    return (us > UINT32_MAX) ? UINT32_MAX : (uint32_t)us;
}

/**
 * @brief 判断指定基准测试模式是否需要启用残余开销性能分析器。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“残余开销性能分析器”策略；否则返回 0。
 */
static uint8_t bench_mode_is_residual(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_RESIDUAL_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_ANIM_INV_BATCH_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_MAX_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_WIRE_PIPE_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE);
}

/**
 * @brief 判断指定基准测试模式是否包含 `wire/pipeline` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“线序帧缓冲单深度流水线”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_wire_pipeline(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_WIRE_PIPE ||
                     mode == LVGL_BENCHMARK_OPT_WIRE_PIPE_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN ||
                     mode == LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_CHURN_FAST ||
                     mode == LVGL_BENCHMARK_OPT_SATURATE_15 ||
                     mode == LVGL_BENCHMARK_OPT_RELEASE_RC);
}

/**
 * @brief 判断指定基准测试模式是否包含 `fast/spi/chain` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“SPI-FAST 有界 EOT 中断阶段链”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_fast_spi_chain(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN ||
                     mode == LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_CHURN_FAST ||
                     mode == LVGL_BENCHMARK_OPT_SATURATE_15 ||
                     mode == LVGL_BENCHMARK_OPT_RELEASE_RC);
}

/**
 * @brief 判断指定基准测试模式是否包含 `fast/churn` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“快速-周期重建生命周期路径”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_fast_churn(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_CHURN_FAST ||
                     mode == LVGL_BENCHMARK_OPT_SATURATE_15 ||
                     mode == LVGL_BENCHMARK_OPT_RELEASE_RC);
}

/**
 * @brief 判断指定基准测试模式是否包含 `anim/inv/batch` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“动画无效区域更新批处理”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_anim_inv_batch(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_ANIM_INV_BATCH ||
                     mode == LVGL_BENCHMARK_OPT_ANIM_INV_BATCH_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_TILE_SPRITE ||
                     mode == LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR ||
                     mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565 ||
                     mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_MAX ||
                     mode == LVGL_BENCHMARK_OPT_MAX_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA_PROFILE ||
                     bench_mode_uses_wire_pipeline(mode));
}

/**
 * @brief 判断指定基准测试模式是否包含 `tile/sprite` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“预计算图块精灵图”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_tile_sprite(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_TILE_SPRITE ||
                     mode == LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR ||
                     mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565 ||
                     mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_MAX ||
                     mode == LVGL_BENCHMARK_OPT_MAX_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA_PROFILE ||
                     bench_mode_uses_wire_pipeline(mode));
}

/**
 * @brief 判断指定基准测试模式是否包含 `batch/compositor` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“ARGB8888 批处理合成器”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_batch_compositor(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR ||
                     mode == LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE);
}

/**
 * @brief 判断指定基准测试模式是否包含 `direct/rgb565` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“直接-RGB565 合成器”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_direct_rgb565(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565 ||
                     mode == LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_MAX ||
                     mode == LVGL_BENCHMARK_OPT_MAX_PROFILE ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA ||
                     mode == LVGL_BENCHMARK_OPT_ULTRA_PROFILE ||
                     bench_mode_uses_wire_pipeline(mode));
}

/**
 * @brief 判断指定基准测试模式是否包含 `anim/fast/restart` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“动画快速重启”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_anim_fast_restart(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_MAX || mode == LVGL_BENCHMARK_OPT_MAX_PROFILE);
}

/**
 * @brief 判断指定基准测试模式是否包含 `anim/ultra` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“Ultra 动画工作器”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_anim_ultra(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(mode == LVGL_BENCHMARK_OPT_ULTRA || mode == LVGL_BENCHMARK_OPT_ULTRA_PROFILE ||
                     bench_mode_uses_wire_pipeline(mode));
}

/**
 * @brief 判断指定基准测试模式是否包含 `timer/gate` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“定时器截止时刻门”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_timer_gate(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(bench_mode_uses_anim_fast_restart(mode) || bench_mode_uses_anim_ultra(mode));
}

/**
 * @brief 判断指定基准测试模式是否包含 `high/rate/timers` 专项策略。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示给定基准测试模式包含“高频动画/刷新定时器”策略；否则返回 0。
 */
static uint8_t bench_mode_uses_high_rate_timers(LVGL_BenchmarkOptimizationMode mode)
{
    return (uint8_t)(bench_mode_uses_anim_fast_restart(mode) || bench_mode_uses_anim_ultra(mode));
}

/**
 * @brief 根据基准测试模式返回应使用的高频动画/显示定时器周期。
 * @param mode 基准测试/优化模式枚举值。
 * @return 该基准测试模式要求的高频定时器周期，单位毫秒；不使用高频定时器的模式返回 0。
 */
static uint32_t bench_mode_high_rate_period_ms(LVGL_BenchmarkOptimizationMode mode)
{
    if (!bench_mode_uses_high_rate_timers(mode)) return 0U;
    return (mode == LVGL_BENCHMARK_OPT_SATURATE_15 || mode == LVGL_BENCHMARK_OPT_RELEASE_RC)
           ? LVGL_PORT_RELEASE_TIMER_PERIOD_MS : 16U;
}

/**
 * @brief 把基准测试的旋转变体和优化模式组合转换为日志中使用的稳定短名称。
 * @param rotation_variant 0=实时旋转基线；1=预计算精灵图旋转。
 * @param mode `LVGL_BenchmarkOptimizationMode` 优化模式。
 * @return 指向静态只读字符串的指针；调用者不得修改或释放。
 */
static const char *bench_mode_name(uint8_t rotation_variant, LVGL_BenchmarkOptimizationMode mode)
{
    if (!rotation_variant) return "LIVE-TRANSFORM-BASELINE";
    switch (mode) {
        case LVGL_BENCHMARK_OPT_CACHE_AWARE:
            return "SPRITE-ROT+CACHE-DIRECT";
        case LVGL_BENCHMARK_OPT_SMALL_TASK_THRESHOLD:
            return "SPRITE-ROT+THRESH-256";
        case LVGL_BENCHMARK_OPT_STAGE5_BOTH:
            return "SPRITE-ROT+STAGE5B-BOTH";
        case LVGL_BENCHMARK_OPT_RESIDUAL_PROFILE:
            return "SPRITE-ROT+RESIDUAL-PROFILE";
        case LVGL_BENCHMARK_OPT_ANIM_INV_BATCH:
            return "SPRITE-ROT+ANIM-INV-BATCH";
        case LVGL_BENCHMARK_OPT_ANIM_INV_BATCH_PROFILE:
            return "SPRITE-ROT+ANIM-INV-BATCH-PROFILE";
        case LVGL_BENCHMARK_OPT_TILE_SPRITE:
            return "SPRITE-ROT+INV-BATCH+TILE-SPRITE";
        case LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE:
            return "SPRITE-ROT+INV-BATCH+TILE-SPRITE-PROFILE";
        case LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR:
            return "SPRITE-ROT+INV-BATCH+BATCH-COMPOSITOR";
        case LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE:
            return "SPRITE-ROT+INV-BATCH+BATCH-COMPOSITOR-PROFILE";
        case LVGL_BENCHMARK_OPT_DIRECT_RGB565:
            return "SPRITE-ROT+INV-BATCH+DIRECT-RGB565";
        case LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE:
            return "SPRITE-ROT+INV-BATCH+DIRECT-RGB565-PROFILE";
        case LVGL_BENCHMARK_OPT_MAX:
            return "SPRITE-ROT+DIRECT-RGB565+ANIMFAST+TIMERGATE";
        case LVGL_BENCHMARK_OPT_MAX_PROFILE:
            return "SPRITE-ROT+DIRECT-RGB565+ANIMFAST+TIMERGATE-PROFILE";
        case LVGL_BENCHMARK_OPT_ULTRA:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+TIMERGATE";
        case LVGL_BENCHMARK_OPT_ULTRA_PROFILE:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+TIMERGATE-PROFILE";
        case LVGL_BENCHMARK_OPT_WIRE_PIPE:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+WIRE-PIPE";
        case LVGL_BENCHMARK_OPT_WIRE_PIPE_PROFILE:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+WIRE-PIPE-PROFILE";
        case LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+WIRE-PIPE+SPI-FAST+PACKED-FEED";
        case LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+WIRE-PIPE+SPI-FAST+PACKED-FEED-PROFILE";
        case LVGL_BENCHMARK_OPT_CHURN_FAST:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+WIRE-PIPE+SPI-FAST+PACKED-FEED+CHURN-FAST";
        case LVGL_BENCHMARK_OPT_SATURATE_15:
            return "SPRITE-ROT+DIRECT-RGB565+ANIM-ULTRA+WIRE-PIPE+SPI-FAST+PACKED-FEED+CHURN-FAST+SAT15";
        case LVGL_BENCHMARK_OPT_RELEASE_RC:
            return "PROD-FULL-OPT+363-ANIM+CHURN+15MS+FTH4";
        case LVGL_BENCHMARK_OPT_STAGE4_STOCK:
        default:
            return "SPRITE-ROT-WB-SDRAM";
    }
}

/**
 * @brief 保存当前移植层 DMA2D 策略，并按基准测试模式临时应用目标 A/B 配置。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示旧策略已保存且目标模式的 DMA2D/动画/管线策略全部应用；0 表示任何必需策略无法建立。
 */
static uint8_t bench_save_and_apply_dma2d_policy(LVGL_BenchmarkOptimizationMode mode)
{
    /* 局部变量：`flags`：根据基准测试模式组合出的 DMA2D 优化位掩码。 */
    uint8_t flags = 0U;

    if (s_dma2d_opt_saved) return 0U;
    LVGL_Port_GetDma2dOptimization(&s_saved_dma2d_opt);
    if (!s_saved_dma2d_opt.hook_ready) return 0U;
    s_saved_residual_profile = LVGL_Port_IsResidualProfiling();
    s_saved_anim_inv_batch = LVGL_Port_IsAnimationInvalidationBatching();
    s_saved_anim_fast_restart = LVGL_Port_IsAnimationFastRestartEnabled();
    s_saved_anim_ultra = LVGL_Port_IsUltraAnimationEngineEnabled();
    s_saved_timer_gate = LVGL_Port_IsTimerDeadlineGating();
    s_saved_high_rate_timers = LVGL_Port_IsHighRateTimersEnabled();
    s_saved_high_rate_period_ms = LVGL_Port_GetHighRateTimerPeriodMs();
    s_saved_wire_pipeline = LVGL_Port_IsWirePresentPipelineEnabled();
    s_saved_fast_spi_chain = LCD_IsFastSpiChainEnabled();

    switch (mode) {
        case LVGL_BENCHMARK_OPT_STAGE4_STOCK:
            flags = 0U;
            break;
        case LVGL_BENCHMARK_OPT_CACHE_AWARE:
            flags = LVGL_PORT_DMA2D_OPT_CACHE_AWARE;
            break;
        case LVGL_BENCHMARK_OPT_SMALL_TASK_THRESHOLD:
            flags = LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD;
            break;
        case LVGL_BENCHMARK_OPT_STAGE5_BOTH:
            flags = LVGL_PORT_DMA2D_OPT_CACHE_AWARE | LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD;
            break;
        case LVGL_BENCHMARK_OPT_RESIDUAL_PROFILE:
        case LVGL_BENCHMARK_OPT_ANIM_INV_BATCH:
        case LVGL_BENCHMARK_OPT_ANIM_INV_BATCH_PROFILE:
        case LVGL_BENCHMARK_OPT_TILE_SPRITE:
        case LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE:
        case LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR:
        case LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE:
        case LVGL_BENCHMARK_OPT_DIRECT_RGB565:
        case LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE:
        case LVGL_BENCHMARK_OPT_MAX:
        case LVGL_BENCHMARK_OPT_MAX_PROFILE:
        case LVGL_BENCHMARK_OPT_ULTRA:
        case LVGL_BENCHMARK_OPT_ULTRA_PROFILE:
        case LVGL_BENCHMARK_OPT_WIRE_PIPE:
        case LVGL_BENCHMARK_OPT_WIRE_PIPE_PROFILE:
        case LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN:
        case LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE:
        case LVGL_BENCHMARK_OPT_CHURN_FAST:
        case LVGL_BENCHMARK_OPT_SATURATE_15:
        case LVGL_BENCHMARK_OPT_RELEASE_RC:
            flags = 0U;
            break;
        default:
            return 0U;
    }

    s_dma2d_opt_saved = 1U;
    LVGL_Port_SetDma2dOptimization(flags,
                                   LVGL_PORT_DMA2D_DEFAULT_FILL_MIN_PIXELS,
                                   LVGL_PORT_DMA2D_DEFAULT_IMAGE_MIN_PIXELS);
    LVGL_Port_SetResidualProfiling(bench_mode_is_residual(mode));
    LVGL_Port_SetAnimationInvalidationBatching(bench_mode_uses_anim_inv_batch(mode));
    LVGL_Port_SetUltraAnimationEngine(bench_mode_uses_anim_ultra(mode),
                                      bench_mode_uses_anim_ultra(mode) ? LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS : 0U);
    LVGL_Port_SetAnimationFastRestart(bench_mode_uses_anim_fast_restart(mode),
                                      LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS);
    if (!LVGL_Port_SetHighRateTimers(bench_mode_uses_high_rate_timers(mode),
                                     bench_mode_high_rate_period_ms(mode))) {
        bench_restore_dma2d_policy();
        return 0U;
    }
    LVGL_Port_SetTimerDeadlineGating(bench_mode_uses_timer_gate(mode));
    LVGL_Port_SetWirePresentPipeline(bench_mode_uses_wire_pipeline(mode));
    LCD_SetFastSpiChainEnabled(bench_mode_uses_fast_spi_chain(mode));
    return 1U;
}

/**
 * @brief 恢复基准测试启动前保存的 DMA2D 策略，确保诊断不会污染生产环境默认状态。
 */
static void bench_restore_dma2d_policy(void)
{
    if (!s_dma2d_opt_saved) return;
    LVGL_Port_SetDma2dOptimization(s_saved_dma2d_opt.flags,
                                   s_saved_dma2d_opt.fill_min_pixels,
                                   s_saved_dma2d_opt.image_min_pixels);
    LVGL_Port_SetResidualProfiling(s_saved_residual_profile);
    LVGL_Port_SetAnimationInvalidationBatching(s_saved_anim_inv_batch);
    LVGL_Port_SetUltraAnimationEngine(s_saved_anim_ultra,
                                      s_saved_anim_ultra ? LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS : 0U);
    LVGL_Port_SetAnimationFastRestart(s_saved_anim_fast_restart,
                                      s_saved_anim_fast_restart ? LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS : 0U);
    (void)LVGL_Port_SetHighRateTimers(s_saved_high_rate_timers,
                                      s_saved_high_rate_timers ? s_saved_high_rate_period_ms : 0U);
    LVGL_Port_SetTimerDeadlineGating(s_saved_timer_gate);
    LVGL_Port_SetWirePresentPipeline(s_saved_wire_pipeline);
    LCD_SetFastSpiChainEnabled(s_saved_fast_spi_chain);
    s_dma2d_opt_saved = 0U;
}

/**
 * @brief 计算候选值相对完整基线的千分比变化，用于性能分析汇总。
 * @param full 用于比例计算的完整基准值。
 * @param candidate 用于比例计算的候选子项值。
 * @return 低 31 位为相对变化的千分数；最高位为 1 表示 candidate 比完整更差/更大，为 0 表示更好/更小或相等。
 */
static uint32_t bench_delta_permille(uint32_t full, uint32_t candidate)
{
    if (full == 0U) return 0U;
    if (candidate >= full) {
        /* 局部变量：`worse`：candidate 相对完整更差时的千分比幅度，最高限制在 31 位以预留符号标志位。 */
        uint64_t worse = ((uint64_t)(candidate - full) * 1000ULL) / (uint64_t)full;
        if (worse > 0x7FFFFFFFULL) worse = 0x7FFFFFFFULL;
        return 0x80000000UL | (uint32_t)worse;
    }
    return (uint32_t)(((uint64_t)(full - candidate) * 1000ULL) / (uint64_t)full);
}

/**
 * @brief 打印一个性能分析子项相对完整处理函数的耗时和占比。
 * @param name 输出日志中用于标识该统计项的名称字符串。
 * @param full_us 完整基准耗时，单位微秒。
 * @param candidate_us 候选子项耗时，单位微秒。
 */
static void profile_print_delta(const char *name, uint32_t full_us, uint32_t candidate_us)
{
    /* 局部变量：`encoded`：候选项相对完整基线的带方向千分比编码，最高位表示“更差”。 */
    uint32_t encoded = bench_delta_permille(full_us, candidate_us);
    if ((encoded & 0x80000000UL) != 0U) {
        /* 局部变量：`p`：从带方向编码中去掉最高位后得到的绝对千分比，后续按十分之一百分点格式输出。 */
        uint32_t p = encoded & 0x7FFFFFFFUL;
        BSP_Printf(" %s=+%lu.%lu%%", name,
                   (unsigned long)(p / 10U), (unsigned long)(p % 10U));
    } else {
        BSP_Printf(" %s=-%lu.%lu%%", name,
                   (unsigned long)(encoded / 10U), (unsigned long)(encoded % 10U));
    }
}

/**
 * @brief 根据性能分析阶段编号计算该阶段应该持续的采样时长。
 * @param phase 性能分析阶段编号。
 * @return 指定性能分析阶段的持续时间，单位毫秒；函数会分配余数以保证各阶段总时长等于请求总时长。
 */
static uint32_t profile_phase_duration_ms(uint8_t phase)
{
    /* 局部变量：`base`：把总性能分析时长均分后的基础阶段时长，单位毫秒；最后阶段额外吸收整数除法余数。 */
    uint32_t base = s_profile_result.requested_ms / LVGL_BENCHMARK_PROFILE_PHASES;
    if (phase + 1U == LVGL_BENCHMARK_PROFILE_PHASES)
        return s_profile_result.requested_ms - base * (LVGL_BENCHMARK_PROFILE_PHASES - 1U);
    return base;
}

/**
 * @brief 应用指定性能分析阶段的场景/优化组合并建立统计基线。
 * @param phase 性能分析阶段编号。
 * @return 1 表示该性能分析阶段的场景/优化策略与基线快照均已建立；0 表示阶段启动失败。
 */
static uint8_t profile_begin_phase(uint8_t phase)
{
    /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoStats demo;

    if (phase >= LVGL_BENCHMARK_PROFILE_PHASES || phase >= LVGL_DEMO_PROFILE_COUNT) return 0U;
    if (!LVGL_Demo_SetBenchmarkProfileVariant(phase, 1U)) return 0U;
    LVGL_Demo_GetStats(&demo);
    if (demo.object_count < LVGL_DEMO_STRESS_EXPECTED_OBJECTS ||
        demo.animation_count < LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS) {
        BSP_Printf("[LVGLPROF] ABORT phase=%u incomplete tree obj/anim=%u/%u\r\n",
                   (unsigned int)phase, (unsigned int)demo.object_count, (unsigned int)demo.animation_count);
        return 0U;
    }

    LVGL_Demo_ResetDrawProfile();
    LVGL_Port_GetStats(&s_profile_base_port);
    s_profile_base_lcd_frames = LCD_GetPresentedFrameCount();
    s_profile_phase_started_ms = HAL_GetTick();
    s_profile_phase_duration_ms = profile_phase_duration_ms(phase);
    s_profile_last_timer_calls_seen = s_profile_base_port.timer_handler_calls;
    s_profile_handler_cycles_max = 0U;
    s_profile_result.current_phase = phase;
    BSP_Printf("[LVGLPROF] PHASE %u/%u %s %lums obj/anim=%u/%u\r\n",
               (unsigned int)(phase + 1U), (unsigned int)LVGL_BENCHMARK_PROFILE_PHASES,
               LVGL_Demo_GetProfileVariantName(phase),
               (unsigned long)s_profile_phase_duration_ms,
               (unsigned int)demo.object_count, (unsigned int)demo.animation_count);
    return 1U;
}

/**
 * @brief 打印所有已完成性能分析阶段的汇总对比。
 */
static void profile_print_summary(void)
{
    /* 局部变量：`full_us`：时间量，单位微秒；用于 `profile_print_summary()` 的诊断/性能计算。 */
    uint32_t full_us;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint8_t i;

    if (s_profile_result.completed_phases == 0U || !s_profile_result.phase[0].valid) return;
    full_us = s_profile_result.phase[0].handler_avg_us;
    BSP_Printf("[LVGLPROF] SUMMARY handler delta vs full (negative=faster):");
    for (i = 1U; i < s_profile_result.completed_phases; ++i) {
        if (s_profile_result.phase[i].valid)
            profile_print_delta(LVGL_Demo_GetProfileVariantName(s_profile_result.phase[i].variant),
                                full_us, s_profile_result.phase[i].handler_avg_us);
    }
    BSP_Printf("\r\n");

    BSP_Printf("[LVGLPROF] READ: largest negative delta identifies the most expensive removed feature; "
               "sprite-rot tests SDRAM precomputed rotation frames; dma2d-flat is an instrumented diagnostic reference, not the current no-probe floor. "
               "profile FPS is diagnostic and includes draw-task event probes.\r\n");
}

/**
 * @brief 结束整组性能分析，恢复演示/移植层/LCD 生产环境状态并冻结结果。
 * @param stopped_by_user 1=用户主动停止；0=按预定时长自然结束。
 */
static void profile_finish(uint8_t stopped_by_user)
{
    if (!s_profile_result.active) return;
    s_profile_result.active = 0U;
    s_profile_result.completed = stopped_by_user ? 0U : 1U;
    BSP_Printf("[LVGLPROF] %s phases=%u/%u requested=%lums wall=%lums\r\n",
               stopped_by_user ? "STOP" : "DONE",
               (unsigned int)s_profile_result.completed_phases,
               (unsigned int)LVGL_BENCHMARK_PROFILE_PHASES,
               (unsigned long)s_profile_result.requested_ms,
               (unsigned long)(HAL_GetTick() - s_profile_started_ms));
    profile_print_summary();
    /* 退出基准测试会一次性恢复进入测试前的场景；不要先重建完整压力，避免结束时
     * 多做一次无意义的 146-对象 / 363-动画内存分配器周期重建。 */
    LVGL_Demo_SetBenchmarkMode(0U);
    bench_restore_dma2d_policy();
}

/**
 * @brief 结束当前性能分析阶段、保存差值结果并启动下一阶段；最后阶段完成时结束性能分析。
 * @return 1 表示当前阶段成功冻结并已推进到下一阶段或完成整个性能分析；0 表示状态异常导致本次收尾失败。
 */
static uint8_t profile_finish_phase_and_advance(void)
{
    /* 局部变量：`now_port`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortStats now_port;
    /* 局部变量：`draw`：本性能分析阶段结束时冻结的演示绘制-任务分类统计；用于计算每处理函数任务数和热点构成。 */
    LVGL_DemoDrawProfile draw;
    /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoStats demo;
    /* 局部变量：`out`：当前性能分析阶段对应的结果结构槽；本函数把本阶段增量统计冻结到这里，然后推进阶段。 */
    LVGL_BenchmarkProfilePhase *out;
    /* 局部变量：`elapsed`：当前性能分析/基准测试阶段已经运行的毫秒数；由 HAL Tick 无符号差值计算。 */
    uint32_t elapsed;
    /* 局部变量：`cycles_total`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint64_t cycles_total;
    /* 局部变量：`theoretical_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint64_t theoretical_cycles;
    /* 局部变量：`phase`：即将冻结结果的性能分析阶段编号；必须小于 `LVGL_BENCHMARK_PROFILE_PHASES`。 */
    uint8_t phase = s_profile_result.current_phase;

    if (phase >= LVGL_BENCHMARK_PROFILE_PHASES) return 0U;
    out = &s_profile_result.phase[phase];
    elapsed = HAL_GetTick() - s_profile_phase_started_ms;
    if (elapsed == 0U) elapsed = 1U;
    LVGL_Port_GetStats(&now_port);
    LVGL_Demo_GetDrawProfile(&draw);
    LVGL_Demo_GetStats(&demo);

    memset(out, 0, sizeof(*out));
    out->variant = phase;
    out->elapsed_ms = elapsed;
    out->presented_frames = LCD_GetPresentedFrameCount() - s_profile_base_lcd_frames;
    out->fps_x10 = (uint32_t)(((uint64_t)out->presented_frames * 10000ULL) / elapsed);
    out->handler_calls = now_port.timer_handler_calls - s_profile_base_port.timer_handler_calls;
    cycles_total = now_port.timer_handler_cycles_total - s_profile_base_port.timer_handler_cycles_total;
    if (out->handler_calls != 0U) {
        /* 局部变量：`avg_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_cycles = (uint32_t)(cycles_total / (uint64_t)out->handler_calls);
        out->handler_avg_us = bench_cycles_to_us(avg_cycles);
        out->handler_max_us = bench_cycles_to_us(s_profile_handler_cycles_max);
    }
    theoretical_cycles = ((uint64_t)SystemCoreClock * (uint64_t)elapsed) / 1000ULL;
    if (theoretical_cycles != 0ULL) {
        /* 局部变量：`busy`：本性能分析窗口内 `lv_timer_handler()` 占理论 CPU 周期的千分比，计算后夹紧到 1000。 */
        uint64_t busy = (cycles_total * 1000ULL) / theoretical_cycles;
        if (busy > 1000ULL) busy = 1000ULL;
        out->handler_busy_permille = (uint32_t)busy;
    }
    out->native_dma2d_handler_hits = now_port.native_dma2d_handler_hits - s_profile_base_port.native_dma2d_handler_hits;
    out->native_dma2d_error_hits = now_port.native_dma2d_error_hits - s_profile_base_port.native_dma2d_error_hits;
    out->native_dma2d_busy_conflicts = now_port.native_dma2d_busy_conflicts - s_profile_base_port.native_dma2d_busy_conflicts;
    out->task_total = draw.total;
    out->task_fill = draw.fill;
    out->task_fill_dma2d_eligible = draw.dma2d_fill_eligible;
    out->task_border = draw.border;
    out->task_shadow = draw.box_shadow;
    out->task_text = draw.letter + draw.label;
    out->task_layer = draw.layer;
    out->task_image = draw.image;
    out->task_other = draw.line_arc_triangle + draw.other;
    out->valid = (uint8_t)((out->presented_frames != 0U) &&
                           (out->handler_calls != 0U) &&
                           (out->task_total != 0U) &&
                           (out->native_dma2d_handler_hits != 0U) &&
                           (out->native_dma2d_error_hits == 0U) &&
                           (out->native_dma2d_busy_conflicts == 0U) &&
                           (demo.object_count >= LVGL_DEMO_STRESS_EXPECTED_OBJECTS) &&
                           (demo.animation_count >= LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS));

    ++s_profile_result.completed_phases;
    BSP_Printf("[LVGLPROF] RESULT %s fps=%lu.%lu handler=%luus max=%luus cpu=%lu.%lu%% native=%lu err/busy=%lu/%lu\r\n",
               LVGL_Demo_GetProfileVariantName(phase),
               (unsigned long)(out->fps_x10 / 10U), (unsigned long)(out->fps_x10 % 10U),
               (unsigned long)out->handler_avg_us, (unsigned long)out->handler_max_us,
               (unsigned long)(out->handler_busy_permille / 10U), (unsigned long)(out->handler_busy_permille % 10U),
               (unsigned long)out->native_dma2d_handler_hits,
               (unsigned long)out->native_dma2d_error_hits,
               (unsigned long)out->native_dma2d_busy_conflicts);
    if (!out->valid) {
        BSP_Printf("[LVGLPROF] INVALID %s frames=%lu calls=%lu tasks=%lu obj/anim=%u/%u\r\n",
                   LVGL_Demo_GetProfileVariantName(phase),
                   (unsigned long)out->presented_frames,
                   (unsigned long)out->handler_calls,
                   (unsigned long)out->task_total,
                   (unsigned int)demo.object_count,
                   (unsigned int)demo.animation_count);
    }
    {
        /* 局部变量：`tasks_per_handler_x10`：平均每次 `lv_timer_handler()` 处理的绘制任务数量乘 10 的定点表示。 */
        uint32_t tasks_per_handler_x10 = 0U;
        /* 局部变量：`eligible_fill_pct_x10`：满足 DMA2D 填充条件的任务占比乘 10 的百分数表示。 */
        uint32_t eligible_fill_pct_x10 = 0U;
        if (out->handler_calls != 0U)
            tasks_per_handler_x10 = (uint32_t)(((uint64_t)out->task_total * 10ULL) / out->handler_calls);
        if (out->task_fill != 0U)
            eligible_fill_pct_x10 = (uint32_t)(((uint64_t)out->task_fill_dma2d_eligible * 1000ULL) / out->task_fill);
        BSP_Printf("[LVGLPROF] TASK %s total=%lu task/handler=%lu.%lu fill=%lu eligibleFill=%lu(%lu.%lu%%) border=%lu shadow=%lu text=%lu image=%lu layer=%lu other=%lu\r\n",
                   LVGL_Demo_GetProfileVariantName(phase),
                   (unsigned long)out->task_total,
                   (unsigned long)(tasks_per_handler_x10 / 10U),
                   (unsigned long)(tasks_per_handler_x10 % 10U),
                   (unsigned long)out->task_fill,
                   (unsigned long)out->task_fill_dma2d_eligible,
                   (unsigned long)(eligible_fill_pct_x10 / 10U),
                   (unsigned long)(eligible_fill_pct_x10 % 10U),
                   (unsigned long)out->task_border,
                   (unsigned long)out->task_shadow,
                   (unsigned long)out->task_text,
                   (unsigned long)out->task_image,
                   (unsigned long)out->task_layer,
                   (unsigned long)out->task_other);
    }

    if (!out->valid) {
        BSP_Printf("[LVGLPROF] ABORT invalid phase %s; keep normal benchmark as the trusted baseline\r\n",
                   LVGL_Demo_GetProfileVariantName(phase));
        profile_finish(1U);
        return 0U;
    }

    if (phase + 1U >= LVGL_BENCHMARK_PROFILE_PHASES) {
        profile_finish(0U);
        return 0U;
    }
    if (!profile_begin_phase((uint8_t)(phase + 1U))) {
        BSP_Printf("[LVGLPROF] ABORT unable to build phase %u/%u (%s)\r\n",
                   (unsigned int)(phase + 2U), (unsigned int)LVGL_BENCHMARK_PROFILE_PHASES,
                   LVGL_Demo_GetProfileVariantName((uint8_t)(phase + 1U)));
        profile_finish(1U);
        return 0U;
    }
    return 1U;
}

/**
 * @brief 刷新基准测试期间观察到的 LVGL 堆最低空闲水位。
 */
static void bench_update_heap_min(void)
{
    /* 局部变量：`mem`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortMemoryInfo mem;
    LVGL_Port_GetMemoryInfo(&mem);
    if (s_result.heap_free_min == 0U || mem.free_size < s_result.heap_free_min)
        s_result.heap_free_min = mem.free_size;
}

/**
 * @brief 按固定时间窗采样真实已呈现帧增量并更新最小/最大 FPS。
 * @param now 本轮读取的毫秒 Tick 快照。
 */
static void bench_sample_fps(uint32_t now)
{
    /* 局部变量：`elapsed`：本次 FPS 采样窗口实际持续毫秒数；达到最小窗口后才读取已呈现-帧增量。 */
    uint32_t elapsed = now - s_last_fps_sample_ms;
    /* 局部变量：`frames`：本次采样读取到的 LCD 累计“已真正呈现”帧数；与上一基线相减得到窗口帧增量。 */
    uint32_t frames;
    /* 局部变量：`delta`：当前值相对基准的差值/增量，采用所在模块约定的单位。 */
    uint32_t delta;
    /* 局部变量：`fps_x10`：当前采样窗口的帧率乘 10 整数表示，用于避免浮点格式化。 */
    uint32_t fps_x10;

    if (elapsed < LVGL_BENCHMARK_FPS_SAMPLE_MS) return;
    frames = LCD_GetPresentedFrameCount();
    delta = frames - s_last_fps_sample_frames;
    fps_x10 = (uint32_t)(((uint64_t)delta * 10000ULL) / (uint64_t)elapsed);
    if (s_result.fps_samples == 0U || fps_x10 < s_result.fps_min_x10) s_result.fps_min_x10 = fps_x10;
    if (s_result.fps_samples == 0U || fps_x10 > s_result.fps_max_x10) s_result.fps_max_x10 = fps_x10;
    ++s_result.fps_samples;
    s_last_fps_sample_ms = now;
    s_last_fps_sample_frames = frames;
}

/**
 * @brief 结束普通基准测试，计算最终统计、恢复临时策略并输出门禁结果。
 * @param stopped_by_user 1=用户主动停止；0=按预定时长自然结束。
 */
static void bench_finalize(uint8_t stopped_by_user)
{
    /* 局部变量：`now_port`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortStats now_port;
    /* 局部变量：`mem`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortMemoryInfo mem;
    /* 局部变量：`current_opt`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortDma2dOptimization current_opt;
    /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoStats demo;
    /* 局部变量：`anim_profile`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoAnimProfile anim_profile;
    /* 局部变量：`fast_churn`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoFastChurnStats fast_churn;
    /* 局部变量：`now_fast_spi`：当前 SPI 配置/状态读回临时值，用于运行时合同核对。 */
    LCD_FastSpiStats now_fast_spi;
    /* 局部变量：`now_spi_bus`：当前 SPI 配置/状态读回临时值，用于运行时合同核对。 */
    LCD_SpiBusStats now_spi_bus;
    /* 局部变量：`elapsed`：当前性能分析/基准测试阶段已经运行的毫秒数；由 HAL Tick 无符号差值计算。 */
    uint32_t elapsed;
    /* 局部变量：`theoretical_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint64_t theoretical_cycles;
    /* 局部变量：`dma2d_cycles_total`：当前基准测试窗口内 DMA2D bridge 累计消耗的 DWT 周期数；由处理器内/外两类 bridge 周期相加得到。 */
    uint64_t dma2d_cycles_total;
    /* 局部变量：`dma2d_bridge_in_handler_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint64_t dma2d_bridge_in_handler_cycles;
    /* 局部变量：`dma2d_bridge_outside_handler_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint64_t dma2d_bridge_outside_handler_cycles;

    if (!s_result.active) return;

    elapsed = HAL_GetTick() - s_started_ms;
    if (elapsed == 0U) elapsed = 1U;

    LVGL_Port_GetStats(&now_port);
    LCD_GetFastSpiStats(&now_fast_spi);
    LCD_GetSpiBusStats(&now_spi_bus);
    LVGL_Port_GetMemoryInfo(&mem);
    LVGL_Port_GetDma2dOptimization(&current_opt);
    LVGL_Demo_GetStats(&demo);
    memset(&anim_profile, 0, sizeof(anim_profile));
    memset(&fast_churn, 0, sizeof(fast_churn));
    LVGL_Demo_GetAnimProfile(&anim_profile);
    LVGL_Demo_GetFastChurnStats(&fast_churn);

    s_result.elapsed_ms = elapsed;
    s_result.presented_frames = LCD_GetPresentedFrameCount() - s_base_lcd_frames;
    s_result.fps_x10 = (uint32_t)(((uint64_t)s_result.presented_frames * 10000ULL) / elapsed);
    s_result.timer_calls = now_port.timer_handler_calls - s_base_port.timer_handler_calls;
    /* 移植层直接累计每次处理函数的 DWT 周期；这里做窗口差值，不再用“最后一次耗时 × 调用增量”估算。 */
    s_handler_cycles_total = now_port.timer_handler_cycles_total - s_base_port.timer_handler_cycles_total;
    s_result.native_dma2d_handler_hits = now_port.native_dma2d_handler_hits - s_base_port.native_dma2d_handler_hits;
    s_result.native_dma2d_error_hits = now_port.native_dma2d_error_hits - s_base_port.native_dma2d_error_hits;
    s_result.native_dma2d_busy_conflicts = now_port.native_dma2d_busy_conflicts - s_base_port.native_dma2d_busy_conflicts;
    s_result.native_dma2d_tasks_eligible = now_port.native_dma2d_tasks_eligible - s_base_port.native_dma2d_tasks_eligible;
    s_result.native_dma2d_threshold_reject_fill = now_port.native_dma2d_threshold_reject_fill - s_base_port.native_dma2d_threshold_reject_fill;
    s_result.native_dma2d_threshold_reject_image = now_port.native_dma2d_threshold_reject_image - s_base_port.native_dma2d_threshold_reject_image;
    s_result.native_dma2d_threshold_reject_pixels = now_port.native_dma2d_threshold_reject_pixels - s_base_port.native_dma2d_threshold_reject_pixels;
    s_result.native_dma2d_transfers = now_port.native_dma2d_transfers - s_base_port.native_dma2d_transfers;
    s_result.native_dma2d_transfer_pixels = now_port.native_dma2d_transfer_pixels - s_base_port.native_dma2d_transfer_pixels;
    s_result.native_dma2d_transfer_r2m = now_port.native_dma2d_transfer_r2m - s_base_port.native_dma2d_transfer_r2m;
    s_result.native_dma2d_transfer_pfc = now_port.native_dma2d_transfer_pfc - s_base_port.native_dma2d_transfer_pfc;
    s_result.native_dma2d_transfer_blend = now_port.native_dma2d_transfer_blend - s_base_port.native_dma2d_transfer_blend;
    s_result.native_dma2d_clean_calls = now_port.native_dma2d_clean_calls - s_base_port.native_dma2d_clean_calls;
    s_result.native_dma2d_clean_scan_bytes = now_port.native_dma2d_clean_scan_bytes - s_base_port.native_dma2d_clean_scan_bytes;
    s_result.native_dma2d_clean_skipped_wt = now_port.native_dma2d_clean_skipped_wt - s_base_port.native_dma2d_clean_skipped_wt;
    s_result.native_dma2d_clean_skipped_immutable = now_port.native_dma2d_clean_skipped_immutable - s_base_port.native_dma2d_clean_skipped_immutable;
    s_result.native_dma2d_clean_skipped_bytes = now_port.native_dma2d_clean_skipped_bytes - s_base_port.native_dma2d_clean_skipped_bytes;
    s_result.native_dma2d_clean_forwarded = now_port.native_dma2d_clean_forwarded - s_base_port.native_dma2d_clean_forwarded;
    if (s_result.native_dma2d_clean_forwarded != 0U) {
        /* 局部变量：`clean_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t clean_cycles = now_port.native_dma2d_clean_forwarded_cycles - s_base_port.native_dma2d_clean_forwarded_cycles;
        /* 局部变量：`avg_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_cycles = (uint32_t)(clean_cycles / (uint64_t)s_result.native_dma2d_clean_forwarded);
        s_result.native_dma2d_clean_forwarded_avg_us = bench_cycles_to_us(avg_cycles);
    }
    s_result.sw_profile_dispatch_calls = now_port.sw_profile_dispatch_calls - s_base_port.sw_profile_dispatch_calls;
    s_result.sw_profile_dispatch_us = bench_cycles64_to_us(now_port.sw_profile_dispatch_cycles - s_base_port.sw_profile_dispatch_cycles);
    s_result.sw_profile_tasks = now_port.sw_profile_tasks - s_base_port.sw_profile_tasks;
    s_result.sw_profile_total_us = bench_cycles64_to_us(now_port.sw_profile_cycles_total - s_base_port.sw_profile_cycles_total);
    s_result.sw_profile_peek_us = bench_cycles64_to_us(now_port.sw_profile_peek_cycles - s_base_port.sw_profile_peek_cycles);
    s_result.sw_profile_fill_round_tasks = now_port.sw_profile_fill_round_tasks - s_base_port.sw_profile_fill_round_tasks;
    s_result.sw_profile_fill_round_us = bench_cycles64_to_us(now_port.sw_profile_fill_round_cycles - s_base_port.sw_profile_fill_round_cycles);
    s_result.sw_profile_fill_other_tasks = now_port.sw_profile_fill_other_tasks - s_base_port.sw_profile_fill_other_tasks;
    s_result.sw_profile_fill_other_us = bench_cycles64_to_us(now_port.sw_profile_fill_other_cycles - s_base_port.sw_profile_fill_other_cycles);
    s_result.sw_profile_border_tasks = now_port.sw_profile_border_tasks - s_base_port.sw_profile_border_tasks;
    s_result.sw_profile_border_us = bench_cycles64_to_us(now_port.sw_profile_border_cycles - s_base_port.sw_profile_border_cycles);
    s_result.sw_profile_shadow_tasks = now_port.sw_profile_shadow_tasks - s_base_port.sw_profile_shadow_tasks;
    s_result.sw_profile_shadow_us = bench_cycles64_to_us(now_port.sw_profile_shadow_cycles - s_base_port.sw_profile_shadow_cycles);
    s_result.sw_profile_text_tasks = now_port.sw_profile_text_tasks - s_base_port.sw_profile_text_tasks;
    s_result.sw_profile_text_us = bench_cycles64_to_us(now_port.sw_profile_text_cycles - s_base_port.sw_profile_text_cycles);
    s_result.sw_profile_image_tasks = now_port.sw_profile_image_tasks - s_base_port.sw_profile_image_tasks;
    s_result.sw_profile_image_us = bench_cycles64_to_us(now_port.sw_profile_image_cycles - s_base_port.sw_profile_image_cycles);
    s_result.sw_profile_layer_tasks = now_port.sw_profile_layer_tasks - s_base_port.sw_profile_layer_tasks;
    s_result.sw_profile_layer_us = bench_cycles64_to_us(now_port.sw_profile_layer_cycles - s_base_port.sw_profile_layer_cycles);
    s_result.sw_profile_other_tasks = now_port.sw_profile_other_tasks - s_base_port.sw_profile_other_tasks;
    s_result.sw_profile_other_us = bench_cycles64_to_us(now_port.sw_profile_other_cycles - s_base_port.sw_profile_other_cycles);

    s_result.dma2d_profile_completed = now_port.dma2d_profile_completed - s_base_port.dma2d_profile_completed;
    s_result.dma2d_profile_busy_polls = now_port.dma2d_profile_busy_polls - s_base_port.dma2d_profile_busy_polls;
    s_result.dma2d_profile_dispatch_us = bench_cycles64_to_us(now_port.dma2d_profile_dispatch_cycles - s_base_port.dma2d_profile_dispatch_cycles);
    s_result.dma2d_profile_setup_us = bench_cycles64_to_us(now_port.dma2d_profile_setup_cycles - s_base_port.dma2d_profile_setup_cycles);
    s_result.dma2d_profile_fill_setup_us = bench_cycles64_to_us(now_port.dma2d_profile_fill_setup_cycles - s_base_port.dma2d_profile_fill_setup_cycles);
    s_result.dma2d_profile_image_setup_us = bench_cycles64_to_us(now_port.dma2d_profile_image_setup_cycles - s_base_port.dma2d_profile_image_setup_cycles);
    s_result.dma2d_profile_invalidate_us = bench_cycles64_to_us(now_port.dma2d_profile_invalidate_cycles - s_base_port.dma2d_profile_invalidate_cycles);
    s_result.dma2d_profile_setup_max_us = bench_cycles_to_us(now_port.dma2d_profile_setup_cycles_max);
    s_result.dma2d_profile_invalidate_max_us = bench_cycles_to_us(now_port.dma2d_profile_invalidate_cycles_max);
    if (s_result.dma2d_profile_completed != 0U) {
        /* 局部变量：`span_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t span_cycles = now_port.dma2d_profile_active_span_cycles - s_base_port.dma2d_profile_active_span_cycles;
        /* 局部变量：`avg_span_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_span_cycles = (uint32_t)(span_cycles / (uint64_t)s_result.dma2d_profile_completed);
        s_result.dma2d_profile_active_avg_us = bench_cycles_to_us(avg_span_cycles);
        s_result.dma2d_profile_active_max_us = bench_cycles_to_us(now_port.dma2d_profile_active_span_cycles_max);
    }

    s_result.anim_timer_calls = now_port.anim_timer_profile_calls - s_base_port.anim_timer_profile_calls;
    s_result.anim_timer_us = bench_cycles64_to_us(now_port.anim_timer_profile_cycles - s_base_port.anim_timer_profile_cycles);
    s_result.anim_timer_max_us = bench_cycles_to_us(now_port.anim_timer_profile_cycles_max);
    s_result.refr_timer_calls = now_port.refr_timer_profile_calls - s_base_port.refr_timer_profile_calls;
    s_result.refr_timer_us = bench_cycles64_to_us(now_port.refr_timer_profile_cycles - s_base_port.refr_timer_profile_cycles);
    s_result.refr_timer_max_us = bench_cycles_to_us(now_port.refr_timer_profile_cycles_max);
    s_result.anim_invalidation_batch_calls = now_port.anim_invalidation_batch_calls - s_base_port.anim_invalidation_batch_calls;
    s_result.anim_invalidation_batch_full_invalidates = now_port.anim_invalidation_batch_full_invalidates - s_base_port.anim_invalidation_batch_full_invalidates;
    s_result.anim_invalidation_batch_fallbacks = now_port.anim_invalidation_batch_fallbacks - s_base_port.anim_invalidation_batch_fallbacks;

    s_result.batch_compose_calls = now_port.batch_compose_calls - s_base_port.batch_compose_calls;
    s_result.batch_compose_clear_transfers = now_port.batch_compose_clear_transfers - s_base_port.batch_compose_clear_transfers;
    s_result.batch_compose_blend_transfers = now_port.batch_compose_blend_transfers - s_base_port.batch_compose_blend_transfers;
    s_result.batch_compose_pixels = now_port.batch_compose_pixels - s_base_port.batch_compose_pixels;
    s_result.batch_compose_errors = now_port.batch_compose_errors - s_base_port.batch_compose_errors;
    s_result.batch_compose_total_us = bench_cycles64_to_us(now_port.batch_compose_cycles_total - s_base_port.batch_compose_cycles_total);
    s_result.batch_compose_wait_us = bench_cycles64_to_us(now_port.batch_compose_wait_cycles_total - s_base_port.batch_compose_wait_cycles_total);
    s_result.batch_compose_max_us = bench_cycles_to_us(now_port.batch_compose_cycles_max);
    if (s_result.batch_compose_calls != 0U) {
        s_result.batch_compose_avg_us = s_result.batch_compose_total_us / s_result.batch_compose_calls;
        s_result.batch_compose_wait_avg_us = s_result.batch_compose_wait_us / s_result.batch_compose_calls;
    }

    s_result.direct_rgb565_marker_tasks = now_port.direct_rgb565_marker_tasks - s_base_port.direct_rgb565_marker_tasks;
    s_result.direct_rgb565_blend_transfers = now_port.direct_rgb565_blend_transfers - s_base_port.direct_rgb565_blend_transfers;
    s_result.direct_rgb565_pixels = now_port.direct_rgb565_pixels - s_base_port.direct_rgb565_pixels;
    s_result.direct_rgb565_errors = now_port.direct_rgb565_errors - s_base_port.direct_rgb565_errors;
    s_result.direct_rgb565_total_us = bench_cycles64_to_us(now_port.direct_rgb565_cycles_total - s_base_port.direct_rgb565_cycles_total);
    s_result.direct_rgb565_wait_us = bench_cycles64_to_us(now_port.direct_rgb565_wait_cycles_total - s_base_port.direct_rgb565_wait_cycles_total);
    s_result.direct_rgb565_invalidate_us = bench_cycles64_to_us(now_port.direct_rgb565_invalidate_cycles_total - s_base_port.direct_rgb565_invalidate_cycles_total);
    s_result.direct_rgb565_max_us = bench_cycles_to_us(now_port.direct_rgb565_cycles_max);
    if (s_result.direct_rgb565_marker_tasks != 0U) {
        s_result.direct_rgb565_avg_us = s_result.direct_rgb565_total_us / s_result.direct_rgb565_marker_tasks;
        s_result.direct_rgb565_wait_avg_us = s_result.direct_rgb565_wait_us / s_result.direct_rgb565_marker_tasks;
    }
    s_result.anim_fast_restart_passes = now_port.anim_fast_restart_passes - s_base_port.anim_fast_restart_passes;
    s_result.anim_fast_restart_armed = now_port.anim_fast_restart_armed - s_base_port.anim_fast_restart_armed;
    s_result.anim_fast_restart_fallbacks = now_port.anim_fast_restart_fallbacks - s_base_port.anim_fast_restart_fallbacks;
    s_result.anim_fast_restart_seen = now_port.anim_fast_restart_seen - s_base_port.anim_fast_restart_seen;
    s_result.anim_ultra_ticks = now_port.anim_ultra_ticks - s_base_port.anim_ultra_ticks;
    s_result.anim_ultra_revalidations = now_port.anim_ultra_revalidations - s_base_port.anim_ultra_revalidations;
    s_result.anim_ultra_fallbacks = now_port.anim_ultra_fallbacks - s_base_port.anim_ultra_fallbacks;
    s_result.anim_ultra_seen = now_port.anim_ultra_seen - s_base_port.anim_ultra_seen;
    s_result.wire_pipeline_accept_busy = now_port.wire_pipeline_accept_busy - s_base_port.wire_pipeline_accept_busy;
    s_result.wire_pipeline_accept_idle = now_port.wire_pipeline_accept_idle - s_base_port.wire_pipeline_accept_idle;
    s_result.wire_pipeline_deferred = now_port.wire_pipeline_deferred - s_base_port.wire_pipeline_deferred;
    s_result.wire_pipeline_queued_starts = now_port.wire_pipeline_queued_starts - s_base_port.wire_pipeline_queued_starts;
    s_result.wire_pipeline_queue_full = now_port.wire_pipeline_queue_full - s_base_port.wire_pipeline_queue_full;
    s_result.wire_pipeline_drops = now_port.wire_pipeline_drops - s_base_port.wire_pipeline_drops;
    s_result.fast_spi_phase_chains = now_fast_spi.phase_chains - s_base_fast_spi.phase_chains;
    s_result.fast_spi_frames_completed = now_fast_spi.frames_completed - s_base_fast_spi.frames_completed;
    s_result.fast_spi_queued_handoffs = now_fast_spi.queued_handoffs - s_base_fast_spi.queued_handoffs;
    s_result.fast_spi_errors = now_fast_spi.errors - s_base_fast_spi.errors;
    s_result.fast_spi_command_phases = now_fast_spi.command_phases_completed - s_base_fast_spi.command_phases_completed;
    s_result.fast_spi_pixel_chunks = now_fast_spi.pixel_chunks_completed - s_base_fast_spi.pixel_chunks_completed;
    if (s_result.fast_spi_frames_completed != 0U) {
        /* 局部变量：`frame_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t frame_cycles = now_fast_spi.frame_cycles_total - s_base_fast_spi.frame_cycles_total;
        /* 局部变量：`command_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t command_cycles = now_fast_spi.command_cycles_total - s_base_fast_spi.command_cycles_total;
        /* 局部变量：`pixel_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t pixel_cycles = now_fast_spi.pixel_cycles_total - s_base_fast_spi.pixel_cycles_total;
        /* 局部变量：`accounted_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t accounted_cycles = command_cycles + pixel_cycles;
        /* 局部变量：`gap_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t gap_cycles = (frame_cycles > accounted_cycles) ? (frame_cycles - accounted_cycles) : 0ULL;
        /* 局部变量：`avg_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_cycles = (uint32_t)(frame_cycles / (uint64_t)s_result.fast_spi_frames_completed);
        s_result.fast_spi_frame_avg_us = bench_cycles_to_us(avg_cycles);
        s_result.fast_spi_frame_max_us = bench_cycles_to_us(now_fast_spi.frame_cycles_max);
        s_result.fast_spi_command_avg_us = bench_cycles_to_us((uint32_t)(command_cycles / (uint64_t)s_result.fast_spi_frames_completed));
        s_result.fast_spi_pixel_avg_us = bench_cycles_to_us((uint32_t)(pixel_cycles / (uint64_t)s_result.fast_spi_frames_completed));
        s_result.fast_spi_chain_gap_avg_us = bench_cycles_to_us((uint32_t)(gap_cycles / (uint64_t)s_result.fast_spi_frames_completed));
        if (s_result.fast_spi_pixel_avg_us != 0U) {
            s_result.fast_spi_pixel_effective_kbps = (uint32_t)((((uint64_t)LCD_PIXELS * 2ULL * 8ULL) * 1000ULL) /
                                                                 (uint64_t)s_result.fast_spi_pixel_avg_us);
        }
    }
    s_result.spi_kernel_hz = now_spi_bus.kernel_hz;
    s_result.spi_baud_hz = now_spi_bus.baud_hz;
    if (s_result.spi_baud_hz != 0U) {
        s_result.spi_wire_ideal_us = (uint32_t)(((uint64_t)LCD_WIDTH * (uint64_t)LCD_HEIGHT * 16ULL * 1000000ULL +
                                                  (uint64_t)s_result.spi_baud_hz - 1ULL) /
                                                 (uint64_t)s_result.spi_baud_hz);
    }
    s_result.spi_fifo_threshold_data = now_spi_bus.spi_fifo_threshold_data;
    s_result.spi_dma_mem_data_bytes = now_spi_bus.dma_mem_data_bytes;
    s_result.spi_dma_periph_data_bytes = now_spi_bus.dma_periph_data_bytes;
    s_result.spi_dma_packing_factor = now_spi_bus.dma_packing_factor;
    s_result.spi_dma_fifo_enabled = now_spi_bus.dma_fifo_enabled;
    s_result.spi_dma_fifo_threshold = now_spi_bus.dma_fifo_threshold;
    s_result.spi_dma_mem_burst = now_spi_bus.dma_mem_burst;
    s_result.spi_dma_periph_burst = now_spi_bus.dma_periph_burst;
    s_result.spi_hal_errors = now_spi_bus.hal_error_count - s_base_spi_bus.hal_error_count;
    s_result.spi_hal_error_last = now_spi_bus.hal_error_last;
    s_result.spi_dma_errors = now_spi_bus.dma_error_count - s_base_spi_bus.dma_error_count;
    s_result.spi_dma_error_last = now_spi_bus.dma_error_last;
    s_result.timer_gate_skips = now_port.timer_gate_skips - s_base_port.timer_gate_skips;
    s_result.timer_gate_runs = now_port.timer_gate_runs - s_base_port.timer_gate_runs;
    s_result.timer_gate_last_wait_ms = now_port.timer_gate_last_wait_ms;

    if (bench_mode_is_residual((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        /* 局部变量：`exec_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t exec_cycles = 0ULL;
        /* 局部变量：`path_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint64_t path_cycles = 0ULL;

        s_result.anim_tile_size_live_calls = anim_profile.tile_size_live_calls;
        s_result.anim_tile_size_live_us = bench_cycles64_to_us(anim_profile.tile_size_live_cycles);
        s_result.anim_tile_size_sprite_calls = anim_profile.tile_size_sprite_calls;
        s_result.anim_tile_size_sprite_us = bench_cycles64_to_us(anim_profile.tile_size_sprite_cycles);
        s_result.anim_tile_opa_live_calls = anim_profile.tile_opa_live_calls;
        s_result.anim_tile_opa_live_us = bench_cycles64_to_us(anim_profile.tile_opa_live_cycles);
        s_result.anim_tile_opa_sprite_calls = anim_profile.tile_opa_sprite_calls;
        s_result.anim_tile_opa_sprite_us = bench_cycles64_to_us(anim_profile.tile_opa_sprite_cycles);
        s_result.anim_tile_x_calls = anim_profile.tile_x_calls;
        s_result.anim_tile_x_us = bench_cycles64_to_us(anim_profile.tile_x_cycles);
        s_result.anim_sprite_rotation_calls = anim_profile.sprite_rotation_calls;
        s_result.anim_sprite_rotation_us = bench_cycles64_to_us(anim_profile.sprite_rotation_cycles);
        s_result.anim_label_x_calls = anim_profile.label_x_calls;
        s_result.anim_label_x_us = bench_cycles64_to_us(anim_profile.label_x_cycles);
        s_result.anim_label_opa_calls = anim_profile.label_opa_calls;
        s_result.anim_label_opa_us = bench_cycles64_to_us(anim_profile.label_opa_cycles);

        exec_cycles = anim_profile.tile_size_live_cycles + anim_profile.tile_size_sprite_cycles +
                      anim_profile.tile_opa_live_cycles + anim_profile.tile_opa_sprite_cycles +
                      anim_profile.tile_x_cycles + anim_profile.sprite_rotation_cycles +
                      anim_profile.label_x_cycles + anim_profile.label_opa_cycles;
        s_result.anim_exec_calls = anim_profile.tile_size_live_calls + anim_profile.tile_size_sprite_calls +
                                   anim_profile.tile_opa_live_calls + anim_profile.tile_opa_sprite_calls +
                                   anim_profile.tile_x_calls + anim_profile.sprite_rotation_calls +
                                   anim_profile.label_x_calls + anim_profile.label_opa_calls;
        s_result.anim_exec_total_us = bench_cycles64_to_us(exec_cycles);

        s_result.anim_path_ease_calls = anim_profile.path_ease_calls;
        s_result.anim_path_ease_us = bench_cycles64_to_us(anim_profile.path_ease_cycles);
        s_result.anim_path_bounce_calls = anim_profile.path_bounce_calls;
        s_result.anim_path_bounce_us = bench_cycles64_to_us(anim_profile.path_bounce_cycles);
        s_result.anim_path_linear_calls = anim_profile.path_linear_calls;
        s_result.anim_path_linear_us = bench_cycles64_to_us(anim_profile.path_linear_cycles);
        path_cycles = anim_profile.path_ease_cycles + anim_profile.path_bounce_cycles + anim_profile.path_linear_cycles;
        s_result.anim_path_calls = anim_profile.path_ease_calls + anim_profile.path_bounce_calls + anim_profile.path_linear_calls;
        s_result.anim_path_total_us = bench_cycles64_to_us(path_cycles);

        {
            uint64_t anim_children = (uint64_t)s_result.anim_exec_total_us +
                                     (uint64_t)s_result.anim_path_total_us +
                                     (uint64_t)s_result.batch_compose_total_us;
            if ((uint64_t)s_result.anim_timer_us > anim_children)
                s_result.anim_engine_other_us = (uint32_t)((uint64_t)s_result.anim_timer_us - anim_children);
        }
    }

    s_result.dma2d_bridge_calls = now_port.dma2d_bridge_calls - s_base_port.dma2d_bridge_calls;
    dma2d_cycles_total = now_port.dma2d_bridge_cycles_total - s_base_port.dma2d_bridge_cycles_total;
    dma2d_bridge_in_handler_cycles = now_port.dma2d_bridge_cycles_in_handler_total -
                                     s_base_port.dma2d_bridge_cycles_in_handler_total;
    dma2d_bridge_outside_handler_cycles = now_port.dma2d_bridge_cycles_outside_handler_total -
                                          s_base_port.dma2d_bridge_cycles_outside_handler_total;
    s_result.dma2d_bridge_in_handler_us = bench_cycles64_to_us(dma2d_bridge_in_handler_cycles);
    s_result.dma2d_bridge_outside_handler_us = bench_cycles64_to_us(dma2d_bridge_outside_handler_cycles);
    s_result.flush_requests = now_port.flush_requests - s_base_port.flush_requests;
    s_result.flush_submitted = now_port.flush_submitted - s_base_port.flush_submitted;
    s_result.flush_completed = now_port.flush_completed - s_base_port.flush_completed;
    s_result.flush_deferred = now_port.flush_deferred - s_base_port.flush_deferred;
    s_result.flush_errors = now_port.flush_errors - s_base_port.flush_errors;
    s_result.lcd_errors = LCD_GetErrorCount() - s_base_lcd_errors;
    s_result.heap_free_after = mem.free_size;
    s_result.heap_big_after = mem.free_biggest_size;
    s_result.stress_rebuilds = demo.stress_rebuilds - s_base_stress_rebuilds;
    s_result.churn_fast_rebuilds = fast_churn.rebuild_calls;
    s_result.churn_fast_bulk_deletes = fast_churn.bulk_anim_delete_calls;
    s_result.churn_fast_scanless_starts = fast_churn.scanless_anim_starts;
    s_result.churn_fast_invalidation_batches = fast_churn.invalidation_batches;
    s_result.churn_fast_fallbacks = fast_churn.fallbacks;
    if (fast_churn.bulk_anim_delete_calls != 0U) {
        s_result.churn_fast_bulk_delete_avg_us = bench_cycles_to_us(
            (uint32_t)(fast_churn.bulk_delete_cycles_total / (uint64_t)fast_churn.bulk_anim_delete_calls));
    }
    if (fast_churn.rebuild_calls != 0U) {
        s_result.churn_fast_obj_clean_avg_us = bench_cycles_to_us(
            (uint32_t)(fast_churn.obj_clean_cycles_total / (uint64_t)fast_churn.rebuild_calls));
        s_result.churn_fast_scene_build_avg_us = bench_cycles_to_us(
            (uint32_t)(fast_churn.scene_build_cycles_total / (uint64_t)fast_churn.rebuild_calls));
    }
    s_result.churn_fast_bulk_delete_max_us = bench_cycles_to_us(fast_churn.bulk_delete_cycles_max);
    s_result.churn_fast_obj_clean_max_us = bench_cycles_to_us(fast_churn.obj_clean_cycles_max);
    s_result.churn_fast_scene_build_max_us = bench_cycles_to_us(fast_churn.scene_build_cycles_max);
    if (demo.object_count < s_result.stress_objects_min) s_result.stress_objects_min = demo.object_count;
    if (demo.animation_count < s_result.stress_anims_min) s_result.stress_anims_min = demo.animation_count;

    if (s_result.timer_calls != 0U) {
        /* 局部变量：`avg_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_cycles = (uint32_t)(s_handler_cycles_total / (uint64_t)s_result.timer_calls);
        /* 局部变量：`accounted_us`：时间量，单位微秒；用于 `bench_finalize()` 的诊断/性能计算。 */
        uint64_t accounted_us;
        /* 局部变量：`bridge_in_handler_us`：时间量，单位微秒；用于 `bench_finalize()` 的诊断/性能计算。 */
        uint32_t bridge_in_handler_us = s_result.dma2d_bridge_in_handler_us;
        s_result.handler_avg_us = bench_cycles_to_us(avg_cycles);
        s_result.handler_max_us = bench_cycles_to_us(s_handler_cycles_max_window);
        s_result.handler_total_us = bench_cycles64_to_us(s_handler_cycles_total);
        accounted_us = (uint64_t)s_result.sw_profile_dispatch_us + (uint64_t)s_result.sw_profile_peek_us +
                       (uint64_t)s_result.dma2d_profile_dispatch_us + (uint64_t)bridge_in_handler_us +
                       (uint64_t)s_result.batch_compose_total_us;
        if ((uint64_t)s_result.handler_total_us > accounted_us)
            s_result.residual_unattributed_us = (uint32_t)((uint64_t)s_result.handler_total_us - accounted_us);

        /* 阶段-7/8 的层级关系：动画定时器与显示刷新定时器都是 `lv_timer_handler()` 的顶层同级子项。
         * SW/DMA2D/桥接计量则嵌套在刷新内部，因此它们只从 `refresh_other` 中扣除，绝不能再次从处理函数总时间中重复扣除。 */
        {
            /* 局部变量：`top_level`：动画定时器与刷新定时器顶层 CPU 时间之和，单位微秒。 */
            uint64_t top_level = (uint64_t)s_result.anim_timer_us + (uint64_t)s_result.refr_timer_us;
            uint64_t refresh_nested = (uint64_t)s_result.sw_profile_dispatch_us +
                                      (uint64_t)s_result.sw_profile_peek_us +
                                      (uint64_t)s_result.dma2d_profile_dispatch_us +
                                      (uint64_t)bridge_in_handler_us;
            if ((uint64_t)s_result.handler_total_us > top_level)
                s_result.timer_core_other_us = (uint32_t)((uint64_t)s_result.handler_total_us - top_level);
            if ((uint64_t)s_result.refr_timer_us > refresh_nested)
                s_result.refresh_other_us = (uint32_t)((uint64_t)s_result.refr_timer_us - refresh_nested);
        }
    }
    if (s_steady_handler_calls != 0U) {
        s_result.steady_handler_calls = s_steady_handler_calls;
        s_result.steady_handler_avg_us = bench_cycles_to_us((uint32_t)(s_steady_handler_cycles_total / s_steady_handler_calls));
        s_result.steady_handler_max_us = bench_cycles_to_us(s_steady_handler_cycles_max);
    }
    if (s_post_churn_handler_calls != 0U) {
        s_result.post_churn_handler_calls = s_post_churn_handler_calls;
        s_result.post_churn_handler_avg_us = bench_cycles_to_us((uint32_t)(s_post_churn_handler_cycles_total / s_post_churn_handler_calls));
        s_result.post_churn_handler_max_us = bench_cycles_to_us(s_post_churn_handler_cycles_max);
    }
    if (s_result.dma2d_bridge_calls != 0U) {
        /* 局部变量：`avg_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_cycles = (uint32_t)(dma2d_cycles_total / (uint64_t)s_result.dma2d_bridge_calls);
        s_result.dma2d_bridge_avg_us = bench_cycles_to_us(avg_cycles);
        s_result.dma2d_bridge_max_us = bench_cycles_to_us(s_dma2d_cycles_max_window);
    }
    if (s_churn_samples != 0U) {
        /* 局部变量：`avg_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t avg_cycles = (uint32_t)(s_churn_cycles_total / (uint64_t)s_churn_samples);
        s_result.churn_avg_us = bench_cycles_to_us(avg_cycles);
        s_result.churn_max_us = bench_cycles_to_us(s_churn_cycles_max);
    }
    if (s_result.fps_samples == 0U) {
        s_result.fps_min_x10 = s_result.fps_x10;
        s_result.fps_max_x10 = s_result.fps_x10;
    }

    theoretical_cycles = ((uint64_t)SystemCoreClock * (uint64_t)elapsed) / 1000ULL;
    if (theoretical_cycles != 0ULL) {
        /* 局部变量：`busy`：本基准测试窗口内 `lv_timer_handler()` 累计周期占理论 CPU 周期的千分比，计算后夹紧到 1000。 */
        uint64_t busy = (s_handler_cycles_total * 1000ULL) / theoretical_cycles;
        if (busy > 1000ULL) busy = 1000ULL;
        s_result.handler_busy_permille = (uint32_t)busy;
    }

    /*
     * PASS 只授予“按计划跑完整个窗口”的测试：手工停止是一次部分样本，继续打印统计，
     * 但不能被自动化或人工误读为完整通过。完整窗口还必须满足显示链无错误、至少真正
     * present 一帧，并且多轮周期重建后压力对象树没有静默缩水。FPS 由业务截止时刻判定，
     * 这里故意不设置任意的及格线。
     */
    s_result.completed = stopped_by_user ? 0U : 1U;
    s_result.passed = (uint8_t)((s_result.completed != 0U) &&
                                (s_result.presented_frames != 0U) &&
                                (s_result.native_dma2d_handler_hits != 0U) &&
                                (s_result.native_dma2d_error_hits == 0U) &&
                                (s_result.native_dma2d_busy_conflicts == 0U) &&
                                (s_result.dma2d_bridge_calls != 0U) &&
                                (s_result.flush_submitted != 0U) &&
                                (s_result.flush_errors == 0U) &&
                                (s_result.lcd_errors == 0U) &&
                                (s_result.stress_integrity_failures == 0U) &&
                                (s_result.stress_objects_min >= LVGL_DEMO_STRESS_EXPECTED_OBJECTS) &&
                                (s_result.stress_anims_min >= LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS));
    /* 阶段-5B 模式必须证明“优化路径真的被执行”，否则即使画面正常也不能把结果标成 PASS。
     * 缓存感知已改为绘制单元直接分派；必须真实观察到 WT/不可变预清理绕过。 */
    if (s_result.rotation_variant != 0U) {
        /* 局部变量：`mode`：本次基准测试结果中记录的优化对照模式；用于决定该模式必须命中的证据计数，防止“路径没执行却误判 PASS”。 */
        LVGL_BenchmarkOptimizationMode mode = (LVGL_BenchmarkOptimizationMode)s_result.optimization_mode;
        if (mode == LVGL_BENCHMARK_OPT_CACHE_AWARE || mode == LVGL_BENCHMARK_OPT_STAGE5_BOTH) {
            if (s_result.native_dma2d_transfers == 0U ||
                s_result.native_dma2d_clean_calls == 0U ||
                s_result.native_dma2d_clean_skipped_wt == 0U ||
                s_result.native_dma2d_clean_skipped_immutable == 0U)
                s_result.passed = 0U;
        }
        if (mode == LVGL_BENCHMARK_OPT_SMALL_TASK_THRESHOLD || mode == LVGL_BENCHMARK_OPT_STAGE5_BOTH) {
            if (s_result.native_dma2d_tasks_eligible == 0U ||
                (s_result.native_dma2d_threshold_reject_fill + s_result.native_dma2d_threshold_reject_image) == 0U)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_anim_inv_batch(mode)) {
            if (s_result.anim_invalidation_batch_calls == 0U ||
                s_result.anim_invalidation_batch_full_invalidates != s_result.anim_invalidation_batch_calls ||
                s_result.anim_invalidation_batch_fallbacks != 0U)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_tile_sprite(mode)) {
            if (!LVGL_Demo_IsBenchmarkTileSpriteEnabled() || !LVGL_Demo_IsTileSpriteCacheReady())
                s_result.passed = 0U;
        }
        if (bench_mode_uses_batch_compositor(mode)) {
            /* 局部变量：`expected_blends`：按合成调用/标记任务数量推导出的理论精灵图混合次数，用于校验统计闭环。 */
            uint64_t expected_blends = (uint64_t)s_result.batch_compose_calls * 128ULL;
            if (!LVGL_Demo_IsBenchmarkBatchCompositorEnabled() || !LVGL_Demo_IsBatchCompositorReady() ||
                s_result.batch_compose_calls == 0U || s_result.batch_compose_errors != 0U ||
                s_result.batch_compose_calls != s_result.anim_invalidation_batch_calls ||
                s_result.batch_compose_clear_transfers != s_result.batch_compose_calls ||
                (uint64_t)s_result.batch_compose_blend_transfers != expected_blends)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_direct_rgb565(mode)) {
            /* 局部变量：`expected_blends`：按合成调用/标记任务数量推导出的理论精灵图混合次数，用于校验统计闭环。 */
            uint64_t expected_blends = (uint64_t)s_result.direct_rgb565_marker_tasks * 128ULL;
            if (!LVGL_Demo_IsBenchmarkDirectCompositorEnabled() || !LVGL_Demo_IsDirectCompositorReady() ||
                s_result.direct_rgb565_marker_tasks == 0U || s_result.direct_rgb565_errors != 0U ||
                (uint64_t)s_result.direct_rgb565_blend_transfers != expected_blends)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_anim_fast_restart(mode)) {
            uint64_t expected_seen = (uint64_t)s_result.anim_fast_restart_passes *
                                     (uint64_t)LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS;
            if (s_result.anim_fast_restart_passes == 0U || s_result.anim_fast_restart_armed == 0U ||
                s_result.anim_fast_restart_fallbacks != 0U ||
                (uint64_t)s_result.anim_fast_restart_seen != expected_seen)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_timer_gate(mode)) {
            /* 一次真实 LCD 刷新提交可能自然地让服务暂时不能再次进入 `lv_timer_handler()`，直到上次返回的截止时刻已经超时。
             * 这种情况下 `runs>0` 但 `skips==0` 完全合法；`skips` 只是诊断指标，不能单独作为 PASS/FAIL 条件。 */
            if (s_result.timer_gate_runs == 0U)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_anim_ultra(mode)) {
            uint64_t expected_seen = (uint64_t)s_result.anim_ultra_revalidations *
                                     (uint64_t)LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS;
            if (!LVGL_Port_IsUltraAnimationEngineEnabled() || s_result.anim_ultra_ticks == 0U ||
                s_result.anim_ultra_revalidations == 0U || s_result.anim_ultra_fallbacks != 0U ||
                (uint64_t)s_result.anim_ultra_seen != expected_seen)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_high_rate_timers(mode)) {
            if (!LVGL_Port_IsHighRateTimersEnabled() ||
                LVGL_Port_GetHighRateTimerPeriodMs() != bench_mode_high_rate_period_ms(mode))
                s_result.passed = 0U;
        }
        if (bench_mode_uses_wire_pipeline(mode)) {
            if (!LVGL_Port_IsWirePresentPipelineEnabled() || s_result.wire_pipeline_accept_busy == 0U ||
                s_result.wire_pipeline_queued_starts == 0U || s_result.wire_pipeline_drops != 0U)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_fast_spi_chain(mode)) {
            if (!LCD_IsFastSpiChainEnabled() || s_result.fast_spi_phase_chains == 0U ||
                s_result.fast_spi_frames_completed == 0U || s_result.fast_spi_queued_handoffs == 0U ||
                s_result.fast_spi_errors != 0U || s_result.spi_hal_errors != 0U || s_result.spi_dma_errors != 0U ||
                s_result.spi_kernel_hz != 160000000UL || s_result.spi_baud_hz != 80000000UL ||
                s_result.spi_fifo_threshold_data != 4U || s_result.spi_dma_fifo_enabled == 0U ||
                s_result.spi_dma_fifo_threshold != DMA_FIFO_THRESHOLD_FULL ||
                s_result.spi_dma_mem_data_bytes != 4U || s_result.spi_dma_periph_data_bytes != 4U ||
                s_result.spi_dma_packing_factor != 4U || s_result.spi_dma_mem_burst != 4U ||
                s_result.spi_dma_periph_burst != 1U)
                s_result.passed = 0U;
        }
        if (bench_mode_uses_fast_churn(mode)) {
            uint64_t expected_starts = (uint64_t)s_result.churn_fast_rebuilds *
                                       (uint64_t)LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS;
            if (!LVGL_Demo_IsBenchmarkFastChurnEnabled() ||
                s_result.churn_fast_rebuilds == 0U ||
                s_result.churn_fast_rebuilds != s_result.stress_rebuilds ||
                s_result.churn_fast_bulk_deletes != s_result.churn_fast_rebuilds ||
                s_result.churn_fast_invalidation_batches != s_result.churn_fast_rebuilds ||
                (uint64_t)s_result.churn_fast_scanless_starts != expected_starts ||
                s_result.churn_fast_fallbacks != 0U)
                s_result.passed = 0U;
        }
        if (mode == LVGL_BENCHMARK_OPT_RELEASE_RC &&
            (current_opt.flags != 0U || !current_opt.hook_ready))
            s_result.passed = 0U;
        if (bench_mode_is_residual(mode)) {
            if (s_result.sw_profile_dispatch_calls == 0U || s_result.sw_profile_dispatch_us == 0U ||
                s_result.sw_profile_tasks == 0U || s_result.sw_profile_total_us == 0U ||
                s_result.native_dma2d_transfers == 0U || s_result.dma2d_profile_completed == 0U ||
                s_result.dma2d_profile_dispatch_us == 0U ||
                s_result.anim_timer_calls == 0U || s_result.anim_timer_us == 0U ||
                s_result.refr_timer_calls == 0U || s_result.refr_timer_us == 0U ||
                s_result.anim_exec_calls == 0U || s_result.anim_exec_total_us == 0U ||
                s_result.anim_path_calls == 0U || s_result.anim_path_total_us == 0U) s_result.passed = 0U;
        }
    }
    s_result.active = 0U;

    BSP_Printf("[LVGLBENCH] %s mode=%s elapsed=%lums frames=%lu fps avg/min/max=%lu.%lu/%lu.%lu/%lu.%lu samples=%lu PASS=%u\r\n",
               stopped_by_user ? "STOP" : "DONE",
               bench_mode_name(s_result.rotation_variant,
                               (LVGL_BenchmarkOptimizationMode)s_result.optimization_mode),
               (unsigned long)s_result.elapsed_ms,
               (unsigned long)s_result.presented_frames,
               (unsigned long)(s_result.fps_x10 / 10U),
               (unsigned long)(s_result.fps_x10 % 10U),
               (unsigned long)(s_result.fps_min_x10 / 10U),
               (unsigned long)(s_result.fps_min_x10 % 10U),
               (unsigned long)(s_result.fps_max_x10 / 10U),
               (unsigned long)(s_result.fps_max_x10 % 10U),
               (unsigned long)s_result.fps_samples,
               (unsigned int)s_result.passed);
    BSP_Printf("[LVGLBENCH] handler calls=%lu avg=%luus max=%luus handlerCPU=%lu.%lu%% flush req/sub/done/defer/err=%lu/%lu/%lu/%lu/%lu lcdErr=%lu\r\n",
               (unsigned long)s_result.timer_calls,
               (unsigned long)s_result.handler_avg_us,
               (unsigned long)s_result.handler_max_us,
               (unsigned long)(s_result.handler_busy_permille / 10U),
               (unsigned long)(s_result.handler_busy_permille % 10U),
               (unsigned long)s_result.flush_requests,
               (unsigned long)s_result.flush_submitted,
               (unsigned long)s_result.flush_completed,
               (unsigned long)s_result.flush_deferred,
               (unsigned long)s_result.flush_errors,
               (unsigned long)s_result.lcd_errors);
    BSP_Printf("[LVGLBENCH] DMA2D native handler-hit/err/busy=%lu/%lu/%lu WT-LVGL; bridge calls=%lu avg/max=%lu/%luus standard-RGB565->wire; SPI5=%lu.%03luMbit/s actual\r\n",
               (unsigned long)s_result.native_dma2d_handler_hits,
               (unsigned long)s_result.native_dma2d_error_hits,
               (unsigned long)s_result.native_dma2d_busy_conflicts,
               (unsigned long)s_result.dma2d_bridge_calls,
               (unsigned long)s_result.dma2d_bridge_avg_us,
               (unsigned long)s_result.dma2d_bridge_max_us,
               (unsigned long)(s_result.spi_baud_hz / 1000000UL),
               (unsigned long)((s_result.spi_baud_hz % 1000000UL) / 1000UL));
    BSP_Printf("[LVGLBENCH] DMA2D tasks eligible=%lu reject fill/img/pix=%lu/%lu/%lu; xfer total/pix R2M/PFC/BLEND=%lu/%lu %lu/%lu/%lu\r\n",
               (unsigned long)s_result.native_dma2d_tasks_eligible,
               (unsigned long)s_result.native_dma2d_threshold_reject_fill,
               (unsigned long)s_result.native_dma2d_threshold_reject_image,
               (unsigned long)s_result.native_dma2d_threshold_reject_pixels,
               (unsigned long)s_result.native_dma2d_transfers,
               (unsigned long)s_result.native_dma2d_transfer_pixels,
               (unsigned long)s_result.native_dma2d_transfer_r2m,
               (unsigned long)s_result.native_dma2d_transfer_pfc,
               (unsigned long)s_result.native_dma2d_transfer_blend);
    BSP_Printf("[LVGLBENCH] DMA2D preclean stockSites/scan=%lu/%luB bypass WT/IMM/bytes=%lu/%lu/%luB fallback=%lu post-invalidate=stock\r\n",
               (unsigned long)s_result.native_dma2d_clean_calls,
               (unsigned long)s_result.native_dma2d_clean_scan_bytes,
               (unsigned long)s_result.native_dma2d_clean_skipped_wt,
               (unsigned long)s_result.native_dma2d_clean_skipped_immutable,
               (unsigned long)s_result.native_dma2d_clean_skipped_bytes,
               (unsigned long)s_result.native_dma2d_clean_forwarded);
    if (bench_mode_uses_anim_inv_batch((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] ANIM-INV-BATCH calls/fullInvalidate/fallback=%lu/%lu/%lu render=FULL semantics=363-anims-unchanged\r\n",
                   (unsigned long)s_result.anim_invalidation_batch_calls,
                   (unsigned long)s_result.anim_invalidation_batch_full_invalidates,
                   (unsigned long)s_result.anim_invalidation_batch_fallbacks);
    }
    if (bench_mode_uses_tile_sprite((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] TILE-SPRITE nonrot=96 frames=768 storage=26x26-max ARGB8888 atlas=%luB cacheReady=%u enabled=%u semantics=146obj/363anim\r\n",
                   (unsigned long)(96UL * 8UL * 26UL * 26UL * 4UL),
                   (unsigned int)LVGL_Demo_IsTileSpriteCacheReady(),
                   (unsigned int)LVGL_Demo_IsBenchmarkTileSpriteEnabled());
    }
    if (bench_mode_uses_batch_compositor((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] TILE-BATCH calls/clear/blend/pix=%lu/%lu/%lu/%lu err=%lu cpu avg/max=%lu/%luus waitAvg=%luus layer=240x320 ARGB8888=307200B hiddenTiles=128 lvglTileImageTasks=1 semantics=146obj/363anim\r\n",
                   (unsigned long)s_result.batch_compose_calls,
                   (unsigned long)s_result.batch_compose_clear_transfers,
                   (unsigned long)s_result.batch_compose_blend_transfers,
                   (unsigned long)s_result.batch_compose_pixels,
                   (unsigned long)s_result.batch_compose_errors,
                   (unsigned long)s_result.batch_compose_avg_us,
                   (unsigned long)s_result.batch_compose_max_us,
                   (unsigned long)s_result.batch_compose_wait_avg_us);
    }
    if (bench_mode_uses_direct_rgb565((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        uint32_t inval_avg = (s_result.direct_rgb565_marker_tasks != 0U) ?
                             (s_result.direct_rgb565_invalidate_us / s_result.direct_rgb565_marker_tasks) : 0U;
        BSP_Printf("[LVGLBENCH] DIRECT-RGB565 marker/blend/pix=%lu/%lu/%lu err=%lu cpu avg/max=%lu/%luus waitAvg=%luus inval total/avg=%lu/%luus no-ARGB8888-layer hiddenTiles=128 semantics=146obj/363anim\r\n",
                   (unsigned long)s_result.direct_rgb565_marker_tasks,
                   (unsigned long)s_result.direct_rgb565_blend_transfers,
                   (unsigned long)s_result.direct_rgb565_pixels,
                   (unsigned long)s_result.direct_rgb565_errors,
                   (unsigned long)s_result.direct_rgb565_avg_us,
                   (unsigned long)s_result.direct_rgb565_max_us,
                   (unsigned long)s_result.direct_rgb565_wait_avg_us,
                   (unsigned long)s_result.direct_rgb565_invalidate_us,
                   (unsigned long)inval_avg);
    }
    if (bench_mode_uses_anim_fast_restart((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] ANIM-FAST passes/armed/fallback/seen=%lu/%lu/%lu/%lu contract=fixed-duration-infinite-reverse-363\r\n",
                   (unsigned long)s_result.anim_fast_restart_passes,
                   (unsigned long)s_result.anim_fast_restart_armed,
                   (unsigned long)s_result.anim_fast_restart_fallbacks,
                   (unsigned long)s_result.anim_fast_restart_seen);
    }
    if (bench_mode_uses_anim_ultra((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] ANIM-ULTRA ticks/revalidate/fallback/seen=%lu/%lu/%lu/%lu contract=363-real-lv_anim path+exec+time-preserved\r\n",
                   (unsigned long)s_result.anim_ultra_ticks,
                   (unsigned long)s_result.anim_ultra_revalidations,
                   (unsigned long)s_result.anim_ultra_fallbacks,
                   (unsigned long)s_result.anim_ultra_seen);
    }
    if (bench_mode_uses_timer_gate((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] TIMER-GATE runs/skips/lastWait=%lu/%lu/%lums source=lv_timer_handler-deadline flush-service=ungated\r\n",
                   (unsigned long)s_result.timer_gate_runs,
                   (unsigned long)s_result.timer_gate_skips,
                   (unsigned long)s_result.timer_gate_last_wait_ms);
    }
    if (bench_mode_uses_high_rate_timers((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] TIMER-RATE anim/refr=%lums/%lums default=LV_DEF_REFR_PERIOD time-based-animation-semantics=unchanged\r\n",
                   (unsigned long)LVGL_Port_GetHighRateTimerPeriodMs(),
                   (unsigned long)LVGL_Port_GetHighRateTimerPeriodMs());
    }
    if (bench_mode_uses_wire_pipeline((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] WIRE-PIPE accept busy/idle=%lu/%lu queuedStart=%lu queueFull=%lu deferred=%lu drop=%lu depth=1 buffers=2 overlap=DMA2D-bridge+SPI5\r\n",
                   (unsigned long)s_result.wire_pipeline_accept_busy,
                   (unsigned long)s_result.wire_pipeline_accept_idle,
                   (unsigned long)s_result.wire_pipeline_queued_starts,
                   (unsigned long)s_result.wire_pipeline_queue_full,
                   (unsigned long)s_result.wire_pipeline_deferred,
                   (unsigned long)s_result.wire_pipeline_drops);
    }
    if (bench_mode_uses_fast_spi_chain((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] SPI-FAST phaseChain/frame/queued/err=%lu/%lu/%lu/%lu frame avg/max/ideal=%lu/%lu/%luus phase cmd/pixel/gap=%lu/%lu/%luus pixelEff=%lukbit/s counts=%lu/%lu\r\n",
                   (unsigned long)s_result.fast_spi_phase_chains,
                   (unsigned long)s_result.fast_spi_frames_completed,
                   (unsigned long)s_result.fast_spi_queued_handoffs,
                   (unsigned long)s_result.fast_spi_errors,
                   (unsigned long)s_result.fast_spi_frame_avg_us,
                   (unsigned long)s_result.fast_spi_frame_max_us,
                   (unsigned long)s_result.spi_wire_ideal_us,
                   (unsigned long)s_result.fast_spi_command_avg_us,
                   (unsigned long)s_result.fast_spi_pixel_avg_us,
                   (unsigned long)s_result.fast_spi_chain_gap_avg_us,
                   (unsigned long)s_result.fast_spi_pixel_effective_kbps,
                   (unsigned long)s_result.fast_spi_command_phases,
                   (unsigned long)s_result.fast_spi_pixel_chunks);
        BSP_Printf("[LVGLBENCH] SPI-FAST cfg kernel/baud=%lu/%luHz feed FTH=%lu DMA=%lu->%luB pack=%lux fifo=%lu fthRaw=0x%lX MB/PB=%lu/%lu HALerr/last=%lu/0x%08lX DMAerr/last=%lu/0x%08lX EOT-chain\r\n",
                   (unsigned long)s_result.spi_kernel_hz,
                   (unsigned long)s_result.spi_baud_hz,
                   (unsigned long)s_result.spi_fifo_threshold_data,
                   (unsigned long)s_result.spi_dma_mem_data_bytes,
                   (unsigned long)s_result.spi_dma_periph_data_bytes,
                   (unsigned long)s_result.spi_dma_packing_factor,
                   (unsigned long)s_result.spi_dma_fifo_enabled,
                   (unsigned long)s_result.spi_dma_fifo_threshold,
                   (unsigned long)s_result.spi_dma_mem_burst,
                   (unsigned long)s_result.spi_dma_periph_burst,
                   (unsigned long)s_result.spi_hal_errors,
                   (unsigned long)s_result.spi_hal_error_last,
                   (unsigned long)s_result.spi_dma_errors,
                   (unsigned long)s_result.spi_dma_error_last);
    }
    if (bench_mode_is_residual((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] RESIDUAL handlerTotal=%luus SWdispatch=%luus SWtask=%luus SWpeek=%luus DMA2Dcpu=%luus bridgeIN=%luus other=%luus bridgeOUT=%luus\r\n",
                   (unsigned long)s_result.handler_total_us,
                   (unsigned long)s_result.sw_profile_dispatch_us,
                   (unsigned long)s_result.sw_profile_total_us,
                   (unsigned long)s_result.sw_profile_peek_us,
                   (unsigned long)s_result.dma2d_profile_dispatch_us,
                   (unsigned long)s_result.dma2d_bridge_in_handler_us,
                   (unsigned long)s_result.residual_unattributed_us,
                   (unsigned long)s_result.dma2d_bridge_outside_handler_us);
        BSP_Printf("[LVGLBENCH] TIMER-SPLIT anim calls/total/max=%lu/%lu/%luus refresh=%lu/%lu/%luus coreOther=%luus refreshOther=%luus HIERARCHICAL\r\n",
                   (unsigned long)s_result.anim_timer_calls, (unsigned long)s_result.anim_timer_us,
                   (unsigned long)s_result.anim_timer_max_us, (unsigned long)s_result.refr_timer_calls,
                   (unsigned long)s_result.refr_timer_us, (unsigned long)s_result.refr_timer_max_us,
                   (unsigned long)s_result.timer_core_other_us, (unsigned long)s_result.refresh_other_us);
        BSP_Printf("[LVGLBENCH] ANIM-EXEC total calls/us=%lu/%lu size live/sprite=%lu/%lu %lu/%luus opa live/sprite=%lu/%lu %lu/%luus\r\n",
                   (unsigned long)s_result.anim_exec_calls, (unsigned long)s_result.anim_exec_total_us,
                   (unsigned long)s_result.anim_tile_size_live_calls, (unsigned long)s_result.anim_tile_size_sprite_calls,
                   (unsigned long)s_result.anim_tile_size_live_us, (unsigned long)s_result.anim_tile_size_sprite_us,
                   (unsigned long)s_result.anim_tile_opa_live_calls, (unsigned long)s_result.anim_tile_opa_sprite_calls,
                   (unsigned long)s_result.anim_tile_opa_live_us, (unsigned long)s_result.anim_tile_opa_sprite_us);
        BSP_Printf("[LVGLBENCH] ANIM-EXEC move tile/label=%lu/%lu %lu/%luus spriteRot=%lu/%luus labelOpa=%lu/%luus\r\n",
                   (unsigned long)s_result.anim_tile_x_calls, (unsigned long)s_result.anim_label_x_calls,
                   (unsigned long)s_result.anim_tile_x_us, (unsigned long)s_result.anim_label_x_us,
                   (unsigned long)s_result.anim_sprite_rotation_calls, (unsigned long)s_result.anim_sprite_rotation_us,
                   (unsigned long)s_result.anim_label_opa_calls, (unsigned long)s_result.anim_label_opa_us);
        BSP_Printf("[LVGLBENCH] ANIM-PATH total calls/us=%lu/%lu ease=%lu/%luus bounce=%lu/%luus linear=%lu/%luus engineOther=%luus\r\n",
                   (unsigned long)s_result.anim_path_calls, (unsigned long)s_result.anim_path_total_us,
                   (unsigned long)s_result.anim_path_ease_calls, (unsigned long)s_result.anim_path_ease_us,
                   (unsigned long)s_result.anim_path_bounce_calls, (unsigned long)s_result.anim_path_bounce_us,
                   (unsigned long)s_result.anim_path_linear_calls, (unsigned long)s_result.anim_path_linear_us,
                   (unsigned long)s_result.anim_engine_other_us);
        BSP_Printf("[LVGLBENCH] SW dispatch/tasks/idle=%lu/%lu/%lu taskCPU=%luus fill round/other=%lu/%lu %lu/%luus border=%lu/%luus shadow=%lu/%luus text=%lu/%luus image=%lu/%luus layer=%lu/%luus other=%lu/%luus\r\n",
                   (unsigned long)s_result.sw_profile_dispatch_calls,
                   (unsigned long)s_result.sw_profile_tasks,
                   (unsigned long)(s_result.sw_profile_dispatch_calls - s_result.sw_profile_tasks),
                   (unsigned long)s_result.sw_profile_total_us,
                   (unsigned long)s_result.sw_profile_fill_round_tasks, (unsigned long)s_result.sw_profile_fill_other_tasks,
                   (unsigned long)s_result.sw_profile_fill_round_us, (unsigned long)s_result.sw_profile_fill_other_us,
                   (unsigned long)s_result.sw_profile_border_tasks, (unsigned long)s_result.sw_profile_border_us,
                   (unsigned long)s_result.sw_profile_shadow_tasks, (unsigned long)s_result.sw_profile_shadow_us,
                   (unsigned long)s_result.sw_profile_text_tasks, (unsigned long)s_result.sw_profile_text_us,
                   (unsigned long)s_result.sw_profile_image_tasks, (unsigned long)s_result.sw_profile_image_us,
                   (unsigned long)s_result.sw_profile_layer_tasks, (unsigned long)s_result.sw_profile_layer_us,
                   (unsigned long)s_result.sw_profile_other_tasks, (unsigned long)s_result.sw_profile_other_us);
        BSP_Printf("[LVGLBENCH] DMA2DPROF complete/polls=%lu/%lu cpu dispatch/setup/inval=%lu/%lu/%luus setup fill/img=%lu/%luus max setup/inval=%lu/%luus active-span avg/max=%lu/%luus NONADDITIVE\r\n",
                   (unsigned long)s_result.dma2d_profile_completed, (unsigned long)s_result.dma2d_profile_busy_polls,
                   (unsigned long)s_result.dma2d_profile_dispatch_us, (unsigned long)s_result.dma2d_profile_setup_us,
                   (unsigned long)s_result.dma2d_profile_invalidate_us,
                   (unsigned long)s_result.dma2d_profile_fill_setup_us, (unsigned long)s_result.dma2d_profile_image_setup_us,
                   (unsigned long)s_result.dma2d_profile_setup_max_us, (unsigned long)s_result.dma2d_profile_invalidate_max_us,
                   (unsigned long)s_result.dma2d_profile_active_avg_us, (unsigned long)s_result.dma2d_profile_active_max_us);
        BSP_Printf("[LVGLBENCH] HANDLER steady calls/avg/max=%lu/%lu/%luus post-churn=%lu/%lu/%luus\r\n",
                   (unsigned long)s_result.steady_handler_calls, (unsigned long)s_result.steady_handler_avg_us,
                   (unsigned long)s_result.steady_handler_max_us, (unsigned long)s_result.post_churn_handler_calls,
                   (unsigned long)s_result.post_churn_handler_avg_us, (unsigned long)s_result.post_churn_handler_max_us);
    }
    if (bench_mode_uses_fast_churn((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode)) {
        BSP_Printf("[LVGLBENCH] CHURN-FAST rebuild/bulkDelete/scanlessStart/invBatch/fallback=%lu/%lu/%lu/%lu/%lu phase del/clean/build avg=%lu/%lu/%luus max=%lu/%lu/%luus semantics=2s-full-tree-146obj/363anim early-apply-preserved\r\n",
                   (unsigned long)s_result.churn_fast_rebuilds,
                   (unsigned long)s_result.churn_fast_bulk_deletes,
                   (unsigned long)s_result.churn_fast_scanless_starts,
                   (unsigned long)s_result.churn_fast_invalidation_batches,
                   (unsigned long)s_result.churn_fast_fallbacks,
                   (unsigned long)s_result.churn_fast_bulk_delete_avg_us,
                   (unsigned long)s_result.churn_fast_obj_clean_avg_us,
                   (unsigned long)s_result.churn_fast_scene_build_avg_us,
                   (unsigned long)s_result.churn_fast_bulk_delete_max_us,
                   (unsigned long)s_result.churn_fast_obj_clean_max_us,
                   (unsigned long)s_result.churn_fast_scene_build_max_us);
    }
    if ((LVGL_BenchmarkOptimizationMode)s_result.optimization_mode == LVGL_BENCHMARK_OPT_RELEASE_RC) {
        BSP_Printf("[LVGLBENCH] RELEASE-PROD contract stockDMA2D+invBatch+direct128+ultra363+timer15+gate+wirePipe+spiFast+FTH4 pass=%u semantics=146obj/363anim/2s-churn real-ST7789\r\n",
                   (unsigned int)s_result.passed);
    }
    BSP_Printf("[LVGLBENCH] heap free %lu -> %lu min=%lu big %lu -> %lu rebuilds=%lu churn avg/max=%lu/%luus stress-min obj/anim=%u/%u integrityFail=%lu\r\n",
               (unsigned long)s_result.heap_free_before,
               (unsigned long)s_result.heap_free_after,
               (unsigned long)s_result.heap_free_min,
               (unsigned long)s_result.heap_big_before,
               (unsigned long)s_result.heap_big_after,
               (unsigned long)s_result.stress_rebuilds,
               (unsigned long)s_result.churn_avg_us,
               (unsigned long)s_result.churn_max_us,
               (unsigned int)s_result.stress_objects_min,
               (unsigned int)s_result.stress_anims_min,
               (unsigned long)s_result.stress_integrity_failures);

    LVGL_Demo_SetBenchmarkMode(0U);
    bench_restore_dma2d_policy();
}

/**
 * @brief 初始化基准测试状态机和结果结构，不启动任何跑分。
 */
void LVGL_Benchmark_Init(void)
{
    memset(&s_result, 0, sizeof(s_result));
    memset(&s_base_port, 0, sizeof(s_base_port));
    s_handler_cycles_total = 0ULL;
    s_handler_cycles_max_window = 0U;
    s_dma2d_cycles_max_window = 0U;
    s_last_dma2d_calls_seen = 0U;
    s_churn_cycles_total = 0ULL;
    s_churn_cycles_max = 0U;
    s_churn_samples = 0U;
    s_post_churn_pending = 0U;
    s_steady_handler_cycles_total = 0ULL;
    s_steady_handler_cycles_max = 0U;
    s_steady_handler_calls = 0U;
    s_post_churn_handler_cycles_total = 0ULL;
    s_post_churn_handler_cycles_max = 0U;
    s_post_churn_handler_calls = 0U;
    memset(&s_profile_result, 0, sizeof(s_profile_result));
    memset(&s_saved_dma2d_opt, 0, sizeof(s_saved_dma2d_opt));
    s_dma2d_opt_saved = 0U;
    s_saved_residual_profile = 0U;
    s_saved_anim_inv_batch = 0U;
    s_saved_anim_fast_restart = 0U;
    s_saved_anim_ultra = 0U;
    s_saved_timer_gate = 0U;
    s_saved_high_rate_timers = 0U;
    s_saved_high_rate_period_ms = 0U;
    s_saved_wire_pipeline = 0U;
    s_saved_fast_spi_chain = 0U;
    memset(&s_base_fast_spi, 0, sizeof(s_base_fast_spi));
    memset(&s_base_spi_bus, 0, sizeof(s_base_spi_bus));
    s_initialized = 1U;
}

/**
 * @brief 普通/优化基准测试的统一启动实现：校验参数、保存生产环境状态并建立统计基线。
 * @param seconds 请求的基准测试/性能分析持续时间，单位秒。
 * @param optimized_rotation 1=使用预计算精灵图旋转；0=使用实时旋转基线。
 * @param optimization_mode 本次基准测试使用的优化模式。
 * @return 1 表示基准测试运行期状态、场景和目标优化模式已完整建立并开始计时；0 表示启动前提不满足。
 */
static uint8_t bench_start_common(uint32_t seconds, uint8_t optimized_rotation,
                                  LVGL_BenchmarkOptimizationMode optimization_mode)
{
    /* 局部变量：`mem`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortMemoryInfo mem;
    /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoStats demo;

    if (!s_initialized) LVGL_Benchmark_Init();
    if (s_result.active || s_profile_result.active || seconds < 1U || seconds > LVGL_BENCHMARK_MAX_SECONDS) return 0U;
    /* 历史 A/B 调参只有从已知、健康的生产环境基线出发才有可比意义。
     * 这里的前置门禁也能阻止“虽然恢复运行、但生产环境健康状态仍异常”的移植层产出看似正常、实际无效的基准测试数据。 */
    if (!LVGL_Port_IsProductionReady() || !LVGL_Demo_IsInitialized() || !LVGL_Demo_IsProductionReady())
        return 0U;
    if (!bench_save_and_apply_dma2d_policy(optimized_rotation ? optimization_mode : LVGL_BENCHMARK_OPT_STAGE4_STOCK))
        return 0U;

    memset(&s_result, 0, sizeof(s_result));

    /* 先进入固定压力 Mixer，再选择是否使用精灵图旋转。普通基准测试永远是实时变换基线；
     * optimized_rotation 保持 Stage4 的 32 个旋转精灵图；optimization_mode 还可叠加 Stage9 无效区域更新
     * 批处理、Stage10 96 个非旋转样式精灵图或 Stage11 批处理合成器。2s 周期重建、对象/动画数与真实显示链保持不变。 */
    LVGL_Demo_SetBenchmarkMode(1U);
    if (optimized_rotation) {
        if (!LVGL_Demo_SetBenchmarkProfileVariant(LVGL_DEMO_PROFILE_SPRITE_ROTATION, 0U)) {
            LVGL_Demo_SetBenchmarkMode(0U);
            bench_restore_dma2d_policy();
            return 0U;
        }
        if (bench_mode_uses_tile_sprite(optimization_mode) && !LVGL_Demo_SetBenchmarkTileSprite(1U)) {
            BSP_Printf("[LVGLBENCH] REFUSE Stage10 tile sprite cache/build failed\r\n");
            LVGL_Demo_SetBenchmarkMode(0U);
            bench_restore_dma2d_policy();
            return 0U;
        }
        if (bench_mode_uses_batch_compositor(optimization_mode) && !LVGL_Demo_SetBenchmarkBatchCompositor(1U)) {
            BSP_Printf("[LVGLBENCH] REFUSE Stage11 batch compositor setup failed\r\n");
            LVGL_Demo_SetBenchmarkMode(0U);
            bench_restore_dma2d_policy();
            return 0U;
        }
        if (bench_mode_uses_direct_rgb565(optimization_mode) && !LVGL_Demo_SetBenchmarkDirectCompositor(1U)) {
            BSP_Printf("[LVGLBENCH] REFUSE Stage12 direct RGB565 compositor setup failed\r\n");
            LVGL_Demo_SetBenchmarkMode(0U);
            bench_restore_dma2d_policy();
            return 0U;
        }
        if (bench_mode_uses_fast_churn(optimization_mode) && !LVGL_Demo_SetBenchmarkFastChurn(1U)) {
            BSP_Printf("[LVGLBENCH] REFUSE Stage18 churn-fast setup failed\r\n");
            LVGL_Demo_SetBenchmarkMode(0U);
            bench_restore_dma2d_policy();
            return 0U;
        }
    }
    LVGL_Demo_GetStats(&demo);
    if (!demo.benchmark_mode || demo.scene != LVGL_DEMO_SCENE_STRESS_MIXER) {
        LVGL_Demo_SetBenchmarkMode(0U);
        bench_restore_dma2d_policy();
        return 0U;
    }
    if (demo.object_count < LVGL_DEMO_STRESS_EXPECTED_OBJECTS ||
        demo.animation_count < LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS) {
        BSP_Printf("[LVGLBENCH] REFUSE incomplete stress tree objects=%u/%u anims=%u/%u\r\n",
                   (unsigned int)demo.object_count, (unsigned int)LVGL_DEMO_STRESS_EXPECTED_OBJECTS,
                   (unsigned int)demo.animation_count, (unsigned int)LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS);
        LVGL_Demo_SetBenchmarkMode(0U);
        bench_restore_dma2d_policy();
        return 0U;
    }

    /* 残余开销性能分析器在进入压力 Mixer 前已经挂钩；对象创建本身不属于基准测试窗口。
     * 累计计数可通过基线 snapshot 做差，但最大不能做差，因此在真正窗口起点再次显式归零最大/活动标记。 */
    if (optimized_rotation && bench_mode_is_residual(optimization_mode)) {
        LVGL_Port_SetResidualProfiling(1U);
        LVGL_Demo_ResetAnimProfile();
    } else {
        LVGL_Demo_ResetAnimProfile();
    }

    LVGL_Port_GetStats(&s_base_port);
    if (optimized_rotation && bench_mode_uses_fast_spi_chain(optimization_mode))
        LCD_ResetFastSpiWindowStats();
    LCD_GetFastSpiStats(&s_base_fast_spi);
    LCD_GetSpiBusStats(&s_base_spi_bus);
    LVGL_Port_GetMemoryInfo(&mem);
    s_base_stress_rebuilds = demo.stress_rebuilds;

    s_result.active = 1U;
    s_result.rotation_variant = optimized_rotation ? 1U : 0U;
    s_result.optimization_mode = (uint8_t)(optimized_rotation ? optimization_mode : LVGL_BENCHMARK_OPT_STAGE4_STOCK);
    s_result.duration_ms = seconds * 1000U;
    s_result.heap_free_before = mem.free_size;
    s_result.heap_big_before = mem.free_biggest_size;
    s_result.heap_free_min = mem.free_size;
    s_result.stress_objects_min = demo.object_count;
    s_result.stress_anims_min = demo.animation_count;
    s_base_lcd_frames = LCD_GetPresentedFrameCount();
    s_base_lcd_errors = LCD_GetErrorCount();
    s_started_ms = HAL_GetTick();
    s_last_heap_sample_ms = s_started_ms;
    s_last_fps_sample_ms = s_started_ms;
    s_last_fps_sample_frames = s_base_lcd_frames;
    s_last_churn_ms = s_started_ms;
    s_last_timer_calls_seen = s_base_port.timer_handler_calls;
    s_last_dma2d_calls_seen = s_base_port.dma2d_bridge_calls;
    s_handler_cycles_total = 0ULL;
    s_handler_cycles_max_window = 0U;
    s_dma2d_cycles_max_window = 0U;
    s_churn_cycles_total = 0ULL;
    s_churn_cycles_max = 0U;
    s_churn_samples = 0U;
    s_post_churn_pending = 0U;
    s_steady_handler_cycles_total = 0ULL;
    s_steady_handler_cycles_max = 0U;
    s_steady_handler_calls = 0U;
    s_post_churn_handler_cycles_total = 0ULL;
    s_post_churn_handler_cycles_max = 0U;
    s_post_churn_handler_calls = 0U;
    BSP_Printf("[LVGLBENCH] START %lus mode=%s scene=%s objects=%u anims=%u churn=%lums FULL-DBUF DMA2D-NATIVE+BRIDGE WT-LVGL SPI5=%lu.%03luM actual real-display-path\r\n",
               (unsigned long)seconds,
               bench_mode_name(optimized_rotation, optimization_mode),
               LVGL_Demo_GetSceneName(demo.scene),
               (unsigned int)demo.object_count,
               (unsigned int)demo.animation_count,
               (unsigned long)LVGL_BENCHMARK_CHURN_MS,
               (unsigned long)(s_base_spi_bus.baud_hz / 1000000UL),
               (unsigned long)((s_base_spi_bus.baud_hz % 1000000UL) / 1000UL));
    return 1U;
}

/**
 * @brief 使用实时旋转基线启动标准基准测试。
 * @param seconds 请求的基准测试/性能分析持续时间，单位秒。
 * @return 1 表示默认基准测试已成功启动；0 表示已有任务运行、生产环境不健康或参数不满足要求。
 */
uint8_t LVGL_Benchmark_Start(uint32_t seconds)
{
    return bench_start_common(seconds, 0U, LVGL_BENCHMARK_OPT_STAGE4_STOCK);
}


/**
 * @brief 按指定历史/生产环境优化模式启动基准测试。
 * @param seconds 请求的基准测试/性能分析持续时间，单位秒。
 * @param mode 基准测试/优化模式枚举值。
 * @return 1 表示指定优化模式的基准测试已成功启动；0 表示模式/时长/运行状态或生产环境合同不允许启动。
 */
uint8_t LVGL_Benchmark_StartOptimizedMode(uint32_t seconds, LVGL_BenchmarkOptimizationMode mode)
{
    if (mode > LVGL_BENCHMARK_OPT_RELEASE_RC) return 0U;
    return bench_start_common(seconds, 1U, mode);
}

/**
 * @brief 由用户主动停止当前基准测试/性能分析，并执行与自然结束相同的恢复流程。
 */
void LVGL_Benchmark_Stop(void)
{
    if (s_profile_result.active) {
        profile_finish(1U);
        return;
    }
    if (!s_result.active) {
        BSP_Printf("[LVGLBENCH] not active\r\n");
        return;
    }
    bench_finalize(1U);
}

/**
 * @brief 在协作式超级循环中推进基准测试/性能分析时间窗、周期重建和结束条件。
 */
void LVGL_Benchmark_Service(void)
{
    /* 局部变量：`port`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_PortStats port;
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now;

    if (s_profile_result.active) {
        LVGL_Port_GetStats(&port);
        if (port.timer_handler_calls != s_profile_last_timer_calls_seen) {
            /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
            uint32_t cycles = port.timer_handler_cycles_last;
            if (cycles > s_profile_handler_cycles_max) s_profile_handler_cycles_max = cycles;
            s_profile_last_timer_calls_seen = port.timer_handler_calls;
        }
        now = HAL_GetTick();
        if ((now - s_profile_phase_started_ms) >= s_profile_phase_duration_ms)
            (void)profile_finish_phase_and_advance();
        return;
    }

    if (!s_result.active) return;

    LVGL_Port_GetStats(&port);
    if (port.timer_handler_calls != s_last_timer_calls_seen) {
        /* 应用层在每次 Port_Service 后立即采样，因此 `last` 可用于本窗口最大；平均值和 CPU 比例
         * 则使用移植层的精确累计周期差值，不依赖这条调度假设。 */
        /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
        uint32_t cycles = port.timer_handler_cycles_last;
        if (cycles > s_handler_cycles_max_window) s_handler_cycles_max_window = cycles;
        if (s_post_churn_pending) {
            s_post_churn_pending = 0U;
            ++s_post_churn_handler_calls;
            s_post_churn_handler_cycles_total += (uint64_t)cycles;
            if (cycles > s_post_churn_handler_cycles_max) s_post_churn_handler_cycles_max = cycles;
        } else {
            ++s_steady_handler_calls;
            s_steady_handler_cycles_total += (uint64_t)cycles;
            if (cycles > s_steady_handler_cycles_max) s_steady_handler_cycles_max = cycles;
        }
        s_last_timer_calls_seen = port.timer_handler_calls;
    }

    if (port.dma2d_bridge_calls != s_last_dma2d_calls_seen) {
        /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
        uint32_t cycles = port.dma2d_bridge_cycles_last;
        if (cycles > s_dma2d_cycles_max_window) s_dma2d_cycles_max_window = cycles;
        s_last_dma2d_calls_seen = port.dma2d_bridge_calls;
    }

    now = HAL_GetTick();
    bench_sample_fps(now);
    if ((now - s_last_heap_sample_ms) >= LVGL_BENCHMARK_HEAP_SAMPLE_MS) {
        s_last_heap_sample_ms = now;
        bench_update_heap_min();
    }

    if ((now - s_last_churn_ms) >= LVGL_BENCHMARK_CHURN_MS) {
        /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
        uint32_t start_cycles;
        /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
        uint32_t cycles;
        s_last_churn_ms = now;
        start_cycles = DWT->CYCCNT;
        LVGL_Demo_RebuildStress();
        cycles = DWT->CYCCNT - start_cycles;
        s_post_churn_pending = 1U;
        s_churn_cycles_total += (uint64_t)cycles;
        ++s_churn_samples;
        if (cycles > s_churn_cycles_max) s_churn_cycles_max = cycles;
        {
            /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
            LVGL_DemoStats demo;
            LVGL_Demo_GetStats(&demo);
            if (demo.object_count < s_result.stress_objects_min) s_result.stress_objects_min = demo.object_count;
            if (demo.animation_count < s_result.stress_anims_min) s_result.stress_anims_min = demo.animation_count;
            if (demo.object_count < LVGL_DEMO_STRESS_EXPECTED_OBJECTS ||
                demo.animation_count < LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS)
                ++s_result.stress_integrity_failures;
        }
        bench_update_heap_min();
    }

    if ((now - s_started_ms) >= s_result.duration_ms) bench_finalize(0U);
}

/**
 * @brief 查询普通基准测试是否仍在运行。
 * @return 1 表示普通基准测试当前正在运行；否则返回 0。
 */
uint8_t LVGL_Benchmark_IsActive(void)
{
    return (uint8_t)(s_result.active || s_profile_result.active);
}

/**
 * @brief 启动固定多阶段残余开销/性能分析诊断流程。
 * @param seconds 请求的基准测试/性能分析持续时间，单位秒。
 * @return 1 表示多阶段性能分析已成功启动；0 表示已有任务运行或前置生产环境/演示合同不满足。
 */
uint8_t LVGL_Benchmark_StartProfile(uint32_t seconds)
{
    /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
    LVGL_DemoStats demo;

    if (!s_initialized) LVGL_Benchmark_Init();
    if (s_result.active || s_profile_result.active ||
        seconds < LVGL_BENCHMARK_PROFILE_MIN_SECONDS || seconds > LVGL_BENCHMARK_MAX_SECONDS) return 0U;
    if (!LVGL_Port_IsProductionReady() || !LVGL_Demo_IsInitialized() || !LVGL_Demo_IsProductionReady())
        return 0U;
    /* 历史性能分析必须保持 LVGL 9.5 原生 DMA2D 策略，避免阶段-5 改变消融含义。 */
    if (!bench_save_and_apply_dma2d_policy(LVGL_BENCHMARK_OPT_STAGE4_STOCK)) return 0U;

    memset(&s_profile_result, 0, sizeof(s_profile_result));
    LVGL_Demo_SetBenchmarkMode(1U);
    LVGL_Demo_GetStats(&demo);
    if (!demo.benchmark_mode || demo.scene != LVGL_DEMO_SCENE_STRESS_MIXER ||
        demo.object_count < LVGL_DEMO_STRESS_EXPECTED_OBJECTS ||
        demo.animation_count < LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS) {
        LVGL_Demo_SetBenchmarkMode(0U);
        bench_restore_dma2d_policy();
        return 0U;
    }

    s_profile_result.active = 1U;
    s_profile_result.requested_ms = seconds * 1000U;
    s_profile_started_ms = HAL_GetTick();
    BSP_Printf("[LVGLPROF] START total=%lus phases=%u no-churn FULL-DBUF DMA2D-NATIVE+BRIDGE WT-LVGL SPI5-runtime-clock\r\n",
               (unsigned long)seconds, (unsigned int)LVGL_BENCHMARK_PROFILE_PHASES);
    BSP_Printf("[LVGLPROF] NOTE profile adds DRAW_TASK_ADDED counters; use normal 'lvgl bench N' for unbiased final FPS.\r\n");
    if (!profile_begin_phase(0U)) {
        profile_finish(1U);
        return 0U;
    }
    return 1U;
}

/**
 * @brief 查询多阶段性能分析是否仍在运行。
 * @return 1 表示多阶段性能分析当前正在运行；否则返回 0。
 */
uint8_t LVGL_Benchmark_IsProfileActive(void)
{
    return s_profile_result.active;
}


/**
 * @brief 复制最近一次普通基准测试的冻结结果。
 * @param out_result 调用者提供的结果输出结构指针；函数复制冻结结果，不保存该指针。
 */
void LVGL_Benchmark_GetResult(LVGL_BenchmarkResult *out_result)
{
    if (out_result == NULL) return;
    *out_result = s_result;
}
