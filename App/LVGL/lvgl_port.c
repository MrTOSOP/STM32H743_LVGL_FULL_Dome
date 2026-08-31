/**
 * @file lvgl_port.c
 * @brief LVGL 9.5 运行时 + 原生 DMA2D 绘制 + 整屏 DMA2D/ST7789 80M SPI 显示桥。
 *
 * @details
 * 本文件只处理“LVGL 如何把一帧安全交给现有 LCD BSP”以及 LVGL 运行时必需的最小初始化。
 * 演示、动画场景和性能压力测试不得放在这里；对应实现见 `lvgl_demo.c` / `lvgl_benchmark.c`。
 */

#define LVGL_PORT_INTERNAL_DIAGNOSTICS 1
#include "lvgl_port.h"

#include "bsp_memory.h"
#define LCD_INTERNAL_DIAGNOSTICS 1
#include "lcd.h"
#undef LCD_INTERNAL_DIAGNOSTICS
#include "main.h"
#include "lvgl.h"
/* 阶段-5 只读取/包装 LVGL 9.5 绘制单元 ABI，不复制 Pack 的 DMA2D 渲染器源文件。 */
#include "src/core/lv_global.h"
#include "src/core/lv_refr.h"
#include "src/misc/lv_anim_private.h"
#include "src/draw/lv_draw_private.h"
#include "src/draw/dma2d/lv_draw_dma2d_private.h"
#include "src/misc/lv_area_private.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if !defined(LV_USE_DRAW_DMA2D) || !(LV_USE_DRAW_DMA2D)
#error "Stage-2 requires the LVGL 9.5 CMSIS-Pack component: Acceleration / GPU STM32-DMA2D."
#endif
#if !defined(LV_USE_DRAW_DMA2D_INTERRUPT) || (LV_USE_DRAW_DMA2D_INTERRUPT != 0)
#error "Stage-2 bare-metal DMA2D draw path requires LV_USE_DRAW_DMA2D_INTERRUPT == 0."
#endif
#if !defined(LV_USE_OS) || (LV_USE_OS != LV_OS_NONE)
#error "Stage-6 residual SW profiler requires LV_USE_OS == LV_OS_NONE (synchronous SW dispatch)."
#endif
#if !defined(LV_DRAW_DMA2D_CACHE) || !(LV_DRAW_DMA2D_CACHE)
#error "Stage-5B cache-aware optimization requires LVGL DMA2D cache maintenance on Cortex-M7."
#endif

#define LVGL_PORT_PIXEL_COUNT            ((uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT)
#define LVGL_PORT_FRAME_BYTES            (LVGL_PORT_PIXEL_COUNT * (uint32_t)sizeof(uint16_t))
#define LVGL_PORT_EXTRA_HEAP_BYTES       (4UL * 1024UL * 1024UL)
#define LVGL_PORT_TLSF_POOL_LIMIT_BYTES  ((uint32_t)LV_MEM_SIZE + (uint32_t)LV_MEM_POOL_EXPAND_SIZE)
#define LVGL_PORT_POOL_MARGIN_BYTES      (4UL * 1024UL)
#define LVGL_PORT_MIN_POOL_BYTES         2048UL

#define LVGL_PORT_SW_DRAW_UNIT_ID             1U
#define LVGL_PORT_DMA2D_DRAW_UNIT_ID          5U
#define LVGL_PORT_DMA2D_IMMUTABLE_MAX_RANGES  4U
#define LVGL_PORT_DMA2D_DEFAULT_FLAGS          0U
#define LVGL_PORT_BATCH_DMA2D_TIMEOUT_MS       10U
/* STM32H743 DMA2D_NLR: PL=14 bit、NL=16 bit；OOR/FGOR/BGOR 的 line offset 为14 bit。
 * 自定义 fast-path 必须在下发 LVGL DMA2D helper 前验证，不能依赖寄存器写入时静默截断。 */
#define LVGL_PORT_DMA2D_MAX_PIXELS_PER_LINE    0x3FFFU
#define LVGL_PORT_DMA2D_MAX_LINES              0xFFFFU
#define LVGL_PORT_DMA2D_MAX_LINE_OFFSET        0x3FFFU

/*
 * LVGL 9.5 原生 DMA2D 绘制单元在裸机轮询模式下不会给本项目回调“本次用了几次 DMA2D”。
 * 为了让基准测试能证明硬件加速真的发生，我们只观察 DMA2D 粘滞状态标志：
 * - 处理函数开始前确认启动=0 并清旧标志；
 * - 若本处理函数发生刷新提交，则在整帧线序桥接清标志/改寄存器之前立即采样原生 TC/错误；
 * - 若本处理函数没有刷新提交，则在处理函数返回处补采一次；
 * - 诊断代码不配置模式/地址/格式，也不启动传输，因此传输所有者仍属于 LVGL 绘制单元 / LCD BSP。
 */
#define LVGL_PORT_DMA2D_ALL_FLAGS \
    (DMA2D_FLAG_CE | DMA2D_FLAG_CTC | DMA2D_FLAG_CAE | DMA2D_FLAG_TW | DMA2D_FLAG_TC | DMA2D_FLAG_TE)
#define LVGL_PORT_DMA2D_ERROR_FLAGS \
    (DMA2D_FLAG_CE | DMA2D_FLAG_CAE | DMA2D_FLAG_TE)

#if ((LV_MEM_SIZE + LV_MEM_POOL_EXPAND_SIZE) <= (6UL * 1024UL))
#error "LVGL builtin TLSF pool limit is too small for the SDRAM expansion strategy."
#endif

#define LVGL_PORT_EXTRA_POOL_BYTES \
    ((LVGL_PORT_TLSF_POOL_LIMIT_BYTES - LVGL_PORT_POOL_MARGIN_BYTES) & ~(MEM_CACHE_LINE_SIZE - 1UL))
#define LVGL_PORT_EXTRA_POOL_FULL_COUNT \
    (LVGL_PORT_EXTRA_HEAP_BYTES / LVGL_PORT_EXTRA_POOL_BYTES)
#define LVGL_PORT_EXTRA_POOL_TAIL_BYTES \
    (LVGL_PORT_EXTRA_HEAP_BYTES % LVGL_PORT_EXTRA_POOL_BYTES)
#define LVGL_PORT_EXTRA_POOL_MAX_COUNT \
    (LVGL_PORT_EXTRA_POOL_FULL_COUNT + \
     ((LVGL_PORT_EXTRA_POOL_TAIL_BYTES >= LVGL_PORT_MIN_POOL_BYTES) ? 1UL : 0UL))
/* 每个 TLSF pool 前后不再物理相邻。32B guard 与 H7 cache line 对齐，检查时只读取固定地址，
 * 不遍历 TLSF free-list；因此即使 allocator 链表已经可疑，也能先给出“跨 pool 越界”证据。 */
#define LVGL_PORT_POOL_GUARD_BYTES       MEM_CACHE_LINE_SIZE
#define LVGL_PORT_POOL_GUARD_WORDS       (LVGL_PORT_POOL_GUARD_BYTES / sizeof(uint32_t))
#define LVGL_PORT_POOL_GUARD_BASE        0xA55AC33CUL
#define LVGL_PORT_EXTRA_HEAP_STORAGE_BYTES \
    (LVGL_PORT_EXTRA_HEAP_BYTES + ((LVGL_PORT_EXTRA_POOL_MAX_COUNT + 1UL) * LVGL_PORT_POOL_GUARD_BYTES))

MEM_STATIC_ASSERT(LVGL_PORT_FRAME_BYTES == ((uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT * 2U),
                  lvgl_frame_must_match_rgb565_full_screen);
MEM_STATIC_ASSERT((LVGL_PORT_EXTRA_HEAP_STORAGE_BYTES + (2UL * LVGL_PORT_FRAME_BYTES) + (uint32_t)LV_MEM_SIZE) <= MEM_SDRAM_WT_SIZE,
                  lvgl_buffers_builtin_extra_heap_and_guards_must_fit_wt_sdram);
MEM_STATIC_ASSERT(LVGL_PORT_TLSF_POOL_LIMIT_BYTES > (LVGL_PORT_POOL_MARGIN_BYTES + 2048UL),
                  lvgl_tlsf_pool_limit_must_leave_usable_chunk);
MEM_STATIC_ASSERT(LVGL_PORT_EXTRA_POOL_MAX_COUNT > 0UL,
                  lvgl_extra_heap_must_produce_at_least_one_pool);
MEM_STATIC_ASSERT((LVGL_PORT_EXTRA_POOL_TAIL_BYTES == 0UL) ||
                  (LVGL_PORT_EXTRA_POOL_TAIL_BYTES >= LVGL_PORT_MIN_POOL_BYTES),
                  lvgl_extra_heap_tail_must_not_be_silently_lost);
MEM_STATIC_ASSERT(LVGL_PORT_EXTRA_POOL_MAX_COUNT <= 255UL,
                  lvgl_extra_pool_count_must_fit_diagnostics);

/* 两块整屏绘制缓冲与 LCD BSP 自己的双帧缓冲完全独立。阶段-2 必须放 WT SDRAM：
 * LVGL 软件渲染器与原生 DMA2D 会对同一图层分时写入，WT 避免 DMA2D 完成后的局部
 * 缓存失效吞掉相邻 CPU 脏行。 */
static uint16_t s_lvgl_frame_a[LVGL_PORT_PIXEL_COUNT] LVGL_MEM_DRAW; /**< LVGL FULL 渲染的 A 号整屏 RGB565 绘制缓冲；位于 WT SDRAM，只在 LVGL 渲染/刷新提交生命周期内复用，不是 LCD 线序帧缓冲。 */
static uint16_t s_lvgl_frame_b[LVGL_PORT_PIXEL_COUNT] LVGL_MEM_DRAW; /**< LVGL FULL 渲染的 B 号整屏 RGB565 绘制缓冲；与 A 号交替供 LVGL 使用，缓存策略同为 WT，避免 CPU/DMA2D 混写缓存-行冲突。 */
/* 4 MiB 扩展堆也放 WT：LVGL 动态图层缓冲区来自内存分配器，必须与完整绘制缓冲
 * 使用相同的 DMA2D-safe 缓存策略。运行时仍按 TLSF 单池上限自动切片。 */
static uint8_t s_lvgl_extra_heap[LVGL_PORT_EXTRA_HEAP_STORAGE_BYTES] LVGL_MEM_DRAW; /**< 4 MiB allocator payload + pool 间 32B red-zone 的 WT-SDRAM 存储区；guard 不注册给 TLSF。 */

/* 内存分配器/显示/刷新提交控制状态都很小，故意留片内 SRAM。 */
static lv_mem_pool_t s_lvgl_extra_pools[LVGL_PORT_EXTRA_POOL_MAX_COUNT]; /**< 保存每次 `lv_mem_add_pool()` 返回的池句柄；只用于诊断/初始化生命周期，不承载用户对象本身。 */
static uint32_t s_lvgl_pool_guard_offsets[LVGL_PORT_EXTRA_POOL_MAX_COUNT + 1UL]; /**< 每条 allocator red-zone 在 `s_lvgl_extra_heap` 内的固定偏移；只在初始化期写入。 */
static uint8_t s_lvgl_extra_pool_count; /**< 当前成功注册到 LVGL 内存分配器的扩展池数；初始化后只读，必须等于目标数量才能宣布生产环境内存分配器健康。 */
static uint16_t s_lvgl_pool_guard_count; /**< 当前已建立的 red-zone 数；完整初始化应为 pool 数 + 1。 */
static uint8_t s_lvgl_pool_guard_last_bad = 0xFFU; /**< 最近一次发现损坏的 guard 编号；0xFF 表示从未发现。 */
static uint32_t s_lvgl_pool_guard_failures; /**< 启动以来固定 red-zone 检查累计失败次数；非零即表示 allocator pool 边界被越界写。 */
static LVGL_PortInitStatus s_init_status; /**< 公开初始化状态码的内部权威副本；只有完整生产环境默认策略应用并自检成功后才允许置为 `LVGL_PORT_INIT_OK`。 */
static LVGL_PortMemoryInfo s_mem_info; /**< 最近一次初始化/内存探测形成的内存分配器、WT MPU 与扩展池诊断快照；不参与实时绘制决策。 */
static LVGL_PortStats s_stats; /**< 移植层运行期累计统计；记录定时器、刷新提交、DMA2D、直接/Ultra 等诊断数据，主要由主循环上下文更新。 */
static lv_display_t *s_display; /**< 本移植层创建并持有的唯一 LVGL 显示对象指针；刷新提交回调、定时器钩子和待处理刷新提交都以它作为对象身份校验。 */
static uint8_t s_initialized; /**< 内部表示 LVGL 显示/移植层主体已经建立；可能在“核心已建但生产环境后置自检失败”的粘滞状态仍为 1，因此公开 API 不直接等同于它。 */
/* 仅表示已经安全调用过 lv_init()；失败路径不得访问未初始化 LVGL。 */
static uint8_t s_core_initialized; /**< 仅表示 `lv_init()` 已安全执行过；用于失败路径防止重复调用 LVGL 核心初始化，不能作为业务可用状态。 */
/* 只有通过 lv_mem_test() 后才允许 lv_mem_monitor()；避免损坏内存分配器的失败路径继续遍历堆。 */
static uint8_t s_allocator_ready; /**< 只有 `lv_mem_test()` 已通过才置 1；为 0 时禁止继续 `lv_mem_monitor()` 遍历可能已损坏的 TLSF 堆。 */
static uint8_t s_active; /**< 移植层当前是否允许推进 `lv_timer_handler()`；独立使用初始化成功后默认 1，多渲染器应用层在其它页面占用面板时通过内部 API 暂停。 */
static uint8_t s_flush_waiting; /**< LVGL 已产生一帧刷新提交、但 LCD BSP 尚未接受时置 1；该状态下源绘制缓冲必须保持不变，服务只重试提交。 */
static const void *s_pending_pixels; /**< 与 `s_flush_waiting` 配对的待处理 RGB565 绘制-缓冲区首地址；仅借用 LVGL 缓冲区，不拥有其存储。 */
/* 每次 lv_timer_handler() 只允许对原生 DMA2D 粘滞标志记账一次。 */
static uint8_t s_native_status_captured; /**< 当前一次 `lv_timer_handler()` 是否已经采样过原生 DMA2D 粘滞标志；防止刷新提交路径与处理函数尾部重复计数同一硬件活动。 */
/* 只用于把整帧桥接 CPU 周期准确归属到 lv_timer_handler 内/外，不改变调度。 */
static uint8_t s_inside_timer_handler; /**< 当前执行点是否位于 `lv_timer_handler()` 调用内部；仅用于把桥接 CPU 周期正确归因到处理函数内/外，不改变功能路径。 */
/* 阶段-7：对 LVGL 公开动画/显示刷新定时器工作器做轻量包装。包装器仍直接调用
 * `lv_anim_refr_now()` / `lv_display_refr_timer()` 保持原生语义；只有残余开销性能分析启用时才额外读取 DWT 周期。 */
static lv_timer_t *s_anim_timer; /**< LVGL 内部动画定时器的句柄；安装阶段-7 包装钩子后保存，用于周期调整和残差性能分析。 */
static lv_timer_t *s_refr_timer; /**< LVGL 显示刷新定时器句柄；与动画定时器同步调整生产环境节拍，避免调度器仍被默认周期限制。 */
static uint8_t s_timer_profile_hook_ready; /**< 动画/refr 两个定时器包装器是否已成功安装；初始化门禁要求该钩子完整建立。 */

typedef struct {
    uintptr_t start; /**< 不可变 DMA2D 源区间首地址，包含该地址。 */
    uintptr_t end;   /**< 不可变 DMA2D 源区间尾地址的后一字节，即半开区间 `[start,end)`。 */
} LVGL_PortImmutableRange;

static LVGL_PortDma2dOptimization s_dma2d_opt; /**< 当前 DMA2D 历史实验策略的内部配置快照；生产环境默认保持原生，基准测试可临时覆盖后恢复。 */
static LVGL_PortImmutableRange s_dma2d_immutable[LVGL_PORT_DMA2D_IMMUTABLE_MAX_RANGES]; /**< 已登记“CPU 不再修改、可供 DMA2D 安全读取”的源像素地址区间表；直接/精灵图快路径只接受这些范围内的源。 */
static lv_draw_unit_t *s_dma2d_unit; /**< LVGL 9.5 已创建的原生 DMA2D 绘制单元指针；只包装其评估器/分派，不复制或重新创建渲染器。 */
static int32_t (*s_dma2d_original_evaluate)(lv_draw_unit_t *draw_unit, lv_draw_task_t *task); /**< 安装移植层包装器前保存的 LVGL DMA2D 原始评估器；任何不满足专用合同的任务必须原样委托给它。 */
static int32_t (*s_dma2d_original_dispatch)(lv_draw_unit_t *draw_unit, lv_layer_t *layer); /**< 安装移植层包装器前保存的 LVGL DMA2D 原始分派；通用生产环境任务最终仍通过该原生实现执行。 */
static lv_draw_unit_t *s_sw_unit; /**< LVGL 软件绘制单元指针；仅残余开销性能分析器包装时使用，普通产品绘制语义不改变。 */
static int32_t (*s_sw_original_dispatch)(lv_draw_unit_t *draw_unit, lv_layer_t *layer); /**< 软件绘制单元原始分派回调；性能分析器结束后恢复，并用于包装器内部调用真实原生工作器。 */
static uint8_t s_residual_profile_enabled; /**< 是否启用阶段-7/8 残余开销性能分析；只影响 DWT 记账，不应改变实际渲染结果。 */
/* 阶段-9/20：仅 FULL 渲染使用的无效区域更新批处理。`LVGL_Port_Init()` 会在生产环境中默认启用；
 * 历史基准测试为了 A/B 对比可以临时覆盖，但结束时必须恢复产品默认值。 */
static uint8_t s_anim_invalidation_batch_enabled; /**< FULL 渲染动画无效区域更新批处理开关；生产环境默认启用，静态页面或非 FULL 模式会自动退回原生。 */
/* 阶段-12：仅拦截一个经过严格识别的合成 LVGL 图像任务，并把它展开为多次 ARGB8888->RGB565 直接混合。 */
static uint8_t s_direct_rgb565_batch_enabled; /**< 阶段-12 合成标记的直接-RGB565 分派是否启用；普通业务任务不受影响。 */
static uint8_t s_direct_rgb565_disable_pending; /**< Direct 合成器在 draw-dispatch 内失败后置 1；必须等 `lv_timer_handler()` 完整退出后再改绘制单元 callback，避免调度器重入/半帧状态切换。 */
static const void *s_direct_rgb565_marker_src; /**< 用于唯一识别合成标记图像任务的源地址；必须与绘制任务精确匹配才允许进入直接路径。 */
static const LVGL_PortArgb8888Sprite *s_direct_rgb565_sprites; /**< 当前直接合成器使用的精灵图命令数组首地址；数组本身由演示/基准测试 CPU 持有，本移植层只在同步绘制中借用。 */
static uint32_t s_direct_rgb565_sprite_count; /**< `s_direct_rgb565_sprites` 中有效命令数；压力产品合同为 128，0 表示未绑定。 */
/* 阶段-12 最大：对已经验证的静态无限循环反向动画，在内部正/反向 segment 重启之间保持 `start_cb_called` 状态，
 * 让 LVGL 跳过已证明冗余的 `remove_concurrent_anims()` 动画-列表扫描。 */
static uint8_t s_anim_fast_restart_enabled; /**< 阶段-12 快速重启是否启用；仅在完整固定动画合同成立时跳过冗余 concurrent 扫描。 */
static uint16_t s_anim_fast_restart_expected_count; /**< 快速重启验证期望的运行中动画总数；用于证明列表所有权/形态未改变。 */
/* 阶段-13 Ultra：针对固定压力动画列表的合同专用工作器。363 个真实 `lv_anim_t` 仍全部存在、仍由本工作器更新；
 * 只移除在该固定合同下已经证明不需要的通用生命周期防御和列表反复扫描开销。 */
static uint8_t s_anim_ultra_enabled; /**< 是否请求阶段-13 Ultra 工作器；真正执行还必须同时满足 `s_anim_ultra_contract_valid`。 */
static uint8_t s_anim_ultra_contract_valid; /**< 最近一次完整动画-列表验证结果是否仍有效；LVGL 标记列表 changed 后会失效并触发重新验证。 */
static uint16_t s_anim_ultra_expected_count; /**< Ultra 合同要求的动画数；压力产品路径固定为 363，用于拒绝任何结构漂移。 */
/* 阶段-12 最大：阶段-11 缩短刷新工作后，利用截止时刻门控避免主循环产生数百万次“没有定时器到期”的空 `lv_timer_handler()` 调用。 */
static uint8_t s_timer_deadline_gating_enabled; /**< 是否按照 `lv_timer_handler()` 返回的 next-due 截止时刻跳过空轮询；待处理刷新提交仍每轮服务推进。 */
static uint8_t s_timer_deadline_valid; /**< `s_timer_deadline_tick` 当前是否保存了可用截止时刻；失效时下一次服务必须立即调用处理函数重新获取。 */
static uint32_t s_timer_deadline_tick; /**< 下一次允许/需要调用 `lv_timer_handler()` 的 HAL tick，单位 ms；使用无符号 wrap-safe 比较。 */
/* 阶段-12 最大：把动画定时器与显示刷新定时器的周期同时缩短，消除默认约 30 FPS 调度器上限。
 * LVGL 9.5 启动时二者都以 `LV_DEF_REFR_PERIOD` 创建；生产环境最终采用真机验证过的 15 ms 节拍。 */
static uint8_t s_high_rate_timers_enabled; /**< 是否把动画/refr 定时器设置为高频生产环境节拍；关闭时恢复 LVGL 默认周期。 */
static uint32_t s_high_rate_timer_period_ms; /**< 高频动画/refr 定时器的目标周期，单位 ms；生产环境固定为已验证的 15 ms。 */
/* 阶段-14/20：把 LCD 的两块线序帧缓冲组织成单深度生产者/消费者队列，使帧 N+1 的 DMA2D 桥接
 * 可以与帧 N 的 SPI5 DMA 并行。`LVGL_Port_Init()` 在生产环境中默认启用；基准测试可临时覆盖以做历史 A/B。 */
static uint8_t s_wire_present_pipeline_enabled; /**< 是否启用 LCD 双线序帧缓冲单深度生产者/消费者流水线；生产环境默认开启。 */
/* 所有通用生产环境默认策略都由 `LVGL_Port_Init()` 自己应用，而不是依赖应用层/演示 glue。
 * 这样以后业务层重构时，普通界面也不会因为忘记某个额外设置接口而意外丢失已经验证的通用性能优化。 */
static uint8_t s_production_defaults_configured; /**< 通用生产环境默认策略是否已经由移植层成功应用；健康状态自检会把未配置视为失败。 */
static uint32_t s_production_apply_failures; /**< 启动阶段应用生产环境默认策略失败的累计次数；正常发布运行应始终为 0。 */
/* 阶段-8：仅在包装后的 LVGL 动画定时器正在执行时为真。演示的回调/路径性能分析器依赖这个防护，
 * 从而把场景构建/周期重建阶段 `early_apply` 触发的回调排除在“真实动画帧 CPU”之外。 */
static uint8_t s_inside_anim_timer_profile; /**< 当前是否正处于包装后的动画定时器性能分析区间；演示只在此期间累计执行/路径 DWT 周期。 */
/* 阶段-11 可选基准测试合成器回调；本 tick 的全部动画回调执行完后才调用，保证读取的是最新精灵图状态。 */
static LVGL_PortAnimationPostCallback s_anim_post_cb; /**< 可选的动画-通过后同步回调；阶段-11/12 合成器用它在刷新前生成最新精灵图表示。 */
static uint8_t s_dma2d_profile_active; /**< 残余开销性能分析器当前是否正计量一笔 DMA2D 分派；用于配对开始/结束 DWT 周期。 */
static uint32_t s_dma2d_profile_active_started_cycles; /**< 当前被性能分析器包围的 DMA2D 分派起始 DWT CYCCNT 快照。 */

static int32_t lvgl_dma2d_threshold_evaluate(lv_draw_unit_t *draw_unit, lv_draw_task_t *task);
static int32_t lvgl_dma2d_counting_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer);
static int32_t lvgl_dma2d_direct_marker_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer);
static int32_t lvgl_dma2d_cache_aware_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer);
static int32_t lvgl_sw_profile_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer);
static int32_t lvgl_dma2d_profile_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer);
static void lvgl_dma2d_refresh_draw_unit_callbacks(void);
static void lvgl_anim_timer_proxy(lv_timer_t *timer);
static void lvgl_refr_timer_proxy(lv_timer_t *timer);
static void lvgl_anim_advance_once(void);
static void lvgl_anim_run_stock_or_batched(void);
static uint8_t lvgl_install_timer_profile_hooks(void);
static uint8_t lvgl_anim_fast_restart_arm(void);
static uint8_t lvgl_anim_ultra_validate(void);
static uint8_t lvgl_anim_ultra_refr_now(void);
static void lvgl_direct_rgb565_request_safe_disable(void);
static void lvgl_apply_deferred_specialized_fallbacks(void);

/*
 * 阶段-5B 不再依赖 armlink $Sub$$/$Super$$。实板阶段-5 已证明：虽然本文件自己的
 * lv_draw_dma2d_clean_cache() 探针能被替换机制拦截，LVGL Pack 内填充/img 在 LTO 下的
 * 清理调用不会经过该符号，导致真实基准测试清理/skip 统计全为 0。
 *
 * 新方案只替换已经由 lv_init() 创建的 DMA2D 绘制单元分派回调：
 * - 普通任务继续调用 LVGL 9.5 原生填充/img 辅助函数；
 * - 只有“已注册不可变源 + WT 目标”的 variable 类型图像走本地等价 DMA2D 快速路径，
 *   精确跳过原生的目标/源预清理；
 * - DMA2D 完成后的后置失效仍保留原生语义。
 *
 * 因此该路径不依赖链接器重定向，也不要求修改 CMSIS-Pack 内的 LVGL 源文件。
 */


/**
 * @brief 精确推进一次动画 engine，然后执行可选的“动画后合成器”回调。
 * @details 只有已经验证且当前仍成立的固定动画-列表合同允许使用 Ultra；其它情况运行 LVGL 9.5 原生工作器。
 *          如果 Ultra 在执行任何 callback 前发现合同不成立，会在同一个 tick 回退原生工作器；
 *          如果 callback 已经推进过动画后才发现链表变化，则当前 tick 视为已消费并停用 Ultra，下一 tick 再回原生，避免双推进。
 */
static void lvgl_anim_advance_once(void)
{
    /* 必须快照“进入本 tick 时是否请求 Ultra”。Ultra 工作器可以在执行回调后发现动画链发生变化并自行停用；
     * 此时当前 tick 已经部分/完整推进，绝不能因为 `s_anim_ultra_enabled` 被清零又立刻运行一次 stock worker，造成双推进。 */
    uint8_t ultra_requested = s_anim_ultra_enabled;
    /* `ultra_tick_consumed` 只回答“本 tick 是否已经由 Ultra 消费”。0 表示任何 exec callback 尚未执行，
     * 调用者可以安全地在同一 tick 运行 stock worker；1 也包含“推进后发现运行期合同变化”的安全中止。 */
    uint8_t ultra_tick_consumed = ultra_requested ? lvgl_anim_ultra_refr_now() : 0U;

    if (!ultra_requested || !ultra_tick_consumed) {
        lv_anim_refr_now();
        if (s_anim_fast_restart_enabled) (void)lvgl_anim_fast_restart_arm();
    }
    if (s_anim_post_cb != NULL) s_anim_post_cb();
}

/**
 * @brief 推进一次全部动画，并在 FULL 渲染模式下按需批处理无效区域更新。
 * @details 生产环境只有在至少存在一条运行中动画时才启用批处理，因此静态界面完全保持原生行为。
 *          FULL 模式下，动画通过期间暂时抑制逐对象无效区域更新记账，结束后用一次整屏无效区域更新取代；
 *          动画的路径/执行、时间、对象状态更新语义全部保持不变。
 */
static void lvgl_anim_run_stock_or_batched(void)
{
    /* 局部变量：`screen`：当前 LVGL 活动屏幕指针；对象生命周期仍由 LVGL 管理。 */
    lv_obj_t *screen;

    if (!s_anim_invalidation_batch_enabled || lv_anim_count_running() == 0U) {
        lvgl_anim_advance_once();
        return;
    }

    /* 该优化只在 FULL 渲染、且当前移植层明确拥有显示无效区域更新状态控制权时成立；其它模式一律走原生。 */
    if (s_display == NULL || lv_display_get_render_mode(s_display) != LV_DISPLAY_RENDER_MODE_FULL ||
        !lv_display_is_invalidation_enabled(s_display)) {
        ++s_stats.anim_invalidation_batch_fallbacks;
        lvgl_anim_advance_once();
        return;
    }

    screen = lv_display_get_screen_active(s_display);
    if (screen == NULL) {
        ++s_stats.anim_invalidation_batch_fallbacks;
        lvgl_anim_advance_once();
        return;
    }

    ++s_stats.anim_invalidation_batch_calls;
    lv_display_enable_invalidation(s_display, false);
    lvgl_anim_advance_once();
    lv_display_enable_invalidation(s_display, true);

    /* FULL 渲染本来就会重绘整屏，因此动画通过后补一次整屏无效区域更新能保持完全相同的可见语义。 */
    lv_obj_invalidate(screen);
    ++s_stats.anim_invalidation_batch_full_invalidates;
}

/**
 * @brief 包装 LVGL 动画定时器回调：保持原动画语义，并按需加入无效区域更新批处理与 DWT 统计。
 * @param timer LVGL 定时器对象；代理函数只读取其回调上下文，不接管对象生命周期。
 */
static void lvgl_anim_timer_proxy(lv_timer_t *timer)
{
    /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
    uint32_t start_cycles = 0U;
    /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
    uint32_t cycles;

    (void)timer; /* LVGL 9.5 原始 `anim_timer` 本身不会使用传入的定时器参数；包装器保留该 ABI 只是为了接入定时器回调。 */
    if (!s_residual_profile_enabled) {
        lvgl_anim_run_stock_or_batched();
        return;
    }

    start_cycles = DWT->CYCCNT;
    s_inside_anim_timer_profile = 1U;
    lvgl_anim_run_stock_or_batched();
    s_inside_anim_timer_profile = 0U;

    cycles = DWT->CYCCNT - start_cycles;
    ++s_stats.anim_timer_profile_calls;
    s_stats.anim_timer_profile_cycles += (uint64_t)cycles;
    if (cycles > s_stats.anim_timer_profile_cycles_max) s_stats.anim_timer_profile_cycles_max = cycles;
}

/**
 * @brief 包装 LVGL 显示刷新定时器回调，在残余开销性能分析器开启时记录刷新顶层 CPU 周期。
 * @param timer LVGL 定时器对象；代理函数只读取其回调上下文，不接管对象生命周期。
 */
static void lvgl_refr_timer_proxy(lv_timer_t *timer)
{
    /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
    uint32_t start_cycles = 0U;
    /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
    uint32_t cycles;

    if (s_residual_profile_enabled) start_cycles = DWT->CYCCNT;
    lv_display_refr_timer(timer);
    if (!s_residual_profile_enabled) return;

    cycles = DWT->CYCCNT - start_cycles;
    ++s_stats.refr_timer_profile_calls;
    s_stats.refr_timer_profile_cycles += (uint64_t)cycles;
    if (cycles > s_stats.refr_timer_profile_cycles_max) s_stats.refr_timer_profile_cycles_max = cycles;
}

/**
 * @brief 定位 LVGL 动画/刷新定时器，并把回调安全替换为移植层的透明代理。
 * @return 1 表示动画/刷新两个定时器包装回调均已安装；0 表示所需定时器尚未创建，移植层不应进入生产环境就绪。
 */
static uint8_t lvgl_install_timer_profile_hooks(void)
{
    s_anim_timer = lv_anim_get_timer();
    s_refr_timer = (s_display != NULL) ? lv_display_get_refr_timer(s_display) : NULL;
    if (s_anim_timer == NULL || s_refr_timer == NULL) return 0U;

    /* 两个包装器都直接调用 LVGL 公开原生工作器，因此不依赖私有定时器 ABI，也不需要从 Pack 内恢复原始静态 `anim_timer` 回调地址。
     * 这样对 LVGL 9.5 的耦合只落在公开行为和已显式包含的内部绘制单元 ABI 上。 */
    lv_timer_set_cb(s_anim_timer, lvgl_anim_timer_proxy);
    lv_timer_set_cb(s_refr_timer, lvgl_refr_timer_proxy);
    s_timer_profile_hook_ready = 1U;
    return 1U;
}

/**
 * @brief 执行允许自然回绕的 32 位诊断计数累加；基准测试通过无符号差值读取窗口增量。
 * @param value 当前 32 位诊断计数器值；允许已经发生过自然回绕。
 * @param add 本次要累加的无符号增量；超过 32 位的高位会按无符号整数规则自然丢弃。
 * @return `value + add` 的低 32 位结果；允许按 C 无符号整数规则自然回绕。
 */
static uint32_t lvgl_u32_add_wrap(uint32_t value, uint64_t add)
{
    /* 诊断计数器允许 uint32_t 自然回绕；基准测试用无符号差值，因此长时间运行后仍可测窗口增量。 */
    return value + (uint32_t)add;
}

/**
 * @brief 判断给定源地址区间是否完整落在已登记的不可变 DMA2D 只读范围内。
 * @param address 待检查/登记内存区间首地址。
 * @param length 连续区间长度，单位字节。
 * @return 1 表示 `[address, address+length)` 完整包含在某个已登记的不可变 DMA2D 源区间中；0 表示未命中或参数非法。
 */
static uint8_t lvgl_dma2d_is_immutable_source(const void *address, size_t length)
{
    /* 局部变量：`start`：待查询地址区间的首地址整数值；与已登记不可变范围做半开区间包含判定。 */
    uintptr_t start = (uintptr_t)address;
    /* 局部变量：`end`：待登记不可变 DMA2D 源区间的尾后地址；由 `start+length` 得到且先检查地址回绕。 */
    uintptr_t end;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    if (address == NULL || length == 0U || (uintptr_t)length > (UINTPTR_MAX - start)) return 0U;
    end = start + (uintptr_t)length;
    for (i = 0U; i < s_dma2d_opt.immutable_range_count; ++i) {
        if (start >= s_dma2d_immutable[i].start && end <= s_dma2d_immutable[i].end) return 1U;
    }
    return 0U;
}

/**
 * @brief 计算绘制任务的实际 clip 交集面积，并对异常/超大结果做安全饱和。
 * @param task 当前待评估/执行的 LVGL 绘制任务；允许为 NULL 的函数会显式防御。
 * @return 当前任务与裁剪区交集的像素数量；空任务/空交集返回 0，超过 32 位范围时饱和到 `UINT32_MAX`。
 */
static uint32_t lvgl_dma2d_task_pixels(const lv_draw_task_t *task)
{
    /* 局部变量：`x1`：矩形/裁剪区左边界 X 坐标。 */
    int32_t x1;
    /* 局部变量：`y1`：矩形/裁剪区上边界 Y 坐标。 */
    int32_t y1;
    /* 局部变量：`x2`：矩形/裁剪区右边界 X 坐标。 */
    int32_t x2;
    /* 局部变量：`y2`：矩形/裁剪区下边界 Y 坐标。 */
    int32_t y2;
    /* 局部变量：`pixels`：当前任务/区域覆盖的像素数量。 */
    uint64_t pixels;

    if (task == NULL) return 0U;
    x1 = (task->area.x1 > task->clip_area.x1) ? task->area.x1 : task->clip_area.x1;
    y1 = (task->area.y1 > task->clip_area.y1) ? task->area.y1 : task->clip_area.y1;
    x2 = (task->area.x2 < task->clip_area.x2) ? task->area.x2 : task->clip_area.x2;
    y2 = (task->area.y2 < task->clip_area.y2) ? task->area.y2 : task->clip_area.y2;
    if (x2 < x1 || y2 < y1) return 0U;
    pixels = (uint64_t)(uint32_t)(x2 - x1 + 1) * (uint64_t)(uint32_t)(y2 - y1 + 1);
    return (pixels > UINT32_MAX) ? UINT32_MAX : (uint32_t)pixels;
}

/**
 * @brief 在保留 LVGL 原生评估器结果的前提下，对历史基准测试的小任务阈值策略做二次筛选。
 * @param draw_unit LVGL 绘制单元指针；必须是安装钩子时确认的对应渲染器。
 * @param task 当前待评估/执行的 LVGL 绘制任务；允许为 NULL 的函数会显式防御。
 * @return 保留原生 DMA2D 评估器的评分/拒绝结果；仅当历史基准测试阈值策略命中时把可执行任务降为拒绝。
 */
static int32_t lvgl_dma2d_threshold_evaluate(lv_draw_unit_t *draw_unit, lv_draw_task_t *task)
{
    /* 局部变量：`result`：本函数准备返回或继续判定的中间结果。 */
    int32_t result;
    /* 局部变量：`pixels`：当前任务/区域覆盖的像素数量。 */
    uint32_t pixels;
    /* 局部变量：`threshold`：当前任务是否值得走硬件快路径的像素阈值；0 表示该类型不做阈值过滤。 */
    uint32_t threshold = 0U;
    /* 局部变量：`reject`：当前任务是否因低于阈值而拒绝 DMA2D 的布尔标志。 */
    uint8_t reject = 0U;

    if (s_dma2d_original_evaluate == NULL) return 0;
    result = s_dma2d_original_evaluate(draw_unit, task);

    /* LVGL 9.5 STM32 DMA2D 评估器只有在真正 eligible 时才写 id=5/评分=0。 */
    if (task == NULL || task->preferred_draw_unit_id != LVGL_PORT_DMA2D_DRAW_UNIT_ID ||
        task->preference_score != 0) return result;

    ++s_stats.native_dma2d_tasks_eligible;
    if ((s_dma2d_opt.flags & LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD) == 0U) return result;

    pixels = lvgl_dma2d_task_pixels(task);
    if (task->type == LV_DRAW_TASK_TYPE_FILL) {
        threshold = s_dma2d_opt.fill_min_pixels;
        if (threshold != 0U && pixels < threshold) {
            ++s_stats.native_dma2d_threshold_reject_fill;
            reject = 1U;
        }
    } else if (task->type == LV_DRAW_TASK_TYPE_IMAGE) {
        threshold = s_dma2d_opt.image_min_pixels;
        if (threshold != 0U && pixels < threshold) {
            ++s_stats.native_dma2d_threshold_reject_image;
            reject = 1U;
        }
    }

    if (reject) {
        s_stats.native_dma2d_threshold_reject_pixels =
            lvgl_u32_add_wrap(s_stats.native_dma2d_threshold_reject_pixels, pixels);
        /* DMA2D 是绘制单元列表头，后面的 SW 评估器会看到评分=100 并正常接管。 */
        task->preference_score = 100;
        task->preferred_draw_unit_id = LV_DRAW_UNIT_NONE;
    }
    return result;
}

/**
 * @brief 记录一笔真正由原生 DMA2D 绘制单元启动的任务。
 * @param task 当前 LVGL 绘制任务；函数只读取任务类型和绘制描述符，不接管其生命周期或释放权。
 */
static void lvgl_dma2d_record_transfer(const lv_draw_task_t *task)
{
    /* 局部变量：`pixels`：当前任务/区域覆盖的像素数量。 */
    uint32_t pixels;

    if (task == NULL) return;
    pixels = lvgl_dma2d_task_pixels(task);
    ++s_stats.native_dma2d_transfers;
    s_stats.native_dma2d_transfer_pixels = lvgl_u32_add_wrap(s_stats.native_dma2d_transfer_pixels, pixels);

    if (task->type == LV_DRAW_TASK_TYPE_FILL) {
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        const lv_draw_fill_dsc_t *dsc = (const lv_draw_fill_dsc_t *)task->draw_dsc;
        if (dsc != NULL && dsc->opa >= LV_OPA_MAX) ++s_stats.native_dma2d_transfer_r2m;
        else ++s_stats.native_dma2d_transfer_blend;
    } else if (task->type == LV_DRAW_TASK_TYPE_IMAGE) {
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        const lv_draw_image_dsc_t *dsc = (const lv_draw_image_dsc_t *)task->draw_dsc;
        if (dsc != NULL && dsc->opa >= LV_OPA_MAX && !lv_color_format_has_alpha(dsc->header.cf))
            ++s_stats.native_dma2d_transfer_pfc;
        else
            ++s_stats.native_dma2d_transfer_blend;
    }
}

/**
 * @brief 包装原生 DMA2D 分派，仅统计真正被该绘制单元接管的任务，不改变分派行为。
 * @details threshold-only 使用；缓存感知使用下面的本地分派，因此不需要双重包装。
 * @param draw_unit 当前 LVGL 绘制单元；本函数只借用，不改变其对象生命周期。
 * @param layer 当前 LVGL 绘制图层；缓冲区所有权仍由 LVGL 调度器管理。
 */
static int32_t lvgl_dma2d_counting_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer)
{
    /* 局部变量：`dma2d`：把通用 LVGL 绘制单元指针解释为 DMA2D 单元，以便读取其当前 `task_act`；对象仍由 LVGL 全局绘制调度器拥有。 */
    lv_draw_dma2d_unit_t *dma2d = (lv_draw_dma2d_unit_t *)draw_unit;
    /* 局部变量：`before`：调用原始 DMA2D 分派前的 `task_act` 指针快照；用于判断本次分派是否真正接管了一个新任务。 */
    lv_draw_task_t *before;
    /* 局部变量：`after`：原始 DMA2D 分派返回后的 `task_act` 指针；与 `before` 比较后更新诊断计数，不取得任务所有权。 */
    lv_draw_task_t *after;
    /* 局部变量：`result`：本函数准备返回或继续判定的中间结果。 */
    int32_t result;

    if (s_dma2d_original_dispatch == NULL || dma2d == NULL) return LV_DRAW_UNIT_IDLE;
    before = dma2d->task_act;
    result = s_dma2d_original_dispatch(draw_unit, layer);
    after = dma2d->task_act;

    if (result != LV_DRAW_UNIT_IDLE && after != NULL && after != before) lvgl_dma2d_record_transfer(after);
    return result;
}

/**
 * @brief 对两个 32 位无符号尺寸做乘法并拒绝回绕。
 * @param a 第一个乘数。
 * @param b 第二个乘数。
 * @param result 成功时接收乘积。
 * @return 1 表示乘积可由 uint32_t 精确表示；0 表示参数非法或乘法会溢出。
 */
static uint8_t lvgl_u32_mul_checked(uint32_t a, uint32_t b, uint32_t *result)
{
    if (result == NULL || (a != 0U && b > (UINT32_MAX / a))) return 0U;
    *result = a * b;
    return 1U;
}

/**
 * @brief 在调用 LVGL 的 stride helper 前证明其 32 位内部算术不会回绕，并验证返回值未因对齐上取整而回绕。
 * @details LVGL 9.5 的 `lv_draw_buf_width_to_stride()` 接收/返回 uint32_t，并先计算 `width*bpp`。
 *          对正常屏幕尺寸这从不构成问题，但损坏的 layer/image 元数据可能让该乘法先发生无符号回绕。
 *          Production fast-path 在任何 DMA2D/指针运算前必须 fail closed，因此先用 64 位位数证明
 *          `width*bpp+7` 可由 uint32_t 表示，再调用官方 helper，并要求最终 stride 不小于最小行字节数。
 * @param width 行宽，单位像素。
 * @param cf LVGL 颜色格式。
 * @param stride 成功时接收 LVGL 对齐后的行跨度，单位字节。
 * @return 1=官方 stride 计算在当前输入上可安全使用；0=参数/格式非法或任一步会回绕。
 */
static uint8_t lvgl_draw_buf_stride_checked(uint32_t width, lv_color_format_t cf, uint32_t *stride)
{
    uint32_t raw_stride;
    uint32_t min_bytes;
    uint32_t bpp;
    uint64_t bits;

    if (stride == NULL || width == 0U) return 0U;
    bpp = (uint32_t)lv_color_format_get_bpp(cf);
    if (bpp == 0U) return 0U;

    bits = (uint64_t)width * (uint64_t)bpp;
    if (bits > ((uint64_t)UINT32_MAX - 7ULL)) return 0U;
    min_bytes = (uint32_t)((bits + 7ULL) >> 3);
    if (min_bytes == 0U) return 0U;

    raw_stride = lv_draw_buf_width_to_stride(width, cf);
    /* LV_DRAW_BUF_STRIDE_ALIGN 的上取整若在未来配置中导致 uint32_t 回绕，结果一定会小于未对齐的最小行字节。 */
    if (raw_stride < min_bytes) return 0U;
    *stride = raw_stride;
    return 1U;
}

/** @return 1=宽高可由 STM32H743 DMA2D_NLR 的 PL/NL 字段无损表示；0=空尺寸或字段会截断。 */
static uint8_t lvgl_dma2d_dimensions_valid(uint32_t width, uint32_t height)
{
    return (uint8_t)(width > 0U && height > 0U &&
                     width <= LVGL_PORT_DMA2D_MAX_PIXELS_PER_LINE &&
                     height <= LVGL_PORT_DMA2D_MAX_LINES);
}

/**
 * @brief 验证一笔 STM32H743 DMA2D 矩形及 line-offset 都能被真实寄存器字段无损表示。
 * @param width 有效像素宽度。
 * @param height 有效行数。
 * @param stride_bytes 相邻两行首地址跨度，单位字节。
 * @param pixel_bytes 当前输入/输出格式单像素字节数。
 * @param line_offset 成功时接收硬件 line offset（单位像素）。
 * @return 1=PL/NL/offset/stride 全部可表示；0=任一字段会截断或参数非法。
 */
static uint8_t lvgl_dma2d_geometry_checked(uint32_t width, uint32_t height, uint32_t stride_bytes,
                                           uint32_t pixel_bytes, uint32_t *line_offset)
{
    uint32_t line_pixels;
    uint32_t offset;

    if (line_offset == NULL || pixel_bytes == 0U || !lvgl_dma2d_dimensions_valid(width, height) ||
        (stride_bytes % pixel_bytes) != 0U) return 0U;

    line_pixels = stride_bytes / pixel_bytes;
    if (line_pixels < width) return 0U;
    offset = line_pixels - width;
    if (offset > LVGL_PORT_DMA2D_MAX_LINE_OFFSET) return 0U;
    *line_offset = offset;
    return 1U;
}

/**
 * @brief 安全计算二维像素坐标相对首地址的字节偏移。
 * @details 使用 size_t 分别验证 row*stride、column*pixel_bytes 和最终相加，避免 32 位 Cortex-M 上
 *          malformed image/sprite 元数据在真正做指针运算前回绕。
 * @param row 行索引。
 * @param stride 行跨度，单位字节。
 * @param column 列索引。
 * @param pixel_bytes 每像素字节数。
 * @param offset 成功时接收字节偏移。
 * @return 1 表示所有乘加都可由 size_t 表示；0 表示会溢出或输出指针为空。
 */
static uint8_t lvgl_size_offset_2d(uint32_t row, uint32_t stride, uint32_t column,
                                   uint32_t pixel_bytes, size_t *offset)
{
    size_t row_bytes;
    size_t column_bytes;

    if (offset == NULL) return 0U;
    if (row != 0U && (size_t)stride > (SIZE_MAX / (size_t)row)) return 0U;
    row_bytes = (size_t)row * (size_t)stride;
    if (column != 0U && (size_t)pixel_bytes > (SIZE_MAX / (size_t)column)) return 0U;
    column_bytes = (size_t)column * (size_t)pixel_bytes;
    if (column_bytes > (SIZE_MAX - row_bytes)) return 0U;
    *offset = row_bytes + column_bytes;
    return 1U;
}

/**
 * @brief 不调用 `lv_area_get_width/height()`，直接用 64 位中间值验证 LVGL area 的正尺寸。
 * @details Cortex-M 上 `lv_coord_t` 为有符号 32 位时，损坏/畸形 area 的 `x2-x1+1` 可能先发生
 *          signed-overflow UB。Production 正常坐标很小，但 fast-path 仍应在碰 DMA2D/指针之前 fail closed。
 * @param area 待验证区域。
 * @param width 成功时接收正宽度。
 * @param height 成功时接收正高度。
 * @return 1=宽高都可由 uint32_t 精确表示；0=空/倒置/溢出或参数非法。
 */
static uint8_t lvgl_area_dimensions_u32(const lv_area_t *area, uint32_t *width, uint32_t *height)
{
    int64_t w;
    int64_t h;

    if (area == NULL || width == NULL || height == NULL) return 0U;
    w = (int64_t)area->x2 - (int64_t)area->x1 + 1LL;
    h = (int64_t)area->y2 - (int64_t)area->y1 + 1LL;
    if (w <= 0LL || h <= 0LL || (uint64_t)w > UINT32_MAX || (uint64_t)h > UINT32_MAX) return 0U;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return 1U;
}

/**
 * @brief 安全把一个绝对像素坐标换算为某 area 左上角起算的非负 int32 偏移。
 * @details 不直接执行 `x-area->x1`，避免畸形极值坐标在有符号 32 位减法中触发 UB；
 *          同时拒绝超出 `lv_draw_layer_go_to_xy()` int32 参数表达范围的偏移。
 */
static uint8_t lvgl_area_point_offset_i32(const lv_area_t *area, int32_t x, int32_t y,
                                           int32_t *x_offset, int32_t *y_offset)
{
    int64_t dx;
    int64_t dy;

    if (area == NULL || x_offset == NULL || y_offset == NULL) return 0U;
    dx = (int64_t)x - (int64_t)area->x1;
    dy = (int64_t)y - (int64_t)area->y1;
    if (dx < 0LL || dy < 0LL || dx > INT32_MAX || dy > INT32_MAX) return 0U;
    *x_offset = (int32_t)dx;
    *y_offset = (int32_t)dy;
    return 1U;
}

/**
 * @brief 安全计算二维缓存区域的地址覆盖范围和逐行扫描字节数。
 * @param width_bytes 每行真正有效的像素数据字节数，不含行尾填充。
 * @param height 区域高度，单位为行。
 * @param stride 相邻两行首地址之间的跨度，单位为字节。
 * @param footprint 输出参数；返回从首字节到最后一行有效数据末尾的完整地址覆盖字节数。
 * @param scan 输出参数；返回按照完整行跨度扫描时涉及的总字节数。
 * @return 1 表示所有乘加运算均未溢出且参数有效；0 表示参数非法或尺寸计算会溢出。
 */
static uint8_t lvgl_dma2d_area_bytes(uint32_t width_bytes, uint32_t height, uint32_t stride,
                                    size_t *footprint, size_t *scan)
{
    /* 局部变量：`rows`：除首行外还需要跨越的行数，用于计算二维区域的最后一行地址。 */
    size_t rows;
    /* 局部变量：`span`：当前地址区间、缓存区域或传输范围的跨度；具体单位由紧邻计算决定（地址差或字节数）。 */
    size_t span;

    if (footprint == NULL || scan == NULL || width_bytes == 0U || height == 0U || stride < width_bytes) return 0U;
    rows = (size_t)height - 1U;
    if (rows != 0U && (size_t)stride > (SIZE_MAX / rows)) return 0U;
    span = rows * (size_t)stride;
    if ((size_t)width_bytes > (SIZE_MAX - span)) return 0U;
    *footprint = span + (size_t)width_bytes;
    if ((size_t)stride > (SIZE_MAX / (size_t)height)) return 0U;
    *scan = (size_t)stride * (size_t)height;
    return 1U;
}

/**
 * @brief 由 LVGL 移植层显式建立 DWT 周期计数器依赖，不能再依赖应用层/摄像头 “碰巧先开启 DWT”的副作用。
 * @details 如果 CYCCNT 已经在运行，只确认其可用性而不清零；其它诊断模块可能共享同一个单调递增周期计数器。
 */
static uint8_t lvgl_dwt_ensure_cycle_counter(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    __DSB();
    __ISB();

    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0U) {
        DWT->CYCCNT = 0U;
        DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
        __DSB();
        __ISB();
    }

    return (uint8_t)((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0U);
}

/**
 * @brief 把毫秒超时值换算成 DWT 周期数。
 * @details 使用 64 位中间值进行“频率 × 毫秒 / 1000”换算，既不要求 CPU 频率能被 1000 整除，也避免 32 位中间乘法溢出。
 * @param timeout_ms 超时时长，单位毫秒。
 * @return 对应的 DWT 周期上限；结果超过 32 位时饱和到 `UINT32_MAX`。
 */
static uint32_t lvgl_timeout_cycles_from_ms(uint32_t timeout_ms)
{
    /* 局部变量：`clock_hz`：DWT/CPU 周期换算使用的核心时钟频率，单位 Hz；`SystemCoreClock` 无效时使用板级已知回退频率。 */
    uint32_t clock_hz = (SystemCoreClock != 0U) ? SystemCoreClock : 480000000U;
    /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
    uint64_t cycles = ((uint64_t)clock_hz * (uint64_t)timeout_ms + 999ULL) / 1000ULL;

    if (cycles == 0ULL) return 1U;
    if (cycles > (uint64_t)UINT32_MAX) return UINT32_MAX;
    return (uint32_t)cycles;
}


/** @brief 中止阶段-11 当前同步占用的 DMA2D 传输；仅在合成器已确认错误或超时后调用，用于恢复外设到可再次使用的空闲状态。 */
static void lvgl_batch_dma2d_abort(void)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started;
    /* 局部变量：`timeout_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t timeout_cycles = lvgl_timeout_cycles_from_ms(LVGL_PORT_BATCH_DMA2D_TIMEOUT_MS);

    if ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        MODIFY_REG(DMA2D->CR, DMA2D_CR_ABORT | DMA2D_CR_START, DMA2D_CR_ABORT);
        __DSB();
        started = DWT->CYCCNT;
        while ((DMA2D->CR & DMA2D_CR_START) != 0U) {
            if ((uint32_t)(DWT->CYCCNT - started) > timeout_cycles) {
                __HAL_RCC_DMA2D_FORCE_RESET();
                __DSB();
                __HAL_RCC_DMA2D_RELEASE_RESET();
                __DSB();
                break;
            }
        }
    }
    DMA2D->IFCR = LVGL_PORT_DMA2D_ALL_FLAGS;
}

/**
 * @brief 等待一笔阶段-11 直接合成器 DMA2D 传输完成，并验证硬件完成/错误标志。
 * @details 这里刻意采用同步轮询：合成器发生在显示刷新之前，此刻没有其它有价值的 LVGL CPU 绘制工作可与这笔私有传输重叠。
 *          等待周期单独计入 wait-cycles，和合成器总 wall-time 分开，便于基准测试判断瓶颈究竟是配置/调度还是 DMA2D 传输本身。
 * @param timeout_cycles 已经换算成 DWT 周期的超时上限。
 * @param wait_cycles 输出/累加等待 DMA2D 完成所消耗的 DWT 周期。
 */
static uint8_t lvgl_batch_dma2d_wait(uint32_t timeout_cycles, uint32_t *wait_cycles)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = DWT->CYCCNT;
    /* 局部变量：`isr`：硬件中断状态寄存器的一次快照；先读取再按该快照判断完成/错误标志，避免多次读取时状态变化。 */
    uint32_t isr;

    while ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        isr = DMA2D->ISR;
        if ((isr & LVGL_PORT_DMA2D_ERROR_FLAGS) != 0U ||
            (uint32_t)(DWT->CYCCNT - started) > timeout_cycles) {
            if (wait_cycles != NULL) *wait_cycles = DWT->CYCCNT - started;
            lvgl_batch_dma2d_abort();
            return 0U;
        }
    }

    if (wait_cycles != NULL) *wait_cycles = DWT->CYCCNT - started;
    isr = DMA2D->ISR;
    DMA2D->IFCR = LVGL_PORT_DMA2D_ALL_FLAGS;
    if ((isr & LVGL_PORT_DMA2D_ERROR_FLAGS) != 0U || (isr & DMA2D_FLAG_TC) == 0U) return 0U;
    return 1U;
}

/**
 * @brief 配置、启动并同步等待一笔阶段-11 直接 DMA2D 传输。
 * @details 调用者进入本函数前必须已经取得 DMA2D 所有权；本函数不会在内部抢占其它 DMA2D 使用者。
 * @param conf 本次 DMA2D 传输配置；调用期间只读借用。
 * @param timeout_cycles 已换算为 DWT 周期数的等待上限。
 * @param wait_cycles 可选输出参数；返回本笔传输实际等待的 DWT 周期数。
 * @return 1 表示 DMA2D 正常完成；0 表示输入非法、硬件正忙、超时或检测到 DMA2D 错误标志。
 */
static uint8_t lvgl_batch_dma2d_transfer(const lv_draw_dma2d_configuration_t *conf,
                                         uint32_t timeout_cycles, uint32_t *wait_cycles)
{
    if (conf == NULL || !lvgl_dma2d_dimensions_valid(conf->w, conf->h) ||
        (DMA2D->CR & DMA2D_CR_START) != 0U) return 0U;
    DMA2D->IFCR = LVGL_PORT_DMA2D_ALL_FLAGS;
    lv_draw_dma2d_configure_and_start_transfer(conf);
    return lvgl_batch_dma2d_wait(timeout_cycles, wait_cycles);
}

/**
 * @brief 对透明度填充的 WT 目标直接启动 DMA2D，跳过 LVGL 原生的目标预清理。
 * @return 1=已经启动；0=条件不满足，调用者继续走原生辅助函数。
 * @param task 当前 LVGL 绘制任务；生命周期和释放权仍由 LVGL 渲染器持有。
 * @param dsc 当前 LVGL 填充绘制描述符；内容由 LVGL 生成并拥有。
 * @param dest 目标帧缓冲首地址；必须满足 DMA2D 可达和 WT/格式合同。
 * @param w 目标区域宽度，单位像素。
 * @param h 目标区域高度，单位像素。
 * @param stride 相邻两行首地址之间的跨度，单位字节。
 */
static uint8_t lvgl_dma2d_start_wt_alpha_fill(lv_draw_task_t *task, const lv_draw_fill_dsc_t *dsc,
                                               void *dest, uint32_t w, uint32_t h, uint32_t stride)
{
    /* 局部变量：`unit`：当前 LVGL 绘制单元/硬件单元临时指针。 */
    lv_draw_dma2d_unit_t *unit;
    /* 局部变量：`cf`：当前源/目标像素的 LVGL/DMA2D 颜色格式枚举；用于计算像素字节数并选择硬件格式。 */
    lv_color_format_t cf;
    /* 局部变量：`output_cf`：当前源/目标像素的 LVGL/DMA2D 颜色格式枚举；用于计算像素字节数并选择硬件格式。 */
    lv_draw_dma2d_output_cf_t output_cf;
    /* 局部变量：`conf`：本笔 DMA2D 传输的临时配置结构；在启动硬件前完整填充，传输完成后即可丢弃。 */
    lv_draw_dma2d_configuration_t conf;
    /* 局部变量：`dest_area`：目标数据的地址/尺寸/步长临时信息；写入范围受当前任务边界严格限制。 */
    lv_draw_dma2d_cache_area_t dest_area;
    /* 局部变量：`cf_size`：当前颜色格式单像素占用字节数，用于把像素宽度换算为行字节数。 */
    uint32_t cf_size;
    /* 局部变量：`width_bytes`：经 checked arithmetic 验证后的每行有效字节数，防止 malformed 宽度乘法先回绕。 */
    uint32_t width_bytes;
    /* 局部变量：`output_offset`：经 NLR/OOR 位宽验证后的 DMA2D 输出行尾跳过像素数。 */
    uint32_t output_offset;
    /* 局部变量：`footprint`：二维区域从首字节到最后一行有效数据末尾的完整地址覆盖长度，单位字节。 */
    size_t footprint;
    /* 局部变量：`scan`：按照完整步幅扫描所有行时涉及的总字节数，用于缓存维护统计。 */
    size_t scan;

    if (task == NULL || dsc == NULL || dsc->base.layer == NULL || dest == NULL ||
        dsc->opa >= LV_OPA_MAX || w == 0U || h == 0U) return 0U;
    cf = dsc->base.layer->color_format;
    cf_size = LV_COLOR_FORMAT_GET_SIZE(cf);
    if (cf_size == 0U ||
        !lvgl_dma2d_geometry_checked(w, h, stride, cf_size, &output_offset) ||
        !lvgl_u32_mul_checked(w, cf_size, &width_bytes) ||
        !lvgl_dma2d_area_bytes(width_bytes, h, stride, &footprint, &scan)) return 0U;
    if (!BSP_Memory_IsWriteThroughSdram(dest, footprint)) return 0U;

    unit = (lv_draw_dma2d_unit_t *)task->draw_unit;
    if (unit == NULL) return 0U;
    dest_area.first_byte = dest;
    dest_area.width_bytes = width_bytes;
    dest_area.height = h;
    dest_area.stride = stride;
    unit->writing_area = dest_area;

    output_cf = lv_draw_dma2d_cf_to_dma2d_output_cf(cf);
    memset(&conf, 0, sizeof(conf));
    conf.mode = LV_DRAW_DMA2D_MODE_MEMORY_TO_MEMORY_WITH_BLENDING;
    conf.w = w;
    conf.h = h;
    conf.output_address = dest;
    conf.output_offset = output_offset;
    conf.output_cf = output_cf;
    conf.fg_color = lv_color_to_u32(dsc->color);
    conf.fg_address = dest;
    conf.fg_offset = conf.output_offset;
    conf.fg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_REPLACE_ALPHA_CHANNEL;
    conf.fg_alpha = dsc->opa;
    conf.fg_cf = LV_DRAW_DMA2D_FGBG_CF_A8;
    conf.bg_address = dest;
    conf.bg_offset = conf.output_offset;
    conf.bg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_NO_MODIFY_IMAGE_ALPHA_CHANNEL;
    conf.bg_alpha = dsc->opa;
    conf.bg_cf = (lv_draw_dma2d_fgbg_cf_t)output_cf;
    if (cf == LV_COLOR_FORMAT_XRGB8888) {
        conf.bg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_REPLACE_ALPHA_CHANNEL;
        conf.bg_alpha = 0xFFU;
    }

    ++s_stats.native_dma2d_clean_calls;
    s_stats.native_dma2d_clean_scan_bytes = lvgl_u32_add_wrap(s_stats.native_dma2d_clean_scan_bytes, scan);
    ++s_stats.native_dma2d_clean_skipped_wt;
    s_stats.native_dma2d_clean_skipped_bytes = lvgl_u32_add_wrap(s_stats.native_dma2d_clean_skipped_bytes, scan);
    lv_draw_dma2d_configure_and_start_transfer(&conf);
    return 1U;
}

/**
 * @brief 对一个已由 DMA2D 评估器接受的 variable 类型图像尝试走不可变+WT 快速路径。
 * @return 1=已经配置并启动 DMA2D；0=条件不满足，调用者必须回退 LVGL 原生图像辅助函数。
 *
 * @details 阶段-4 精灵图描述符标志=0、ARGB8888、无 scale/旋转/图块；像素图集在首次构建后
 *          由 `LVGL_Port_RegisterImmutableDma2dSource()` 做唯一一次 WB 清理。对这种源：
 *          - 源不需要每帧清理；
 *          - 目标位于 WT SDRAM，不存在 CPU WB 脏行，混合前只需保持执行顺序；
 *          - DMA2D 写后仍由分派完成调用 LVGL 原生失效，防止 CPU 读到旧缓存行。
 * @param task 当前 LVGL 绘制任务；生命周期和释放权仍由 LVGL 渲染器持有。
 * @param draw_dsc 当前 LVGL 图像绘制描述符；只读借用。
 * @param clipped 已经与 clip area 求交后的最终绘制区域。
 */
static uint8_t lvgl_dma2d_start_immutable_image(lv_draw_task_t *task,
                                                 const lv_draw_image_dsc_t *draw_dsc,
                                                 const lv_area_t *clipped)
{
    /* 局部变量：`unit`：当前 LVGL 绘制单元/硬件单元临时指针。 */
    lv_draw_dma2d_unit_t *unit;
    /* 局部变量：`layer`：当前 LVGL 绘制图层指针；绘制缓冲所有权由 LVGL 渲染器管理。 */
    lv_layer_t *layer;
    /* 局部变量：`src_dsc`：源数据的地址/尺寸/步长临时信息；源内存所有权不由本函数接管。 */
    const lv_image_dsc_t *src_dsc;
    /* 局部变量：`image_first_byte`：裁剪后源图像左上角首像素的实际字节地址；仅借用 `src_dsc->data` 内存，不取得所有权。 */
    const uint8_t *image_first_byte;
    /* 局部变量：`dest_first_pixel`：裁剪后目标矩形左上角像素的实际地址，由 LVGL 图层坐标映射得到。 */
    void *dest_first_pixel;
    /* 局部变量：`image_cf`：当前源/目标像素的 LVGL/DMA2D 颜色格式枚举；用于计算像素字节数并选择硬件格式。 */
    lv_color_format_t image_cf;
    /* 局部变量：`output_cf`：当前源/目标像素的 LVGL/DMA2D 颜色格式枚举；用于计算像素字节数并选择硬件格式。 */
    lv_color_format_t output_cf;
    /* 局部变量：`output_cf_dma2d`：目标 LVGL color 格式映射后的 DMA2D 输出像素格式；映射失败时本任务拒绝进入硬件路径。 */
    lv_draw_dma2d_output_cf_t output_cf_dma2d;
    /* 局部变量：`image_cf_dma2d`：源图像 LVGL color 格式映射后的 DMA2D 输入像素格式；用于配置前景层 PFC。 */
    lv_draw_dma2d_fgbg_cf_t image_cf_dma2d;
    /* 局部变量：`conf`：本笔 DMA2D 传输的临时配置结构；在启动硬件前完整填充，传输完成后即可丢弃。 */
    lv_draw_dma2d_configuration_t conf;
    /* 局部变量：`dest_area`：目标数据的地址/尺寸/步长临时信息；写入范围受当前任务边界严格限制。 */
    lv_draw_dma2d_cache_area_t dest_area;
    /* 局部变量：`image_cf_size`：源图像颜色格式单像素占用字节数。 */
    uint32_t image_cf_size;
    /* 局部变量：`output_cf_size`：目标图层颜色格式单像素占用字节数。 */
    uint32_t output_cf_size;
    /* 局部变量：`image_stride`：当前图像相邻两行首地址之间的跨度，单位字节。 */
    uint32_t image_stride;
    /* 局部变量：`image_row_bytes`：完整源图像一行的最小有效字节数；经 checked arithmetic 得到。 */
    uint32_t image_row_bytes;
    /* 局部变量：`src_width_bytes`：当前裁剪源矩形每行实际读取字节数。 */
    uint32_t src_width_bytes;
    /* 局部变量：`dest_width_bytes`：当前裁剪目标矩形每行实际写入字节数。 */
    uint32_t dest_width_bytes;
    /* 局部变量：`dest_stride`：目标绘制缓冲区相邻两行首地址之间的字节跨度。 */
    uint32_t dest_stride;
    /* 局部变量：`dest_line_offset/src_line_offset`：分别经 OOR/FGOR 14-bit 合同验证后的行尾像素 offset。 */
    uint32_t dest_line_offset;
    uint32_t src_line_offset;
    /* 局部变量：`w`：当前直接 RGB565 区域宽度，单位像素；与 `h/dest_stride` 一起确定 DMA2D 输出范围。 */
    uint32_t w;
    /* 局部变量：`h`：当前直接 RGB565 目标区域高度，单位像素；与 `w/dest_stride` 一起限定 DMA2D 输出足迹。 */
    uint32_t h;
    /* 局部变量：`x_off`：裁剪后目标区域相对原图像目标矩形的 X 偏移，单位像素；用于同步推进源图像起点。 */
    uint32_t x_off;
    /* 局部变量：`y_off`：裁剪后目标区域相对原图像目标矩形的 Y 偏移，单位像素；用于同步推进源图像起点。 */
    uint32_t y_off;
    /* 局部变量：`layer_w/layer_h`：经 64 位差值验证后的目标 layer 尺寸，避免损坏 area 先在有符号减法中 UB。 */
    uint32_t layer_w;
    uint32_t layer_h;
    /* 局部变量：`delta`：坐标差值的 64 位中间值；只在转成 uint32_t 前证明非负且不回绕。 */
    int64_t delta;
    /* 局部变量：`dest_x/dest_y`：裁剪区域相对目标 layer 左上角的安全 int32 偏移。 */
    int32_t dest_x;
    int32_t dest_y;
    /* 局部变量：`image_addr`：形成源指针前的整数地址，用于拒绝 base+offset 地址空间回绕。 */
    uintptr_t image_addr;
    /* 局部变量：`src_offset`：裁剪后的源首像素相对原图像首地址的字节偏移。 */
    size_t src_offset;
    /* 局部变量：`src_footprint`：DMA2D 访问本次裁剪源矩形时可能触及的完整内存字节足迹。 */
    size_t src_footprint;
    /* 局部变量：`src_scan`：源矩形每一有效行实际连续读取的字节数，不包含步幅行尾空洞。 */
    size_t src_scan;
    /* 局部变量：`dest_footprint`：DMA2D 写入目标矩形时覆盖的完整内存字节足迹，包含相邻行间步幅。 */
    size_t dest_footprint;
    /* 局部变量：`dest_scan`：目标矩形每一有效行实际连续写入的字节数，用于缓存/范围检查。 */
    size_t dest_scan;
    /* 局部变量：`needs_blend`：当前图像是否必须使用透明度混合 而不能直接 PFC/拷贝的布尔判定。 */
    uint8_t needs_blend;

    if (task == NULL || draw_dsc == NULL || clipped == NULL || draw_dsc->src == NULL) return 0U;
    if (lv_image_src_get_type(draw_dsc->src) != LV_IMAGE_SRC_VARIABLE) return 0U;

    src_dsc = (const lv_image_dsc_t *)draw_dsc->src;
    if (src_dsc->header.magic != LV_IMAGE_HEADER_MAGIC || src_dsc->data == NULL || src_dsc->data_size == 0U) return 0U;
    /* compressed/custom/premultiplied 等资源必须继续走 LVGL 解码器/辅助函数；阶段-4 图集标志恒为 0。 */
    if (src_dsc->header.flags != 0U || src_dsc->header.cf != draw_dsc->header.cf) return 0U;

    image_cf = (lv_color_format_t)src_dsc->header.cf;
    image_cf_size = LV_COLOR_FORMAT_GET_SIZE(image_cf);
    if (image_cf_size == 0U ||
        !lvgl_u32_mul_checked((uint32_t)src_dsc->header.w, image_cf_size, &image_row_bytes)) return 0U;
    image_stride = src_dsc->header.stride;
    if (image_stride == 0U) image_stride = image_row_bytes;
    if (image_stride < image_row_bytes || (image_stride % image_cf_size) != 0U) return 0U;

    if (clipped->x1 < draw_dsc->image_area.x1 || clipped->y1 < draw_dsc->image_area.y1) return 0U;
    delta = (int64_t)clipped->x1 - (int64_t)draw_dsc->image_area.x1;
    if (delta < 0LL || (uint64_t)delta > UINT32_MAX) return 0U;
    x_off = (uint32_t)delta;
    delta = (int64_t)clipped->y1 - (int64_t)draw_dsc->image_area.y1;
    if (delta < 0LL || (uint64_t)delta > UINT32_MAX) return 0U;
    y_off = (uint32_t)delta;
    if (!lvgl_area_dimensions_u32(clipped, &w, &h)) return 0U;
    if (x_off > src_dsc->header.w || y_off > src_dsc->header.h ||
        w > ((uint32_t)src_dsc->header.w - x_off) || h > ((uint32_t)src_dsc->header.h - y_off) ||
        !lvgl_dma2d_geometry_checked(w, h, image_stride, image_cf_size, &src_line_offset)) return 0U;

    if (!lvgl_size_offset_2d(y_off, image_stride, x_off, image_cf_size, &src_offset) ||
        !lvgl_u32_mul_checked(w, image_cf_size, &src_width_bytes) ||
        !lvgl_dma2d_area_bytes(src_width_bytes, h, image_stride, &src_footprint, &src_scan)) return 0U;
    if (src_offset > (size_t)src_dsc->data_size || src_footprint > ((size_t)src_dsc->data_size - src_offset)) return 0U;
    image_addr = (uintptr_t)src_dsc->data;
    if ((uintptr_t)src_offset > (UINTPTR_MAX - image_addr)) return 0U;
    image_first_byte = (const uint8_t *)(image_addr + (uintptr_t)src_offset);
    if (!lvgl_dma2d_is_immutable_source(image_first_byte, src_footprint)) return 0U;

    layer = task->target_layer;
    if (layer == NULL || !lvgl_area_dimensions_u32(&layer->buf_area, &layer_w, &layer_h) ||
        layer_w > (uint32_t)INT32_MAX) return 0U;
    (void)layer_h;
    output_cf = layer->color_format;
    output_cf_size = lv_color_format_get_size(output_cf);
    if (output_cf_size == 0U) return 0U;
    if (!lvgl_draw_buf_stride_checked(layer_w, output_cf, &dest_stride) ||
        !lvgl_dma2d_geometry_checked(w, h, dest_stride, output_cf_size, &dest_line_offset)) return 0U;
    if (!lvgl_area_point_offset_i32(&layer->buf_area, clipped->x1, clipped->y1, &dest_x, &dest_y) ||
        (uint32_t)dest_x > layer_w || (uint32_t)dest_y > layer_h ||
        w > (layer_w - (uint32_t)dest_x) || h > (layer_h - (uint32_t)dest_y)) return 0U;
    dest_first_pixel = lv_draw_layer_go_to_xy(layer, dest_x, dest_y);
    if (dest_first_pixel == NULL || !lvgl_u32_mul_checked(w, output_cf_size, &dest_width_bytes)) return 0U;
    if (!lvgl_dma2d_area_bytes(dest_width_bytes, h, dest_stride, &dest_footprint, &dest_scan)) return 0U;
    if (!BSP_Memory_IsWriteThroughSdram(dest_first_pixel, dest_footprint)) return 0U;

    unit = (lv_draw_dma2d_unit_t *)task->draw_unit;
    if (unit == NULL) return 0U;
    dest_area.first_byte = dest_first_pixel;
    dest_area.width_bytes = dest_width_bytes;
    dest_area.height = h;
    dest_area.stride = dest_stride;
    unit->writing_area = dest_area;

    output_cf_dma2d = lv_draw_dma2d_cf_to_dma2d_output_cf(output_cf);
    image_cf_dma2d = (lv_draw_dma2d_fgbg_cf_t)lv_draw_dma2d_cf_to_dma2d_output_cf(image_cf);
    needs_blend = (uint8_t)(lv_color_format_has_alpha(image_cf) || draw_dsc->opa < LV_OPA_MAX);

    memset(&conf, 0, sizeof(conf));
    conf.mode = needs_blend ? LV_DRAW_DMA2D_MODE_MEMORY_TO_MEMORY_WITH_BLENDING
                            : LV_DRAW_DMA2D_MODE_MEMORY_TO_MEMORY_WITH_PFC;
    conf.w = w;
    conf.h = h;
    conf.output_address = dest_first_pixel;
    conf.output_offset = dest_line_offset;
    conf.output_cf = output_cf_dma2d;
    conf.fg_address = image_first_byte;
    conf.fg_offset = src_line_offset;
    conf.fg_cf = image_cf_dma2d;

    if (draw_dsc->opa < LV_OPA_MAX) {
        conf.fg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_MULTIPLY_IMAGE_ALPHA_CHANNEL;
        conf.fg_alpha = draw_dsc->opa;
    }
    if (image_cf == LV_COLOR_FORMAT_XRGB8888) {
        conf.fg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_REPLACE_ALPHA_CHANNEL;
        conf.fg_alpha = (draw_dsc->opa < LV_OPA_MAX) ? draw_dsc->opa : 0xFFU;
    }
    if (needs_blend) {
        conf.bg_address = dest_first_pixel;
        conf.bg_offset = conf.output_offset;
        conf.bg_cf = (lv_draw_dma2d_fgbg_cf_t)output_cf_dma2d;
        if (output_cf == LV_COLOR_FORMAT_XRGB8888) {
            conf.bg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_REPLACE_ALPHA_CHANNEL;
            conf.bg_alpha = 0xFFU;
        }
    }

    /* 这里统计的是“若走 LVGL 原生辅助函数，本任务会执行的预清理位置/扫描字节”。
     * 快速路径确认 WT/不可变所有权后将它们全部省掉；后置失效不计入此统计。 */
    if (needs_blend) {
        ++s_stats.native_dma2d_clean_calls;
        s_stats.native_dma2d_clean_scan_bytes = lvgl_u32_add_wrap(s_stats.native_dma2d_clean_scan_bytes, dest_scan);
        ++s_stats.native_dma2d_clean_skipped_wt;
        s_stats.native_dma2d_clean_skipped_bytes = lvgl_u32_add_wrap(s_stats.native_dma2d_clean_skipped_bytes, dest_scan);
    }
    ++s_stats.native_dma2d_clean_calls;
    s_stats.native_dma2d_clean_scan_bytes = lvgl_u32_add_wrap(s_stats.native_dma2d_clean_scan_bytes, src_scan);
    ++s_stats.native_dma2d_clean_skipped_immutable;
    s_stats.native_dma2d_clean_skipped_bytes = lvgl_u32_add_wrap(s_stats.native_dma2d_clean_skipped_bytes, src_scan);

    /* configure_and_start_transfer() 内部的 DSB 在启动前同时约束 CPU WT 写入与寄存器写入。 */
    lv_draw_dma2d_configure_and_start_transfer(&conf);
    return 1U;
}

/**
 * @brief 完成上一笔原生 DMA2D 绘制任务，并保留 LVGL 9.5 原生的写后缓存失效语义。
 * @param unit 当前 LVGL DMA2D 绘制单元；本函数只结束其当前活动任务，不销毁绘制单元。
 * @return 1 表示当前没有待完成任务或任务已经安全退休；0 表示 DMA2D 仍在运行，调用者稍后重试。
 */
static uint8_t lvgl_dma2d_finish_active(lv_draw_dma2d_unit_t *unit)
{
    if (unit == NULL || unit->task_act == NULL) return 1U;
    if ((DMA2D->CR & DMA2D_CR_START) != 0U) return 0U;
#if LV_DRAW_DMA2D_CACHE
    lv_draw_dma2d_invalidate_cache(&unit->writing_area);
#endif
    unit->task_act->state = LV_DRAW_TASK_STATE_FINISHED;
    unit->task_act = NULL;
    return 1U;
}

/**
 * @brief 判断当前绘制任务是否为阶段-12 预先注册的整屏合成标记图像。
 * @details 只有源描述符地址与专用标记完全一致时才返回真，普通图像任务不会被误拦截。
 * @param task 当前 LVGL 绘制任务；函数只读检查，不改变其状态或生命周期。
 * @return 1 表示命中特化标记；0 表示普通任务或当前特化路径未启用。
 */
static uint8_t lvgl_dma2d_is_direct_rgb565_marker(const lv_draw_task_t *task)
{
    /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
    const lv_draw_image_dsc_t *dsc;
    if (!s_direct_rgb565_batch_enabled || task == NULL || task->type != LV_DRAW_TASK_TYPE_IMAGE ||
        task->draw_dsc == NULL || s_direct_rgb565_marker_src == NULL) return 0U;
    dsc = (const lv_draw_image_dsc_t *)task->draw_dsc;
    return (uint8_t)(dsc->src == s_direct_rgb565_marker_src);
}

/**
 * @brief 在 Direct RGB565 绘制分派内部只锁存“需要安全降级”，不立即改 draw-unit callback。
 * @details LVGL 9.5 没有 FAILED draw-task 状态；直接合成器一旦在已经开始处理 marker 后失败，当前 task
 *          仍必须退休，否则绘制调度器会永久卡住。真正撤销 Direct callback 必须延迟到 `lv_timer_handler()`
 *          完整退出后的协作式安全点执行，防止在 draw-dispatch 栈内改写调度器函数指针。
 */
static void lvgl_direct_rgb565_request_safe_disable(void)
{
    s_direct_rgb565_disable_pending = 1U;
    __DMB();
}

/**
 * @brief 在 LVGL 调度器完全退出后应用专用快速路径的延迟安全降级。
 * @details 当前只处理 Direct RGB565。错误计数保持粘滞，后续 `SetDirectRgb565Batch(1)` 会拒绝再次启用，
 *          让演示层恢复标准 tile 对象而不是在同一次长稳运行中反复重入已经失败的硬件/合同路径。
 */
static void lvgl_apply_deferred_specialized_fallbacks(void)
{
    if (!s_direct_rgb565_disable_pending) return;

    s_direct_rgb565_disable_pending = 0U;
    s_direct_rgb565_batch_enabled = 0U;
    s_direct_rgb565_marker_src = NULL;
    s_direct_rgb565_sprites = NULL;
    s_direct_rgb565_sprite_count = 0U;
    ++s_stats.direct_rgb565_safe_disables;
    lvgl_dma2d_refresh_draw_unit_callbacks();
    __DMB();
}

/**
 * @brief 验证 Direct RGB565 的目标确实是 LVGL FULL render 的两块固定整屏 WT 缓冲之一。
 * @details 仅检查“位于 WT SDRAM”仍不足以证明 ownership：扩展 TLSF pool 同样位于 WT 区。
 *          因此专用 DMA2D 快速路径必须把可写目标收紧到移植层自己声明并交给 `lv_display_set_buffers()` 的 A/B 两块整屏缓冲，
 *          从结构上禁止未来某个全屏临时 layer/allocator block 被误识别后遭到 128 笔 DMA2D 直接写入。
 */
static uint8_t lvgl_direct_rgb565_is_owned_full_frame(const void *base, size_t bytes)
{
    if (base == NULL || bytes != sizeof(s_lvgl_frame_a) || sizeof(s_lvgl_frame_a) != sizeof(s_lvgl_frame_b)) return 0U;
    return (uint8_t)(base == (const void *)s_lvgl_frame_a || base == (const void *)s_lvgl_frame_b);
}

/**
 * @brief 把一个阶段-12 标记任务展开为 128 次同步 ARGB8888->RGB565 DMA2D 混合。
 * @details marker 仍然是正常 LVGL 绘制任务，因此绘制-任务 dependency 能保证：进入本函数前根对象 background 已完成，
 *          而后续标签/文字任务必须等本函数结束才可执行。目标直接是现有整屏 WT RGB565 LVGL 绘制缓冲，
 *          不再清空/生成中间 ARGB8888 图层，也不做额外整屏图像混合。
 *          128 次 DMA2D 写全部完成后只对整个目标缓冲区做一次缓存失效，确保随后 SW 文字渲染器不会读到旧缓存行。
 * @param layer 当前 LVGL 绘制层；缓冲区所有权仍由 LVGL 调度器管理。
 */
static uint8_t lvgl_dma2d_run_direct_rgb565_marker(lv_layer_t *layer)
{
    /* 局部变量：`conf`：本笔 DMA2D 传输的临时配置结构；在启动硬件前完整填充，传输完成后即可丢弃。 */
    lv_draw_dma2d_configuration_t conf;
    /* 局部变量：`dest_base`：当前完整-屏幕 LVGL 图层左上角像素地址；直接合成器以它作为整个 RGB565 目标基址。 */
    uint8_t *dest_base;
    /* 局部变量：`dest_w`：当前目标图层缓冲区的逻辑宽度，单位像素；直接路径要求等于 LCD 宽度。 */
    uint32_t dest_w;
    /* 局部变量：`dest_h`：当前目标图层缓冲区的逻辑高度，单位像素；直接路径要求等于 LCD 高度。 */
    uint32_t dest_h;
    /* 局部变量：`dest_stride`：目标绘制缓冲区相邻两行首地址之间的字节跨度。 */
    uint32_t dest_stride;
    /* 局部变量：`dest_row_bytes`：固定 RGB565 全屏目标的一行有效字节数；仍用 checked arithmetic 保持 fast-path 边界一致。 */
    uint32_t dest_row_bytes;
    /* 局部变量：`dest_bytes`：当前整屏 RGB565 目标跨度，既用于 MPU/DMA2D 可达性检查，也用于固定 A/B ownership 验证。 */
    size_t dest_bytes;
    /* 局部变量：`timeout_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t timeout_cycles;
    /* 局部变量：`started_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t started_cycles;
    /* 局部变量：`wait_total`：本次多笔 DMA2D 组合操作累计的硬件等待周期数。 */
    uint64_t wait_total = 0ULL;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`ok`：当前复合操作是否仍保持成功的布尔标志；任一步失败后用于阻止继续发布结果。 */
    uint8_t ok = 0U;
    /* 局部变量：`dest_dma_touched`：至少一笔 Direct DMA2D 已经启动、目标缓存因此可能比 SDRAM 旧。
     * 即使后续传输超时/错误，也必须在 abort 后失效目标，不能只在整组成功时维护 DMA->CPU 一致性。 */
    uint8_t dest_dma_touched = 0U;

    if (!s_direct_rgb565_batch_enabled || layer == NULL || s_direct_rgb565_sprites == NULL ||
        s_direct_rgb565_sprite_count == 0U || layer->color_format != LV_COLOR_FORMAT_RGB565 ||
        layer->buf_area.x1 != 0 || layer->buf_area.y1 != 0) goto finish_no_start;

    if (!lvgl_area_dimensions_u32(&layer->buf_area, &dest_w, &dest_h)) goto finish_no_start;
    if (dest_w != (uint32_t)LCD_WIDTH || dest_h != (uint32_t)LCD_HEIGHT) goto finish_no_start;
    if (!lvgl_draw_buf_stride_checked(dest_w, LV_COLOR_FORMAT_RGB565, &dest_stride) ||
        !lvgl_u32_mul_checked(dest_w, 2U, &dest_row_bytes) || dest_stride != dest_row_bytes) goto finish_no_start;
    dest_bytes = (size_t)dest_stride * dest_h;
    dest_base = (uint8_t *)lv_draw_layer_go_to_xy(layer, 0, 0);
    if (dest_base == NULL || !lvgl_direct_rgb565_is_owned_full_frame(dest_base, dest_bytes)) {
        ++s_stats.direct_rgb565_target_rejects;
        goto finish_no_start;
    }
    if (!BSP_Memory_IsWriteThroughSdram(dest_base, dest_bytes) ||
        !BSP_Memory_DMA2DCanAccess(dest_base, dest_bytes)) goto finish_no_start;

    timeout_cycles = lvgl_timeout_cycles_from_ms(LVGL_PORT_BATCH_DMA2D_TIMEOUT_MS);
    started_cycles = DWT->CYCCNT;
    ++s_stats.direct_rgb565_marker_tasks;

    for (i = 0U; i < s_direct_rgb565_sprite_count; ++i) {
        /* 局部变量：`sp`：当前正在处理的预计算精灵图命令指针；只读借用命令数组元素。 */
        const LVGL_PortArgb8888Sprite *sp = &s_direct_rgb565_sprites[i];
        /* 局部变量：`dx`：当前精灵图目标左上角 X 坐标或 X 方向偏移，单位像素。 */
        int32_t dx = sp->dst_x;
        /* 局部变量：`dy`：当前精灵图目标左上角 Y 坐标或 Y 方向偏移，单位像素。 */
        int32_t dy = sp->dst_y;
        /* 局部变量：`sx`：裁剪后源图像的起始 X 偏移，单位像素。 */
        uint32_t sx = 0U;
        /* 局部变量：`sy`：裁剪后源图像的起始 Y 偏移，单位像素。 */
        uint32_t sy = 0U;
        /* 局部变量：`w`：当前精灵图可参与裁剪/合成的源宽度，单位像素；初值来自描述符的 `width`。 */
        uint32_t w = sp->width;
        /* 局部变量：`h`：当前精灵图经裁剪前的源高度，单位像素；后续随上下边界裁剪同步缩减。 */
        uint32_t h = sp->height;
        /* 局部变量：`src`：裁剪后实际参与 DMA2D 的精灵图首像素地址；仅作为硬件只读源。 */
        const uint8_t *src;
        /* 局部变量：`dst`：裁剪后精灵图在目标帧缓冲中的首像素地址；DMA2D 只写本次矩形范围。 */
        uint8_t *dst;
        /* 局部变量：`src_footprint`：源数据的地址/尺寸/步长临时信息；源内存所有权不由本函数接管。 */
        size_t src_footprint;
        /* 局部变量：`src_scan`：源数据的地址/尺寸/步长临时信息；源内存所有权不由本函数接管。 */
        size_t src_scan;
        /* 局部变量：`src_width_bytes`：裁剪后 ARGB8888 源矩形单行有效字节数；checked arithmetic 防止 32 位回绕。 */
        uint32_t src_width_bytes;
        /* 局部变量：`dst_width_bytes`：裁剪后 RGB565 目标矩形单行有效字节数。 */
        uint32_t dst_width_bytes;
        /* 局部变量：`src_offset`：裁剪后源首像素相对命令源首地址的字节偏移；在形成指针前完成溢出检查。 */
        size_t src_offset;
        /* 局部变量：`dst_offset`：裁剪后目标首像素相对整屏 RGB565 基址的字节偏移。 */
        size_t dst_offset;
        /* 局部变量：`dst_footprint`：本笔 DMA2D 在目标帧内可能触及的完整地址跨度。 */
        size_t dst_footprint;
        /* 局部变量：`dst_scan`：本笔目标矩形按完整 stride 扫描的字节数，仅供安全范围计算。 */
        size_t dst_scan;
        /* 局部变量：`src_addr`：经整数溢出检查后的裁剪源地址；避免先做潜在越界 C 指针运算。 */
        uintptr_t src_addr;
        /* 局部变量：`dst_addr`：经整屏范围与整数溢出检查后的目标地址。 */
        uintptr_t dst_addr;
        /* 局部变量：`output_line_offset/src_line_offset`：经 DMA2D 14-bit offset 合同验证后的目标/源行尾像素数。 */
        uint32_t output_line_offset;
        uint32_t src_line_offset;
        /* 局部变量：`wait_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t wait_cycles = 0U;

        if (sp->src == NULL || w == 0U || h == 0U ||
            !lvgl_u32_mul_checked(w, 4U, &src_width_bytes) || sp->src_stride_bytes < src_width_bytes ||
            (sp->src_stride_bytes & 3U) != 0U) goto finish;
        if (dx < 0) {
            /* 局部变量：`cut`：目标矩形越过屏幕左/上边界的裁剪像素数，用于同步推进源坐标。 */
            uint32_t cut = (uint32_t)(-(int64_t)dx);
            if (cut >= w) continue;
            sx += cut; w -= cut; dx = 0;
        }
        if (dy < 0) {
            /* 局部变量：`cut`：目标矩形越过屏幕左/上边界的裁剪像素数，用于同步推进源坐标。 */
            uint32_t cut = (uint32_t)(-(int64_t)dy);
            if (cut >= h) continue;
            sy += cut; h -= cut; dy = 0;
        }
        if ((uint32_t)dx >= dest_w || (uint32_t)dy >= dest_h) continue;
        if (w > dest_w - (uint32_t)dx) w = dest_w - (uint32_t)dx;
        if (h > dest_h - (uint32_t)dy) h = dest_h - (uint32_t)dy;
        if (w == 0U || h == 0U) continue;
        if (!lvgl_dma2d_geometry_checked(w, h, dest_stride, 2U, &output_line_offset) ||
            !lvgl_dma2d_geometry_checked(w, h, sp->src_stride_bytes, 4U, &src_line_offset)) goto finish;

        if (!lvgl_u32_mul_checked(w, 4U, &src_width_bytes) ||
            !lvgl_size_offset_2d(sy, sp->src_stride_bytes, sx, 4U, &src_offset) ||
            !lvgl_dma2d_area_bytes(src_width_bytes, h, sp->src_stride_bytes, &src_footprint, &src_scan)) goto finish;
        src_addr = (uintptr_t)sp->src;
        if ((uintptr_t)src_offset > (UINTPTR_MAX - src_addr)) goto finish;
        src_addr += (uintptr_t)src_offset;
        src = (const uint8_t *)src_addr;
        if (!BSP_Memory_DMA2DCanAccess(src, src_footprint) || !lvgl_dma2d_is_immutable_source(src, src_footprint)) goto finish;
        if (!lvgl_size_offset_2d((uint32_t)dy, dest_stride, (uint32_t)dx, 2U, &dst_offset) ||
            !lvgl_u32_mul_checked(w, 2U, &dst_width_bytes) ||
            !lvgl_dma2d_area_bytes(dst_width_bytes, h, dest_stride, &dst_footprint, &dst_scan) ||
            dst_offset > dest_bytes || dst_footprint > (dest_bytes - dst_offset)) goto finish;
        dst_addr = (uintptr_t)dest_base;
        if ((uintptr_t)dst_offset > (UINTPTR_MAX - dst_addr)) goto finish;
        dst = (uint8_t *)(dst_addr + (uintptr_t)dst_offset);

        memset(&conf, 0, sizeof(conf));
        conf.mode = LV_DRAW_DMA2D_MODE_MEMORY_TO_MEMORY_WITH_BLENDING;
        conf.w = w;
        conf.h = h;
        conf.output_address = dst;
        conf.output_offset = output_line_offset;
        conf.output_cf = LV_DRAW_DMA2D_OUTPUT_CF_RGB565;
        conf.fg_address = src;
        conf.fg_offset = src_line_offset;
        conf.fg_cf = LV_DRAW_DMA2D_FGBG_CF_ARGB8888;
        conf.fg_alpha_mode = (sp->opa < LV_OPA_MAX) ?
                             LV_DRAW_DMA2D_ALPHA_MODE_MULTIPLY_IMAGE_ALPHA_CHANNEL :
                             LV_DRAW_DMA2D_ALPHA_MODE_NO_MODIFY_IMAGE_ALPHA_CHANNEL;
        conf.fg_alpha = sp->opa;
        conf.bg_address = dst;
        conf.bg_offset = conf.output_offset;
        conf.bg_cf = LV_DRAW_DMA2D_FGBG_CF_RGB565;
        conf.bg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_NO_MODIFY_IMAGE_ALPHA_CHANNEL;
        conf.bg_alpha = 0xFFU;

        /* configure/start 一旦发生，哪怕最终 timeout/error，DMA2D 也可能已经改写部分目标像素。 */
        dest_dma_touched = 1U;
        if (!lvgl_batch_dma2d_transfer(&conf, timeout_cycles, &wait_cycles)) goto finish;
        wait_total += (uint64_t)wait_cycles;
        ++s_stats.direct_rgb565_blend_transfers;
        s_stats.direct_rgb565_pixels = lvgl_u32_add_wrap(s_stats.direct_rgb565_pixels, (uint64_t)w * h);
    }

    {
        /* 局部变量：`inv_started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
        uint32_t inv_started = DWT->CYCCNT;
        if (!BSP_Memory_InvalidateDmaRx(dest_base, dest_bytes)) goto finish;
        dest_dma_touched = 0U;
        s_stats.direct_rgb565_invalidate_cycles_total += (uint64_t)(DWT->CYCCNT - inv_started);
    }
    /* 同步直接辅助函数每完成一笔内部传输都会清 DMA2D TC，因此处理函数结束时的普通粘滞-标志 sampler 看不到这些 LVGL-owned DMA2D 活动。
     * 这里在整组直接传输成功后显式记一次处理函数 hit，避免诊断误判“直接路径没有使用 DMA2D”。 */
    ++s_stats.native_dma2d_handler_hits;
    ok = 1U;

finish:
    {
        /* 局部变量：`total_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t total_cycles = DWT->CYCCNT - started_cycles;
        s_stats.direct_rgb565_cycles_total += (uint64_t)total_cycles;
        s_stats.direct_rgb565_wait_cycles_total += wait_total;
        if (total_cycles > s_stats.direct_rgb565_cycles_max) s_stats.direct_rgb565_cycles_max = total_cycles;
    }
    if (!ok) {
        ++s_stats.direct_rgb565_errors;
        lvgl_batch_dma2d_abort();
        /* 失败可能发生在某笔 DMA2D 已部分/完整写目标之后。abort 只能停止硬件，不能让 CPU cache
         * 自动看到已经落入 WT SDRAM 的像素；因此尽力做一次整帧失效，再把错误交给延迟安全降级。
         * 目标在进入 loop 前已经被严格证明是固定 A/B FULL render buffer，故这里不会触碰 TLSF pool。 */
        if (dest_dma_touched != 0U) {
            ++s_stats.direct_rgb565_failure_invalidates;
            (void)BSP_Memory_InvalidateDmaRx(dest_base, dest_bytes);
        }
    }
    return ok;

finish_no_start:
    ++s_stats.direct_rgb565_errors;
    return 0U;
}

/**
 * @brief 生产环境直接-RGB565 分派包装器。
 * @details 只拦截经过严格识别的合成标记任务；任何普通 DMA2D 绘制任务都原封不动交回 LVGL 9.5 原生分派。
 *          因此生产环境的 `flags=0` 通用 DMA2D 策略在这个单一已验证例外之外，确实保持原生行为。
 * @param draw_unit 当前 LVGL 绘制单元；本函数只借用，不改变其对象生命周期。
 * @param layer 当前 LVGL 绘制图层；缓冲区所有权仍由 LVGL 调度器管理。
 */
static int32_t lvgl_dma2d_direct_marker_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer)
{
    /* 局部变量：`unit`：当前 LVGL 绘制单元/硬件单元临时指针。 */
    lv_draw_dma2d_unit_t *unit = (lv_draw_dma2d_unit_t *)draw_unit;
    /* 局部变量：`task`：当前 LVGL 绘制任务指针；生命周期由 LVGL 调度器拥有。 */
    lv_draw_task_t *task;
    /* 局部变量：`clipped`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
    lv_area_t clipped;

    if (unit == NULL || layer == NULL || s_dma2d_original_dispatch == NULL) return LV_DRAW_UNIT_IDLE;
    if (!lvgl_dma2d_finish_active(unit)) return LV_DRAW_UNIT_IDLE;

    task = lv_draw_get_available_task(layer, NULL, LVGL_PORT_DMA2D_DRAW_UNIT_ID);
    if (task == NULL) return LV_DRAW_UNIT_IDLE;
    if (!lvgl_dma2d_is_direct_rgb565_marker(task)) return s_dma2d_original_dispatch(draw_unit, layer);
    if (lv_draw_layer_alloc_buf(layer) == NULL) return LV_DRAW_UNIT_IDLE;

    task->state = LV_DRAW_TASK_STATE_IN_PROGRESS;
    task->draw_unit = draw_unit;
    unit->task_act = task;

    if (!lv_area_intersect(&clipped, &task->area, &task->clip_area)) {
        task->state = LV_DRAW_TASK_STATE_FINISHED;
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        return 1;
    }

    if (!lvgl_dma2d_run_direct_rgb565_marker(layer))
        lvgl_direct_rgb565_request_safe_disable();
    task->state = LV_DRAW_TASK_STATE_FINISHED; /* LVGL 9.5 没有独立的 FAILED 绘制-任务状态，因此失败证据通过本模块健康状态/错误计数器保存，并由基准测试/生产环境门判断。 */
    unit->task_act = NULL;
    lv_draw_dispatch_request();
    return 1;
}

/**
 * @brief 阶段-5B 缓存感知 DMA2D 分派。
 * @details 结构与 LVGL 9.5 原生分派保持一致，仅图像分支先尝试不可变+WT 快速路径。
 * @param draw_unit 当前 LVGL 绘制单元；本函数只借用，不改变其对象生命周期。
 * @param layer 当前 LVGL 绘制图层；缓冲区所有权仍由 LVGL 调度器管理。
 */
static int32_t lvgl_dma2d_cache_aware_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer)
{
    /* 局部变量：`unit`：当前 LVGL 绘制单元/硬件单元临时指针。 */
    lv_draw_dma2d_unit_t *unit = (lv_draw_dma2d_unit_t *)draw_unit;
    /* 局部变量：`task`：当前 LVGL 绘制任务指针；生命周期由 LVGL 调度器拥有。 */
    lv_draw_task_t *task;
    /* 局部变量：`clipped`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
    lv_area_t clipped;

    if (unit == NULL || layer == NULL) return LV_DRAW_UNIT_IDLE;
    if (!lvgl_dma2d_finish_active(unit)) return LV_DRAW_UNIT_IDLE;

    task = lv_draw_get_available_task(layer, NULL, LVGL_PORT_DMA2D_DRAW_UNIT_ID);
    if (task == NULL) return LV_DRAW_UNIT_IDLE;
    if (lv_draw_layer_alloc_buf(layer) == NULL) return LV_DRAW_UNIT_IDLE;

    task->state = LV_DRAW_TASK_STATE_IN_PROGRESS;
    task->draw_unit = draw_unit;
    unit->task_act = task;

    if (!lv_area_intersect(&clipped, &task->area, &task->clip_area)) {
        task->state = LV_DRAW_TASK_STATE_FINISHED;
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        return 1;
    }
    {
        uint32_t clipped_w;
        uint32_t clipped_h;
        if (!lvgl_area_dimensions_u32(&clipped, &clipped_w, &clipped_h) ||
            !lvgl_dma2d_dimensions_valid(clipped_w, clipped_h)) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            return 1;
        }
    }

    if (lvgl_dma2d_is_direct_rgb565_marker(task)) {
        if (!lvgl_dma2d_run_direct_rgb565_marker(layer))
            lvgl_direct_rgb565_request_safe_disable();
        task->state = LV_DRAW_TASK_STATE_FINISHED; /* LVGL 9.5 没有 FAILED 绘制-任务状态；阶段-12 的失败由专用错误计数器记录，并通过 PASS 门阻止把错误路径当成有效结果。 */
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        return 1;
    }

    if (task->type == LV_DRAW_TASK_TYPE_FILL) {
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        lv_draw_fill_dsc_t *dsc = (lv_draw_fill_dsc_t *)task->draw_dsc;
        /* 局部变量：`cf`：当前源/目标像素的 LVGL/DMA2D 颜色格式枚举；用于计算像素字节数并选择硬件格式。 */
        lv_color_format_t cf;
        /* 局部变量：`stride`：当前图像相邻两行首地址之间的跨度，单位字节。 */
        uint32_t stride;
        /* 局部变量：`cf_size/line_offset`：当前目标像素字节数及经 DMA2D OOR 位宽验证后的行尾像素数。 */
        uint32_t cf_size;
        uint32_t line_offset;
        /* 局部变量：`dest`：当前 FILL 任务裁剪区域左上角对应的目标像素地址；由 LVGL 图层/步幅计算，仅在该绘制任务存续期间有效。 */
        void *dest;
        /* 局部变量：`w`：当前 FILL 绘制任务裁剪后区域的宽度，单位像素；用于判断 DMA2D 门限并计算传输尺寸。 */
        uint32_t w;
        /* 局部变量：`h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
        uint32_t h;
        /* 局部变量：`layer_w/layer_h`：安全验证后的目标 layer 尺寸。 */
        uint32_t layer_w;
        uint32_t layer_h;
        /* 局部变量：`dest_x/dest_y`：裁剪区域相对 layer 的安全 int32 偏移。 */
        int32_t dest_x;
        int32_t dest_y;

        if (dsc == NULL || dsc->base.layer == NULL ||
            !lvgl_area_dimensions_u32(&layer->buf_area, &layer_w, &layer_h) ||
            layer_w > (uint32_t)INT32_MAX ||
            !lvgl_area_dimensions_u32(&clipped, &w, &h) ||
            w > (uint32_t)INT32_MAX || h > (uint32_t)INT32_MAX ||
            !lvgl_area_point_offset_i32(&layer->buf_area, clipped.x1, clipped.y1, &dest_x, &dest_y) ||
            (uint32_t)dest_x > layer_w || (uint32_t)dest_y > layer_h ||
            w > (layer_w - (uint32_t)dest_x) || h > (layer_h - (uint32_t)dest_y)) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            return 1;
        }
        (void)layer_h;
        cf = dsc->base.layer->color_format;
        cf_size = LV_COLOR_FORMAT_GET_SIZE(cf);
        if (!lvgl_draw_buf_stride_checked(layer_w, cf, &stride) || cf_size == 0U ||
            !lvgl_dma2d_geometry_checked(w, h, stride, cf_size, &line_offset)) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            return 1;
        }
        (void)line_offset; /* 原生 helper 自行配置 OOR；这里仅证明其字段不会截断。 */
        dest = lv_draw_layer_go_to_xy(layer, dest_x, dest_y);
        if (dest == NULL) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            return 1;
        }
        if (dsc->opa >= LV_OPA_MAX) {
            lv_draw_dma2d_opaque_fill(task, dest, (int32_t)w, (int32_t)h, stride);
        } else if (!lvgl_dma2d_start_wt_alpha_fill(task, dsc, dest, w, h, (uint32_t)stride)) {
            lv_draw_dma2d_fill(task, dest, (int32_t)w, (int32_t)h, stride);
        }
    } else if (task->type == LV_DRAW_TASK_TYPE_IMAGE) {
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        lv_draw_image_dsc_t *dsc = (lv_draw_image_dsc_t *)task->draw_dsc;
        /* 局部变量：`fast_started`：当前任务是否已经由本地缓存感知 DMA2D 快路径成功启动的标志。 */
        uint8_t fast_started = 0U;

        if (dsc == NULL) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            return 1;
        }
        fast_started = lvgl_dma2d_start_immutable_image(task, dsc, &clipped);
        if (!fast_started) {
            /* 非阶段-4 图集、解码器特殊资源或非 WT 目标继续 100% 使用 LVGL 原生实现。 */
            if (dsc->opa >= LV_OPA_MAX) lv_draw_dma2d_opaque_image(task, dsc, &task->area);
            else lv_draw_dma2d_image(task, dsc, &task->area);
        }
    } else {
        /* Stock 评估器不会把其它类型分给 DMA2D；若 ABI 未来改变，宁可完成空任务也不误写硬件。 */
        task->state = LV_DRAW_TASK_STATE_FINISHED;
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        return 1;
    }

    lvgl_dma2d_record_transfer(task);
    lv_draw_dispatch_request();
    return 1;
}


/**
 * @brief 累计阶段-6 DMA2D 调度函数本身消耗的 CPU 周期。
 * @param started 本笔统计开始时读取的 DWT CYCCNT 快照；利用无符号回绕差值计算耗时。
 */
static void lvgl_dma2d_profile_record_dispatch(uint32_t started)
{
    s_stats.dma2d_profile_dispatch_cycles += (uint64_t)(DWT->CYCCNT - started);
}

/**
 * @brief 阶段-6 原生等价 DMA2D 分派性能分析器。
 * @details 复制 LVGL 9.5 轮询分派的控制流，但所有填充/图像仍调用 Pack 原生辅助函数，
 *          因此缓存清理、解码器与传输配置语义保持原生。这样可以分别计时：
 *          - 设置/辅助函数 CPU（包含原生预清理 / 解码器 / 寄存器配置）；
 *          - 后置失效 CPU；
 *          - 整个 DMA2D 分派 CPU（可与 SW 分派/桥接相加）；
 *          - 辅助函数返回后到调度器首次观察启动=0 的活动-跨度（可能与 SW 并行，仅作墙钟跨度诊断）。
 * @param draw_unit 当前 LVGL 绘制单元；本函数只借用，不改变其对象生命周期。
 * @param layer 当前 LVGL 绘制图层；缓冲区所有权仍由 LVGL 调度器管理。
 */
static int32_t lvgl_dma2d_profile_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer)
{
    /* 局部变量：`unit`：当前 LVGL 绘制单元/硬件单元临时指针。 */
    lv_draw_dma2d_unit_t *unit = (lv_draw_dma2d_unit_t *)draw_unit;
    /* 局部变量：`task`：当前 LVGL 绘制任务指针；生命周期由 LVGL 调度器拥有。 */
    lv_draw_task_t *task;
    /* 局部变量：`clipped`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
    lv_area_t clipped;
    /* 局部变量：`dispatch_started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t dispatch_started = DWT->CYCCNT;

    if (unit == NULL || layer == NULL) {
        lvgl_dma2d_profile_record_dispatch(dispatch_started);
        return LV_DRAW_UNIT_IDLE;
    }

    if (unit->task_act != NULL) {
        if ((DMA2D->CR & DMA2D_CR_START) != 0U) {
            ++s_stats.dma2d_profile_busy_polls;
            lvgl_dma2d_profile_record_dispatch(dispatch_started);
            return LV_DRAW_UNIT_IDLE;
        }

        if (s_dma2d_profile_active) {
            /* 局部变量：`span`：上一笔 DMA2D 辅助函数启动后到本次轮询确认硬件完成之间的墙钟周期跨度。 */
            uint32_t span = DWT->CYCCNT - s_dma2d_profile_active_started_cycles;
            s_stats.dma2d_profile_active_span_cycles += (uint64_t)span;
            if (span > s_stats.dma2d_profile_active_span_cycles_max)
                s_stats.dma2d_profile_active_span_cycles_max = span;
            ++s_stats.dma2d_profile_completed;
            s_dma2d_profile_active = 0U;
        }
#if LV_DRAW_DMA2D_CACHE
        {
            /* 局部变量：`inv_started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
            uint32_t inv_started = DWT->CYCCNT;
            /* 局部变量：`inv_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
            uint32_t inv_cycles;
            lv_draw_dma2d_invalidate_cache(&unit->writing_area);
            inv_cycles = DWT->CYCCNT - inv_started;
            s_stats.dma2d_profile_invalidate_cycles += (uint64_t)inv_cycles;
            if (inv_cycles > s_stats.dma2d_profile_invalidate_cycles_max)
                s_stats.dma2d_profile_invalidate_cycles_max = inv_cycles;
        }
#endif
        unit->task_act->state = LV_DRAW_TASK_STATE_FINISHED;
        unit->task_act = NULL;
    }

    task = lv_draw_get_available_task(layer, NULL, LVGL_PORT_DMA2D_DRAW_UNIT_ID);
    if (task == NULL) {
        lvgl_dma2d_profile_record_dispatch(dispatch_started);
        return LV_DRAW_UNIT_IDLE;
    }
    if (lv_draw_layer_alloc_buf(layer) == NULL) {
        lvgl_dma2d_profile_record_dispatch(dispatch_started);
        return LV_DRAW_UNIT_IDLE;
    }

    task->state = LV_DRAW_TASK_STATE_IN_PROGRESS;
    task->draw_unit = draw_unit;
    unit->task_act = task;

    if (!lv_area_intersect(&clipped, &task->area, &task->clip_area)) {
        task->state = LV_DRAW_TASK_STATE_FINISHED;
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        lvgl_dma2d_profile_record_dispatch(dispatch_started);
        return 1;
    }
    {
        uint32_t clipped_w;
        uint32_t clipped_h;
        if (!lvgl_area_dimensions_u32(&clipped, &clipped_w, &clipped_h) ||
            !lvgl_dma2d_dimensions_valid(clipped_w, clipped_h)) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            lvgl_dma2d_profile_record_dispatch(dispatch_started);
            return 1;
        }
    }

    if (lvgl_dma2d_is_direct_rgb565_marker(task)) {
        if (!lvgl_dma2d_run_direct_rgb565_marker(layer))
            lvgl_direct_rgb565_request_safe_disable();
        task->state = LV_DRAW_TASK_STATE_FINISHED; /* LVGL 9.5 没有 FAILED 绘制-任务状态；阶段-12 的失败由专用错误计数器记录，并通过 PASS 门阻止把错误路径当成有效结果。 */
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        lvgl_dma2d_profile_record_dispatch(dispatch_started);
        return 1;
    }

    if (task->type == LV_DRAW_TASK_TYPE_FILL) {
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        lv_draw_fill_dsc_t *dsc = (lv_draw_fill_dsc_t *)task->draw_dsc;
        /* 局部变量：`cf`：当前源/目标像素的 LVGL/DMA2D 颜色格式枚举；用于计算像素字节数并选择硬件格式。 */
        lv_color_format_t cf;
        /* 局部变量：`stride`：当前图像相邻两行首地址之间的跨度，单位字节。 */
        uint32_t stride;
        /* 局部变量：`cf_size/line_offset`：当前目标像素字节数及经 DMA2D OOR 位宽验证后的行尾像素数。 */
        uint32_t cf_size;
        uint32_t line_offset;
        /* 局部变量：`dest`：性能分析 FILL 路径中裁剪区域左上角的目标像素地址；只用于本次 DMA2D 设置/缓存判定。 */
        void *dest;
        /* 局部变量：`setup_started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
        uint32_t setup_started;
        /* 局部变量：`setup_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t setup_cycles;
        /* 局部变量：`layer_w/layer_h`：安全验证后的目标 layer 尺寸。 */
        uint32_t layer_w;
        uint32_t layer_h;
        /* 局部变量：`w/h`：安全验证后的裁剪尺寸；传给 LVGL 原生 DMA2D helper 前先证明可由 int32 表示。 */
        uint32_t w;
        uint32_t h;
        /* 局部变量：`dest_x/dest_y`：裁剪区域相对 layer 的安全 int32 偏移。 */
        int32_t dest_x;
        int32_t dest_y;

        if (dsc == NULL || dsc->base.layer == NULL ||
            !lvgl_area_dimensions_u32(&layer->buf_area, &layer_w, &layer_h) ||
            layer_w > (uint32_t)INT32_MAX ||
            !lvgl_area_dimensions_u32(&clipped, &w, &h) ||
            w > (uint32_t)INT32_MAX || h > (uint32_t)INT32_MAX ||
            !lvgl_area_point_offset_i32(&layer->buf_area, clipped.x1, clipped.y1, &dest_x, &dest_y) ||
            (uint32_t)dest_x > layer_w || (uint32_t)dest_y > layer_h ||
            w > (layer_w - (uint32_t)dest_x) || h > (layer_h - (uint32_t)dest_y)) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            lvgl_dma2d_profile_record_dispatch(dispatch_started);
            return 1;
        }
        (void)layer_h;
        cf = dsc->base.layer->color_format;
        cf_size = LV_COLOR_FORMAT_GET_SIZE(cf);
        if (!lvgl_draw_buf_stride_checked(layer_w, cf, &stride) || cf_size == 0U ||
            !lvgl_dma2d_geometry_checked(w, h, stride, cf_size, &line_offset)) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            lvgl_dma2d_profile_record_dispatch(dispatch_started);
            return 1;
        }
        (void)line_offset; /* 原生 helper 自行配置 OOR；这里仅证明其字段不会截断。 */
        dest = lv_draw_layer_go_to_xy(layer, dest_x, dest_y);
        if (dest == NULL) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            lvgl_dma2d_profile_record_dispatch(dispatch_started);
            return 1;
        }

        setup_started = DWT->CYCCNT;
        if (dsc->opa >= LV_OPA_MAX) {
            lv_draw_dma2d_opaque_fill(task, dest, (int32_t)w, (int32_t)h, stride);
        } else {
            lv_draw_dma2d_fill(task, dest, (int32_t)w, (int32_t)h, stride);
        }
        setup_cycles = DWT->CYCCNT - setup_started;
        s_stats.dma2d_profile_setup_cycles += (uint64_t)setup_cycles;
        s_stats.dma2d_profile_fill_setup_cycles += (uint64_t)setup_cycles;
        if (setup_cycles > s_stats.dma2d_profile_setup_cycles_max)
            s_stats.dma2d_profile_setup_cycles_max = setup_cycles;
    } else if (task->type == LV_DRAW_TASK_TYPE_IMAGE) {
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        lv_draw_image_dsc_t *dsc = (lv_draw_image_dsc_t *)task->draw_dsc;
        /* 局部变量：`setup_started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
        uint32_t setup_started;
        /* 局部变量：`setup_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t setup_cycles;

        if (dsc == NULL) {
            task->state = LV_DRAW_TASK_STATE_FINISHED;
            unit->task_act = NULL;
            lv_draw_dispatch_request();
            lvgl_dma2d_profile_record_dispatch(dispatch_started);
            return 1;
        }
        setup_started = DWT->CYCCNT;
        if (dsc->opa >= LV_OPA_MAX) lv_draw_dma2d_opaque_image(task, dsc, &task->area);
        else lv_draw_dma2d_image(task, dsc, &task->area);
        setup_cycles = DWT->CYCCNT - setup_started;
        s_stats.dma2d_profile_setup_cycles += (uint64_t)setup_cycles;
        s_stats.dma2d_profile_image_setup_cycles += (uint64_t)setup_cycles;
        if (setup_cycles > s_stats.dma2d_profile_setup_cycles_max)
            s_stats.dma2d_profile_setup_cycles_max = setup_cycles;
    } else {
        task->state = LV_DRAW_TASK_STATE_FINISHED;
        unit->task_act = NULL;
        lv_draw_dispatch_request();
        lvgl_dma2d_profile_record_dispatch(dispatch_started);
        return 1;
    }

    lvgl_dma2d_record_transfer(task);
    s_dma2d_profile_active_started_cycles = DWT->CYCCNT;
    s_dma2d_profile_active = 1U;
    lv_draw_dispatch_request();
    lvgl_dma2d_profile_record_dispatch(dispatch_started);
    return 1;
}


/**
 * @brief 阶段-6 低扰动 SW 绘制单元周期剖析。
 * @details LV_OS_NONE 下 LVGL 9.5 的 SW 分派每次同步执行恰好一个任务，因此可在不挂
 *          DRAW_TASK_ADDED 事件的情况下，直接测量真实软件渲染器的任务级 DWT 周期。
 *          这里先只读探查同一个 SW 任务，再调用原始分派；不改变任务状态/评分/visual tree。
 * @param type 当前软件绘制任务类型。
 * @param rounded_fill 1=当前填充属于圆角填充；0=普通填充。
 * @param cycles 待换算或统计的 DWT CPU 周期数。
 */
static void lvgl_sw_profile_record(lv_draw_task_type_t type, uint8_t rounded_fill, uint32_t cycles)
{
    ++s_stats.sw_profile_tasks;
    s_stats.sw_profile_cycles_total += (uint64_t)cycles;

    switch (type) {
        case LV_DRAW_TASK_TYPE_FILL:
            if (rounded_fill) {
                ++s_stats.sw_profile_fill_round_tasks;
                s_stats.sw_profile_fill_round_cycles += (uint64_t)cycles;
            } else {
                ++s_stats.sw_profile_fill_other_tasks;
                s_stats.sw_profile_fill_other_cycles += (uint64_t)cycles;
            }
            break;
        case LV_DRAW_TASK_TYPE_BORDER:
            ++s_stats.sw_profile_border_tasks;
            s_stats.sw_profile_border_cycles += (uint64_t)cycles;
            break;
        case LV_DRAW_TASK_TYPE_BOX_SHADOW:
            ++s_stats.sw_profile_shadow_tasks;
            s_stats.sw_profile_shadow_cycles += (uint64_t)cycles;
            break;
        case LV_DRAW_TASK_TYPE_LETTER:
        case LV_DRAW_TASK_TYPE_LABEL:
            ++s_stats.sw_profile_text_tasks;
            s_stats.sw_profile_text_cycles += (uint64_t)cycles;
            break;
        case LV_DRAW_TASK_TYPE_IMAGE:
            ++s_stats.sw_profile_image_tasks;
            s_stats.sw_profile_image_cycles += (uint64_t)cycles;
            break;
        case LV_DRAW_TASK_TYPE_LAYER:
            ++s_stats.sw_profile_layer_tasks;
            s_stats.sw_profile_layer_cycles += (uint64_t)cycles;
            break;
        default:
            ++s_stats.sw_profile_other_tasks;
            s_stats.sw_profile_other_cycles += (uint64_t)cycles;
            break;
    }
}

/**
 * @brief 透明包装 LVGL 软件绘制单元分派，按任务类型记录残余开销性能分析器 CPU 周期。
 * @param draw_unit LVGL 绘制单元指针；必须是安装钩子时确认的对应渲染器。
 * @param layer 当前 LVGL 绘制图层；其绘制缓冲所有权仍由 LVGL 调度器维护。
 * @return 原始软件绘制绘制单元 dispatch 的返回值；包装器只记录周期和任务类型，不改变调度结果。
 */
static int32_t lvgl_sw_profile_dispatch(lv_draw_unit_t *draw_unit, lv_layer_t *layer)
{
    /* 局部变量：`task`：当前 LVGL 绘制任务指针；生命周期由 LVGL 调度器拥有。 */
    lv_draw_task_t *task;
    /* 局部变量：`type`：当前绘制任务、事件或模式的枚举类型，用于选择对应统计/处理分支。 */
    lv_draw_task_type_t type = LV_DRAW_TASK_TYPE_NONE;
    /* 局部变量：`rounded_fill`：当前 SW 绘制任务是否属于圆角填充的布尔分类；仅用于残余开销性能分析器分桶统计。 */
    uint8_t rounded_fill = 0U;
    /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
    uint32_t start_cycles;
    /* 局部变量：`cycles`：本次操作消耗/间隔的 DWT 周期数。 */
    uint32_t cycles;
    /* 局部变量：`peek_start`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t peek_start;
    /* 局部变量：`result`：本函数准备返回或继续判定的中间结果。 */
    int32_t result;

    if (s_sw_original_dispatch == NULL || layer == NULL) return LV_DRAW_UNIT_IDLE;

    /* LVGL 9.5 SW 绘制单元 id 固定为 1；只读只读探查，不认领任务。原始分派随后会取得同一个任务。
     * 这会多做一次任务-列表 lookup，所以单独累计其周期，最终从 unattributed 中扣除。 */
    peek_start = DWT->CYCCNT;
    task = lv_draw_get_available_task(layer, NULL, LVGL_PORT_SW_DRAW_UNIT_ID);
    s_stats.sw_profile_peek_cycles += (uint64_t)(DWT->CYCCNT - peek_start);
    if (task != NULL) {
        type = task->type;
        if (type == LV_DRAW_TASK_TYPE_FILL && task->draw_dsc != NULL) {
            /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
            const lv_draw_fill_dsc_t *dsc = (const lv_draw_fill_dsc_t *)task->draw_dsc;
            rounded_fill = (uint8_t)(dsc->radius != 0);
        }
    }

    start_cycles = DWT->CYCCNT;
    result = s_sw_original_dispatch(draw_unit, layer);
    cycles = DWT->CYCCNT - start_cycles;

    ++s_stats.sw_profile_dispatch_calls;
    s_stats.sw_profile_dispatch_cycles += (uint64_t)cycles;
    if (result > 0 && task != NULL) lvgl_sw_profile_record(type, rounded_fill, cycles);
    return result;
}

/**
 * @brief 根据当前诊断/专项模式重新选择 DMA2D 绘制单元的评估器/分派包装链。
 */
static void lvgl_dma2d_refresh_draw_unit_callbacks(void)
{
    if (s_dma2d_unit == NULL || s_dma2d_original_evaluate == NULL || s_dma2d_original_dispatch == NULL) return;

    /* 评估器只在阈值/组合时包装；缓存-only 保持原生评估器。 */
    s_dma2d_unit->evaluate_cb = ((s_dma2d_opt.flags & LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD) != 0U)
                               ? lvgl_dma2d_threshold_evaluate : s_dma2d_original_evaluate;

    if (s_residual_profile_enabled) {
        /* 阶段-6 必须保持原生可接管资格/缓存辅助函数，只替换分派控制流做 DWT 分类。 */
        s_dma2d_unit->dispatch_cb = lvgl_dma2d_profile_dispatch;
    } else if (s_direct_rgb565_batch_enabled) {
        /* 生产环境直接模式只拦截自己的合成标记；其它所有普通任务继续走 LVGL 原生分派，避免专用优化泛化到未知业务对象。 */
        s_dma2d_unit->dispatch_cb = lvgl_dma2d_direct_marker_dispatch;
    } else if ((s_dma2d_opt.flags & LVGL_PORT_DMA2D_OPT_CACHE_AWARE) != 0U) {
        s_dma2d_unit->dispatch_cb = lvgl_dma2d_cache_aware_dispatch;
    } else if ((s_dma2d_opt.flags & LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD) != 0U) {
        s_dma2d_unit->dispatch_cb = lvgl_dma2d_counting_dispatch;
    } else {
        s_dma2d_unit->dispatch_cb = s_dma2d_original_dispatch;
    }

    if (s_sw_unit != NULL && s_sw_original_dispatch != NULL)
        s_sw_unit->dispatch_cb = s_residual_profile_enabled ? lvgl_sw_profile_dispatch : s_sw_original_dispatch;
}

/**
 * @brief 定位 LVGL 9.5 DMA2D 绘制单元，保存原生回调，并安装移植层的受控包装入口。
 * @return 1 表示 DMA2D 评估器钩子已经存在或安装成功；0 表示未找到兼容的 DMA2D 绘制单元，调用者必须保持原生回退路径。
 */
static uint8_t lvgl_dma2d_install_evaluator_hook(void)
{
    /* 局部变量：`unit`：当前 LVGL 绘制单元/硬件单元临时指针。 */
    lv_draw_unit_t *unit = LV_GLOBAL_DEFAULT()->draw_info.unit_head;

    while (unit != NULL) {
        if (unit->name != NULL && strcmp(unit->name, "DMA2D") == 0) {
            /* 局部变量：`fallback`：DMA2D 单元链表后的下一绘制单元；当前合同要求它必须是 LVGL 软件绘制单元，阈值拒绝的任务才有确定回退目标。 */
            lv_draw_unit_t *fallback = unit->next;

            if (unit->evaluate_cb == NULL || unit->dispatch_cb == NULL) return 0U;
            /* 当前阈值策略依赖严格的 DMA2D->SW 评估器顺序。LVGL 9.5 当前由
             * lv_draw_create_unit() 头插得到这条链；若未来 Pack 插入其它绘制单元/改序，
             * 宁可初始化 fail，也不让 256px 阈值悄悄转交给未知硬件 backend。 */
            if (fallback == NULL || fallback->name == NULL || strcmp(fallback->name, "SW") != 0 ||
                fallback->dispatch_cb == NULL) return 0U;
            s_dma2d_unit = unit;
            s_dma2d_original_evaluate = unit->evaluate_cb;
            s_dma2d_original_dispatch = unit->dispatch_cb;
            s_sw_unit = fallback;
            s_sw_original_dispatch = fallback->dispatch_cb;
            return 1U;
        }
        unit = unit->next;
    }
    return 0U;
}

/**
 * @brief 验证当前动画链表合同并武装阶段-12 快速重启，失败时保持原生安全路径。
 * @return 1 表示本轮成功扫描并按合同处理动画链表；0 表示内部动画状态不可用或动画数量不满足安全前提。
 */
static uint8_t lvgl_anim_fast_restart_arm(void)
{
    /* 局部变量：`state`：LVGL 全局动画状态对象的借用指针；包含动画链表及 `anim_list_changed` 等合同字段，本函数不拥有其生命周期。 */
    lv_anim_state_t *state = &LV_GLOBAL_DEFAULT()->anim_state;
    /* 局部变量：`a`：遍历 LVGL 真实动画链表时指向当前 `lv_anim_t` 的借用指针；遍历期间不得释放或替换链表节点。 */
    lv_anim_t *a;
    /* 局部变量：`count`：本轮实际扫描到的 LVGL 动画节点数量；最终必须与调用者声明的预期计数完全一致才允许专用快速路径继续。 */
    uint16_t count = 0U;
    /* 局部变量：`armed`：本轮扫描中已经成功切换到快速重启合同的动画数量。 */
    uint32_t armed = 0U;
    /* 局部变量：`need_arm`：本轮扫描中仍需要重新武装快速重启状态的动画数量。 */
    uint32_t need_arm = 0U;

    if (!s_anim_fast_restart_enabled || s_anim_fast_restart_expected_count == 0U) return 0U;

    /* 第一遍只验证完整动画列表，任何内部状态位都不修改。只有压力基准测试的“静态、固定持续时间、无生命周期回调、无限反向”合同成立时，
     * 后续快速重启优化才正确；验证失败必须做到零副作用。 */
    a = lv_ll_get_head(&state->anim_ll);
    while (a != NULL) {
        ++count;
        if (a->var == NULL || a->exec_cb == NULL || a->custom_exec_cb != NULL || a->start_cb != NULL ||
            a->completed_cb != NULL || a->deleted_cb != NULL || a->get_value_cb != NULL ||
            a->repeat_cnt != LV_ANIM_REPEAT_INFINITE || a->reverse_duration == 0U || a->duration == 0U ||
            a->is_paused || a->early_apply == 0U || a->path_cb == NULL) {
            ++s_stats.anim_fast_restart_fallbacks;
            return 0U;
        }
        if (!a->start_cb_called) ++need_arm;
        a = lv_ll_get_next(&state->anim_ll, a);
    }
    s_stats.anim_fast_restart_seen += (uint32_t)count;
    if (count != s_anim_fast_restart_expected_count) {
        ++s_stats.anim_fast_restart_fallbacks;
        return 0U;
    }

    if (need_arm != 0U) {
        a = lv_ll_get_head(&state->anim_ll);
        while (a != NULL) {
            if (!a->start_cb_called) {
                a->start_cb_called = 1U;
                ++armed;
            }
            a = lv_ll_get_next(&state->anim_ll, a);
        }
    }
    ++s_stats.anim_fast_restart_passes;
    s_stats.anim_fast_restart_armed += armed;
    return 1U;
}

/**
 * @brief 在启用阶段-13 专用工作器前，验证精确的压力动画合同。
 * @details 不在每个约 15/16 ms tick 都重复完整验证。LVGL 在动画启动/删除时会置 `anim_list_changed`；
 *          阶段-13 只有观察到该标志后才重新验证（典型场景是每 2 s 基准测试周期重建）。
 *          因此 steady-状态工作器始终保持 O(N) 单遍 linked-列表处理，不额外增加第二次 safety 扫描。
 */
static uint8_t lvgl_anim_ultra_validate(void)
{
    /* 局部变量：`state`：LVGL 全局动画状态对象的借用指针；包含动画链表及 `anim_list_changed` 等合同字段，本函数不拥有其生命周期。 */
    lv_anim_state_t *state = &LV_GLOBAL_DEFAULT()->anim_state;
    /* 局部变量：`a`：当前扫描到的真实动画节点，从动画链表头开始；只验证字段，不取得节点所有权。 */
    lv_anim_t *a = lv_ll_get_head(&state->anim_ll);
    /* 局部变量：`count`：本轮实际扫描到的 LVGL 动画节点数量；最终必须与调用者声明的预期计数完全一致才允许专用快速路径继续。 */
    uint16_t count = 0U;

    if (!s_anim_ultra_enabled || s_anim_ultra_expected_count == 0U) return 0U;

    while (a != NULL) {
        ++count;
        if (a->var == NULL || a->exec_cb == NULL || a->custom_exec_cb != NULL || a->start_cb != NULL ||
            a->completed_cb != NULL || a->deleted_cb != NULL || a->get_value_cb != NULL ||
            a->repeat_cnt != LV_ANIM_REPEAT_INFINITE || a->reverse_duration == 0U || a->duration == 0U ||
            a->repeat_delay != 0U || a->reverse_delay != 0U || a->is_paused || a->early_apply == 0U ||
            a->path_cb == NULL) {
            ++s_stats.anim_ultra_fallbacks;
            /* 验证尚未推进任何动画，因此可以立即停用 Ultra 并由调用者在同一 tick 跑 stock worker。
             * 不要让一个永久不满足合同的列表每 15ms 反复进入私有工作器。 */
            s_anim_ultra_enabled = 0U;
            s_anim_ultra_expected_count = 0U;
            s_anim_ultra_contract_valid = 0U;
            return 0U;
        }
        a = lv_ll_get_next(&state->anim_ll, a);
    }

    s_stats.anim_ultra_seen += (uint32_t)count;
    ++s_stats.anim_ultra_revalidations;
    if (count != s_anim_ultra_expected_count) {
        ++s_stats.anim_ultra_fallbacks;
        s_anim_ultra_enabled = 0U;
        s_anim_ultra_expected_count = 0U;
        s_anim_ultra_contract_valid = 0U;
        return 0U;
    }

    /* 已验证压力合同不存在启动/get-值/生命周期回调。保持这个内部位为 armed 正是阶段-12 快速重启的等价优化，
     * 阶段-13 把它折叠进单遍工作器后无需再单独做一次列表扫描。 */
    a = lv_ll_get_head(&state->anim_ll);
    while (a != NULL) {
        a->start_cb_called = 1U;
        a = lv_ll_get_next(&state->anim_ll, a);
    }
    state->anim_list_changed = false;
    s_anim_ultra_contract_valid = 1U;
    return 1U;
}

/**
 * @brief 在固定压力 Mixer 合同下，与 LVGL 9.5 动画 tick 等价的专用单遍实现。
 * @return 1=当前 tick 已经被 Ultra 消费（包括执行 callback 后发现链表变化而安全中止）；
 *         0=在执行任何 exec callback 前拒绝 Ultra，调用者必须在同一 tick 运行原生工作器。
 *
 * 通用 LVGL 工作器必须防御 pause、回调修改列表、one-shot 删除、自定义执行/启动/completed/deleted/get-值回调，
 * 以及并发动画 replacement；固定压力基准测试完全不使用这些特性。经过完整合同验证后，本实现可以安全地：
 * - 整个列表只读取一次 `lv_tick_get()`，而不是原生 `lv_tick_elaps()+last_timer_run` 对每条动画产生两次 tick 读取；
 * - 单遍遍历列表，不使用运行轮次 / 从链表头重新开始防御机械；
 * - 在本地直接完成无限循环反向重启，不再调用 `remove_concurrent_anims()`。
 * 每个 `lv_anim_t` 中保存的原始路径与执行回调仍照常执行，因此可见动画数学不变。
 */
static uint8_t lvgl_anim_ultra_refr_now(void)
{
    /* 局部变量：`state`：LVGL 全局动画状态对象的借用指针；包含动画链表及 `anim_list_changed` 等合同字段，本函数不拥有其生命周期。 */
    lv_anim_state_t *state = &LV_GLOBAL_DEFAULT()->anim_state;
    /* 局部变量：`a`：遍历 LVGL 真实动画链表时指向当前 `lv_anim_t` 的借用指针；遍历期间不得释放或替换链表节点。 */
    lv_anim_t *a;
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now;
    /* 局部变量：`count`：本轮实际扫描到的 LVGL 动画节点数量；最终必须与调用者声明的预期计数完全一致才允许专用快速路径继续。 */
    uint16_t count = 0U;

    if (!s_anim_ultra_enabled) return 0U;
    if (!s_anim_ultra_contract_valid || state->anim_list_changed) {
        if (!lvgl_anim_ultra_validate()) return 0U;
    }

    now = lv_tick_get();
    state->anim_run_round = state->anim_run_round ? false : true;
    state->anim_list_changed = false;
    a = lv_ll_get_head(&state->anim_ll);
    while (a != NULL) {
        /* 局部变量：`elapsed`：当前动画自上次定时器工作器执行以来经过的 LVGL tick 数；Ultra 工作器用它推进 `act_time`。 */
        uint32_t elapsed = now - a->last_timer_run;

        ++count;
        a->last_timer_run = now;
        a->run_round = state->anim_run_round;
        a->act_time += (int32_t)elapsed;

        if (a->act_time >= 0) {
            /* 局部变量：`act_time_original`：Ultra 工作器修改动画活动时间前保存的原值；必要时用于保持与 LVGL 原生语义一致。 */
            int32_t act_time_original = a->act_time;
            /* 局部变量：`clipped`：Ultra 工作器对当前动画活动时间做边界夹紧后的值；保证后续路径回调不会接收超出本段持续时间的时间。 */
            int32_t clipped = act_time_original;
            /* 局部变量：`new_value`：本轮准备提交的新状态/下一状态临时值，只有通过后续校验才会生效。 */
            int32_t new_value;

            if (clipped > a->duration) clipped = a->duration;
            a->act_time = clipped;
            new_value = a->path_cb(a);
            if (new_value != a->current_value) {
                a->current_value = new_value;
                a->exec_cb(a->var, new_value);
            }

            /* 压力回调按合同不得修改动画列表。如果未来某个回调违反该约束并触发列表变化，
             * 当前遍历会在安全点停止信任 Ultra，并在下一 tick 回到验证/原生路径，而不是继续沿已经变化的链表冒险遍历。 */
            if (state->anim_list_changed) {
                ++s_stats.anim_ultra_fallbacks;
                ++s_stats.anim_ultra_runtime_aborts;
                /* 当前 tick 已经执行过至少一个 exec callback，绝不能立即再跑一次 stock worker。
                 * 清除 enable 让下一 tick 回到原生路径；`lvgl_anim_advance_once()` 使用进入 tick 时的快照，
                 * 因此这里停用不会造成同 tick 双推进。 */
                s_anim_ultra_enabled = 0U;
                s_anim_ultra_expected_count = 0U;
                s_anim_ultra_contract_valid = 0U;
                return 1U;
            }

            /* 镜像 LVGL 9.5 原生防护：只有未裁剪的 `act_time` 合理时才恢复它。虽然已验证压力回调不会修改 `act_time`，
             * 仍保留 `< 2*duration` 规则，使发生延迟的大 tick 与原始 `anim_timer()` 一致，而不会把任意大的 overrun 带入下一段。 */
            if (act_time_original < (a->duration * 2)) a->act_time = act_time_original;
            if (a->act_time >= a->duration) {
                /* 局部变量：`over_time`：动画越过当前 play/重复时间边界的超出量，用于计算下一阶段的活动时间。 */
                int32_t over_time = (a->act_time > a->duration) ? (a->act_time - a->duration) : 0;
                /* 局部变量：`tmp`：Ultra 动画端点/时间交换时使用的整数暂存值；只用于保持原值不丢失。 */
                int32_t tmp;
                /* 局部变量：`was_forward`：处理重复/playback 切换前动画方向的快照，用于决定端点和下一段方向。 */
                uint8_t was_forward = (a->reverse_play_in_progress == 0U) ? 1U : 0U;

                /* 这里实现的是 LVGL 9.5 `anim_completed_handler()` 在“重复/反向延迟均为 0”的精确子集：
                 * forward->反向通过赋值 `-reverse_delay`（即 0）丢弃 over_time；反向->forward 在 0 重复延迟后保留 over_time。
                 * 无限循环重复合同保证不会进入重复-计数递减或删除路径。 */
                a->act_time = was_forward ? 0 : over_time;
                a->reverse_play_in_progress = was_forward ? 1U : 0U;
                tmp = a->start_value;
                a->start_value = a->end_value;
                a->end_value = tmp;
                tmp = a->duration;
                a->duration = (int32_t)a->reverse_duration;
                a->reverse_duration = (uint32_t)tmp;
                a->start_cb_called = 1U;
            }
        }

        a = lv_ll_get_next(&state->anim_ll, a);
    }

    if (count != s_anim_ultra_expected_count) {
        ++s_stats.anim_ultra_fallbacks;
        ++s_stats.anim_ultra_runtime_aborts;
        s_anim_ultra_enabled = 0U;
        s_anim_ultra_expected_count = 0U;
        s_anim_ultra_contract_valid = 0U;
        return 1U;
    }
    ++s_stats.anim_ultra_ticks;
    return 1U;
}

/**
 * @brief 把 HAL 毫秒 Tick 直接提供给 LVGL，保持 32 位自然回绕语义。
 * @return 当前 HAL 毫秒 tick，允许 32 位自然回绕；仅用于 LVGL 的单调时间差计算。
 */
static uint32_t lvgl_tick_get(void)
{
    return HAL_GetTick();
}

/**
 * @brief 为一次 LVGL 渲染处理函数建立干净的 DMA2D 诊断窗口。
 * @return 1=DMA2D 空闲，可安全进入 LVGL；0=外设仍忙/时钟异常，本次禁止启动新的绘制。
 *
 * @note 这不是“第三个 DMA2D 所有者”。函数只检查启动并清粘滞标志，不改传输配置。
 *       如果这里发现忙，继续进入 LVGL 会允许原生绘制单元覆盖另一个使用者的寄存器，因此
 *       宁可本轮跳过处理函数，并把冲突暴露在统计中。
 */
static uint8_t lvgl_dma2d_begin_native_window(void)
{
    s_native_status_captured = 0U;

    if (__HAL_RCC_DMA2D_IS_CLK_ENABLED() == 0U) {
        ++s_stats.native_dma2d_error_hits;
        return 0U;
    }
    if ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        ++s_stats.native_dma2d_busy_conflicts;
        return 0U;
    }

    DMA2D->IFCR = LVGL_PORT_DMA2D_ALL_FLAGS;
    __DSB();
    return 1U;
}

/**
 * @brief 在 LCD 桥接覆盖 DMA2D 状态前截取本次原生绘制的粘滞标志。
 * @return 1=未观察到原生 DMA2D 硬件错误/未完成传输；0=忙或 CE/CAE/TE。
 *
 * `TC` 是粘滞标志：只要本次处理函数至少完成过一笔 DMA2D 传输，处理函数返回时就可观察到。
 * 但整帧线序桥接也使用同一 DMA2D，并会清这些标志。因此最可靠的采样点是 LVGL 已完成
 * 原生绘制、刚进入刷新提交回调、桥接尚未启动之时。无刷新提交的处理函数由 end-窗口补采。
 */
static uint8_t lvgl_dma2d_capture_native_status(void)
{
    /* 局部变量：`isr`：硬件中断状态寄存器的一次快照；先读取再按该快照判断完成/错误标志，避免多次读取时状态变化。 */
    uint32_t isr;

    if (s_native_status_captured) return 1U;
    s_native_status_captured = 1U;

    if ((DMA2D->CR & DMA2D_CR_START) != 0U) {
        ++s_stats.native_dma2d_busy_conflicts;
        return 0U;
    }

    isr = DMA2D->ISR;
    if ((isr & DMA2D_FLAG_TC) != 0U) ++s_stats.native_dma2d_handler_hits;
    if ((isr & LVGL_PORT_DMA2D_ERROR_FLAGS) != 0U) ++s_stats.native_dma2d_error_hits;
    DMA2D->IFCR = LVGL_PORT_DMA2D_ALL_FLAGS;
    __DSB();
    return ((isr & LVGL_PORT_DMA2D_ERROR_FLAGS) == 0U) ? 1U : 0U;
}

/** @brief 无刷新提交的定时器处理函数在返回时补采原生 DMA2D 诊断状态。 */
static void lvgl_dma2d_end_native_window(void)
{
    if (!s_native_status_captured) (void)lvgl_dma2d_capture_native_status();
}

/** @brief 生成某条 allocator red-zone 中指定 word 的确定性哨兵值。 */
static uint32_t lvgl_allocator_guard_word(uint32_t guard_index, uint32_t word_index)
{
    return (uint32_t)(LVGL_PORT_POOL_GUARD_BASE ^ (guard_index * 0x01010101UL) ^ (word_index * 0x11111111UL));
}

/** @brief 在固定偏移写入一整条 32B allocator red-zone，并记录其位置。 */
static uint8_t lvgl_allocator_guard_add(uint32_t offset)
{
    uint32_t i;
    uint32_t guard_index = (uint32_t)s_lvgl_pool_guard_count;
    uint32_t *words;

    if (guard_index >= (LVGL_PORT_EXTRA_POOL_MAX_COUNT + 1UL) ||
        offset > (LVGL_PORT_EXTRA_HEAP_STORAGE_BYTES - LVGL_PORT_POOL_GUARD_BYTES)) return 0U;
    if ((offset & (MEM_CACHE_LINE_SIZE - 1UL)) != 0U) return 0U;

    s_lvgl_pool_guard_offsets[guard_index] = offset;
    words = (uint32_t *)(void *)&s_lvgl_extra_heap[offset];
    for (i = 0U; i < (uint32_t)LVGL_PORT_POOL_GUARD_WORDS; ++i)
        words[i] = lvgl_allocator_guard_word(guard_index, i);
    ++s_lvgl_pool_guard_count;
    return 1U;
}

/**
 * @brief 只读固定地址 red-zone，不进入 TLSF pool/free-list 的轻量完整性检查。
 * @return 1=全部 guard 完整；0=布局非法或至少一个 word 被改写。
 */
static uint8_t lvgl_allocator_guards_ok(void)
{
    uint32_t guard_index;

    if (s_lvgl_pool_guard_count == 0U) return (s_lvgl_extra_pool_count == 0U) ? 1U : 0U;
    for (guard_index = 0U; guard_index < (uint32_t)s_lvgl_pool_guard_count; ++guard_index) {
        uint32_t i;
        uint32_t offset = s_lvgl_pool_guard_offsets[guard_index];
        const volatile uint32_t *words;
        if (offset > (LVGL_PORT_EXTRA_HEAP_STORAGE_BYTES - LVGL_PORT_POOL_GUARD_BYTES) ||
            (offset & (MEM_CACHE_LINE_SIZE - 1UL)) != 0U) goto bad;
        words = (const volatile uint32_t *)(const void *)&s_lvgl_extra_heap[offset];
        for (i = 0U; i < (uint32_t)LVGL_PORT_POOL_GUARD_WORDS; ++i) {
            if (words[i] != lvgl_allocator_guard_word(guard_index, i)) goto bad;
        }
    }
    s_lvgl_pool_guard_last_bad = 0xFFU;
    return 1U;

bad:
    s_lvgl_pool_guard_last_bad = (uint8_t)guard_index;
    ++s_lvgl_pool_guard_failures;
    return 0U;
}

/**
 * @brief 调用 LVGL 内存分配器 monitor 刷新当前堆总量、空闲量和最大连续块诊断快照。
 */
static void lvgl_snapshot_memory(void)
{
    /* 局部变量：`mon`：LVGL 内存监视结构或本地内存状态快照；用于初始化/健康检查而不持有内存分配器内部对象。 */
    lv_mem_monitor_t mon;

    if (s_core_initialized && s_allocator_ready) {
        lv_mem_monitor(&mon);
        s_mem_info.total_size = (uint32_t)mon.total_size;
        s_mem_info.free_size = (uint32_t)mon.free_size;
        s_mem_info.free_biggest_size = (uint32_t)mon.free_biggest_size;
    }
    s_mem_info.extra_pool_address = (s_lvgl_extra_pool_count != 0U)
                                    ? (uint32_t)(uintptr_t)&s_lvgl_extra_heap[LVGL_PORT_POOL_GUARD_BYTES] : 0U;
    s_mem_info.extra_pool_count = s_lvgl_extra_pool_count;
    s_mem_info.extra_pool_target_count = (uint8_t)LVGL_PORT_EXTRA_POOL_MAX_COUNT;
    s_mem_info.pool_guard_count = s_lvgl_pool_guard_count;
    s_mem_info.pool_guard_last_bad = s_lvgl_pool_guard_last_bad;
    s_mem_info.pool_guard_failures = s_lvgl_pool_guard_failures;
    s_mem_info.tlsf_pool_limit = LVGL_PORT_TLSF_POOL_LIMIT_BYTES;
    s_mem_info.extra_pool_chunk_size = LVGL_PORT_EXTRA_POOL_BYTES;
    s_mem_info.init_status = (uint8_t)s_init_status;
    s_mem_info.wt_mpu_ready = BSP_Memory_IsLvglDma2dMpuReady();
}

/**
 * @brief 结束一笔 LVGL 刷新提交：按成功/失败记账并只在源绘制缓冲已可复用时调用 `lv_display_flush_ready()`。
 * @param success 1=本次刷新提交源数据已安全转交并可释放；0=提交失败。
 */
static void lvgl_finish_flush(uint8_t success)
{
    if (!s_flush_waiting || s_display == NULL) return;

    s_flush_waiting = 0U;
    s_pending_pixels = NULL;
    if (success) ++s_stats.flush_completed;
    else ++s_stats.flush_errors;
    lv_display_flush_ready(s_display);
}

/**
 * @brief 尝试把因 LCD 忙而暂存的整帧刷新提交重新提交给线序帧缓冲桥接。
 */
static void lvgl_try_submit_pending(void)
{
    /* 局部变量：`error_before`：当前错误码/错误计数临时快照，用于失败路径与诊断记账。 */
    uint32_t error_before;
    /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
    uint32_t start_cycles;
    /* 局部变量：`bridge_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t bridge_cycles;
    /* 局部变量：`lcd_busy_before`：提交待处理刷新提交前 LCD DMA 忙状态快照，用于区分立即启动与排队接受。 */
    uint8_t lcd_busy_before;
    /* 局部变量：`accepted`：当前提交/认领请求是否被底层驱动接受的布尔结果。 */
    uint8_t accepted;

    if (!s_flush_waiting || s_pending_pixels == NULL) return;
    if (!s_wire_present_pipeline_enabled && LCD_IsBusy()) {
        ++s_stats.flush_deferred;
        return;
    }
    if (s_wire_present_pipeline_enabled && LCD_IsWirePipelineQueued()) {
        ++s_stats.flush_deferred;
        ++s_stats.wire_pipeline_deferred;
        return;
    }

    error_before = LCD_GetErrorCount();
    lcd_busy_before = LCD_IsBusy();
    start_cycles = DWT->CYCCNT;
    ++s_stats.dma2d_bridge_calls;
    accepted = s_wire_present_pipeline_enabled ?
               LCD_TryQueueRGB565FrameDma2D(s_pending_pixels, LVGL_PORT_FRAME_BYTES) :
               LCD_TryPresentRGB565FrameDma2D(s_pending_pixels, LVGL_PORT_FRAME_BYTES);
    if (accepted) {
        bridge_cycles = DWT->CYCCNT - start_cycles;
        s_stats.dma2d_bridge_cycles_last = bridge_cycles;
        s_stats.dma2d_bridge_cycles_total += (uint64_t)bridge_cycles;
        if (s_inside_timer_handler) s_stats.dma2d_bridge_cycles_in_handler_total += (uint64_t)bridge_cycles;
        else s_stats.dma2d_bridge_cycles_outside_handler_total += (uint64_t)bridge_cycles;
        if (bridge_cycles > s_stats.dma2d_bridge_cycles_max)
            s_stats.dma2d_bridge_cycles_max = bridge_cycles;
        ++s_stats.flush_submitted;
        if (s_wire_present_pipeline_enabled) {
            if (lcd_busy_before) ++s_stats.wire_pipeline_accept_busy;
            else ++s_stats.wire_pipeline_accept_idle;
        }

        /* DMA2D 已把整帧复制进 LCD BSP 自己的线序-顺序帧缓冲；SPI DMA 之后只读目标帧，
         * 所以 LVGL 源绘制缓冲此刻即可安全释放。这样下一帧软件渲染可以与当前 SPI 传输重叠。 */
        lvgl_finish_flush(1U);
        return;
    }

    bridge_cycles = DWT->CYCCNT - start_cycles;
    s_stats.dma2d_bridge_cycles_last = bridge_cycles;
    s_stats.dma2d_bridge_cycles_total += (uint64_t)bridge_cycles;
    if (s_inside_timer_handler) s_stats.dma2d_bridge_cycles_in_handler_total += (uint64_t)bridge_cycles;
    else s_stats.dma2d_bridge_cycles_outside_handler_total += (uint64_t)bridge_cycles;
    if (bridge_cycles > s_stats.dma2d_bridge_cycles_max)
        s_stats.dma2d_bridge_cycles_max = bridge_cycles;

    if (LCD_GetErrorCount() != error_before) lvgl_finish_flush(0U);
    else {
        ++s_stats.flush_deferred;
        if (s_wire_present_pipeline_enabled) ++s_stats.wire_pipeline_deferred;
    }
}

/**
 * @brief LVGL 显示刷新提交回调；把标准 RGB565 完整绘制缓冲交给 LCD/DMA2D 线序桥接，并维护源缓冲所有权。
 * @param display 触发刷新提交的 LVGL 显示；本工程正常应等于移植层创建的唯一显示。
 * @param area 本次刷新提交的 LVGL 区域描述；FULL 模式正常为整屏。
 * @param px_map LVGL 提供的标准 RGB565 源绘制缓冲首地址。
 */
static void lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map)
{
    /* 局部变量：`full_width`：当前刷新提交是否覆盖显示完整逻辑宽度的布尔判定。 */
    int32_t full_width = (int32_t)LCD_GetWidth();
    /* 局部变量：`full_height`：当前刷新提交是否覆盖显示完整逻辑高度的布尔判定。 */
    int32_t full_height = (int32_t)LCD_GetHeight();

    ++s_stats.flush_requests;
    if (display != s_display || area == NULL || px_map == NULL || s_flush_waiting ||
        area->x1 != 0 || area->y1 != 0 || area->x2 != (full_width - 1) ||
        area->y2 != (full_height - 1)) {
        ++s_stats.flush_errors;
        if (display != NULL) lv_display_flush_ready(display);
        return;
    }

    /* 这是原生 DMA2D 与整帧桥接之间唯一可靠的状态观测点：桥接会清 DMA2D 标志。
     * 原生绘制若留下硬件错误，不把可能不完整的帧继续提交到 LCD。 */
    if (!lvgl_dma2d_capture_native_status()) {
        ++s_stats.flush_errors;
        lv_display_flush_ready(display);
        return;
    }

    s_pending_pixels = px_map;
    s_flush_waiting = 1U;
    lvgl_try_submit_pending();
}

/**
 * @brief 对移植层/LCD 的通用生产环境配置做运行时回读，返回统一失败位图。
 * @return 生产环境健康失败位掩码；0 表示全部强制合同成立，非 0 的每一位对应一个具体健康检查失败项。
 */
static uint32_t lvgl_production_health_mask(void)
{
    /* 局部变量：`fail`：当前健康检查累计的失败位掩码；每一位代表一个独立生产环境合同。 */
    uint32_t fail = 0U;
    /* 局部变量：`bus`：当前 BSP 统计结构的本地快照；读取后只用于判断或输出，不直接修改底层驱动状态。 */
    LCD_SpiBusStats bus;
    /* 局部变量：`fast_spi`：当前 SPI 配置/状态读回临时值，用于运行时合同核对。 */
    LCD_FastSpiStats fast_spi;

    memset(&bus, 0, sizeof(bus));
    memset(&fast_spi, 0, sizeof(fast_spi));
    LCD_GetSpiBusStats(&bus);
    LCD_GetFastSpiStats(&fast_spi);

    if (!s_production_defaults_configured) fail |= LVGL_PORT_PROD_FAIL_NOT_CONFIGURED;
    if (!s_initialized) fail |= LVGL_PORT_PROD_FAIL_NOT_INITIALIZED;
    if (s_dma2d_opt.flags != 0U || !s_dma2d_opt.hook_ready)
        fail |= LVGL_PORT_PROD_FAIL_DMA2D_POLICY;
    if (!s_anim_invalidation_batch_enabled) fail |= LVGL_PORT_PROD_FAIL_INV_BATCH;
    if (!s_timer_deadline_gating_enabled) fail |= LVGL_PORT_PROD_FAIL_TIMER_GATE;
    if (!s_high_rate_timers_enabled || s_high_rate_timer_period_ms != LVGL_PORT_PRODUCTION_TIMER_PERIOD_MS)
        fail |= LVGL_PORT_PROD_FAIL_TIMER_RATE;
    if (!s_wire_present_pipeline_enabled) fail |= LVGL_PORT_PROD_FAIL_WIRE_PIPE;
    if (!LCD_IsFastSpiChainEnabled()) fail |= LVGL_PORT_PROD_FAIL_SPI_FAST;
    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0U) fail |= LVGL_PORT_PROD_FAIL_DWT_CYCCNT;

    /* CubeMX `.ioc` 始终是硬件配置唯一真值；这里的检测全部只读，禁止移植层运行时偷偷重配 RCC/SPI/DMA 来“修正”工程。 */
    if (bus.kernel_hz != 160000000UL || bus.baud_hz != 80000000UL ||
        bus.spi_fifo_threshold_data != 4U || bus.dma_mem_data_bytes != 4U ||
        bus.dma_periph_data_bytes != 4U || bus.dma_packing_factor != 4U ||
        bus.dma_fifo_enabled == 0U || bus.dma_mem_burst != 4U || bus.dma_periph_burst != 1U)
        fail |= LVGL_PORT_PROD_FAIL_SPI_FEED;
    if (bus.hal_error_count != 0U || bus.dma_error_count != 0U ||
        fast_spi.errors != 0U || LCD_GetErrorCount() != 0U)
        fail |= LVGL_PORT_PROD_FAIL_IO_ERROR;
    if (s_stats.native_dma2d_error_hits != 0U || s_stats.native_dma2d_busy_conflicts != 0U ||
        s_stats.flush_errors != 0U || s_stats.batch_compose_errors != 0U ||
        s_stats.direct_rgb565_errors != 0U || s_stats.wire_pipeline_drops != 0U ||
        s_stats.anim_ultra_fallbacks != 0U)
        fail |= LVGL_PORT_PROD_FAIL_RENDER_ERROR;
    return fail;
}

/** 这里只应用对所有普通 LVGL 页面都成立的通用策略；压力专属直接/Ultra 继续归演示管理，绝不自动套到未知业务页面。 */
static uint8_t lvgl_apply_production_defaults(void)
{
    if (!s_initialized || !s_timer_profile_hook_ready || !LCD_IsInitialized()) {
        s_production_defaults_configured = 0U;
        ++s_production_apply_failures;
        return 0U;
    }

    /* 阶段-5B 的缓存绕过与小任务阈值都已被真机证明对产品性能中性，因此生产环境 DMA2D 策略保持原生，不常驻这些实验分支。 */
    LVGL_Port_SetDma2dOptimization(0U, LVGL_PORT_DMA2D_DEFAULT_FILL_MIN_PIXELS,
                                   LVGL_PORT_DMA2D_DEFAULT_IMAGE_MIN_PIXELS);
    LVGL_Port_SetResidualProfiling(0U);
    LVGL_Port_SetAnimationFastRestart(0U, 0U);
    LVGL_Port_SetUltraAnimationEngine(0U, 0U);
    LVGL_Port_SetAnimationInvalidationBatching(1U);
    LVGL_Port_SetTimerDeadlineGating(1U);
    LVGL_Port_SetWirePresentPipeline(1U);
    LCD_SetFastSpiChainEnabled(1U);
    if (!LVGL_Port_SetHighRateTimers(1U, LVGL_PORT_PRODUCTION_TIMER_PERIOD_MS)) {
        s_production_defaults_configured = 0U;
        ++s_production_apply_failures;
        return 0U;
    }

    /* 自检前先发布 `configured=1`，因为 `NOT_CONFIGURED` 本身就是健康状态 mask 的一部分；否则自检会因尚未发布状态而必然失败。 */
    s_production_defaults_configured = 1U;
    if (lvgl_production_health_mask() != 0U) {
        s_production_defaults_configured = 0U;
        ++s_production_apply_failures;
        return 0U;
    }
    return 1U;
}

/**
 * @brief 生成当前通用生产环境优化链的只读状态快照。
 * @param out_status 调用者提供的输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Port_GetProductionStatus(LVGL_PortProductionStatus *out_status)
{
    /* 局部变量：`bus`：当前 BSP 统计结构的本地快照；读取后只用于判断或输出，不直接修改底层驱动状态。 */
    LCD_SpiBusStats bus;

    if (out_status == NULL) return;
    memset(out_status, 0, sizeof(*out_status));
    memset(&bus, 0, sizeof(bus));
    LCD_GetSpiBusStats(&bus);

    out_status->configured = s_production_defaults_configured;
    out_status->initialized = s_initialized;
    out_status->dma2d_stock = (uint8_t)(s_dma2d_opt.flags == 0U && s_dma2d_opt.hook_ready);
    out_status->invalidation_batching = s_anim_invalidation_batch_enabled;
    out_status->timer_deadline_gating = s_timer_deadline_gating_enabled;
    out_status->high_rate_timers = s_high_rate_timers_enabled;
    out_status->wire_pipeline = s_wire_present_pipeline_enabled;
    out_status->spi_fast_chain = LCD_IsFastSpiChainEnabled();
    out_status->dwt_cycle_counter = (uint8_t)((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0U);
    out_status->spi_feed_valid = (uint8_t)(bus.kernel_hz == 160000000UL && bus.baud_hz == 80000000UL &&
                                           bus.spi_fifo_threshold_data == 4U && bus.dma_mem_data_bytes == 4U &&
                                           bus.dma_periph_data_bytes == 4U && bus.dma_packing_factor == 4U &&
                                           bus.dma_fifo_enabled != 0U && bus.dma_mem_burst == 4U &&
                                           bus.dma_periph_burst == 1U);
    out_status->timer_period_ms = s_high_rate_timer_period_ms;
    out_status->health_mask = lvgl_production_health_mask();
    out_status->apply_failures = s_production_apply_failures;
}

/**
 * @brief 判断移植层是否已经完整初始化且生产环境健康位图为零。
 * @return 1 表示移植层已完整初始化且当前生产环境健康掩码为 0；否则返回 0。
 */
uint8_t LVGL_Port_IsProductionReady(void)
{
    return (uint8_t)(s_production_defaults_configured && lvgl_production_health_mask() == 0U);
}

/**
 * @brief 建立 LVGL 核心/内存分配器/显示/绘制缓冲区，并一次性应用所有已验证的通用生产环境默认优化。
 * @return 1 表示 LVGL 核心、显示驱动、内存、计时器和生产环境默认策略全部建立成功；0 表示初始化未达到可供业务页面使用的发布条件。
 */
uint8_t LVGL_Port_Init(void)
{
    /* 局部变量：`mon`：LVGL 内存监视结构或本地内存状态快照；用于初始化/健康检查而不持有内存分配器内部对象。 */
    lv_mem_monitor_t mon;
    /* 局部变量：`probe`：初始化阶段用于验证 SDRAM/内存分配器是否可读写的短生命周期探针地址或结果。 */
    void *probe;

    /* LCD 尚未就绪时允许以后重试；一旦已经调用 lv_init()，任何后续失败都保持为
     * 粘滞 failure。LVGL 没有为这种“半初始化后直接重跑 lv_init()”提供安全合同。 */
    if (s_initialized) return LVGL_Port_IsProductionReady();
    if (s_core_initialized) return 0U;

    memset(&s_stats, 0, sizeof(s_stats));
    memset(&s_mem_info, 0, sizeof(s_mem_info));
    memset(s_lvgl_frame_a, 0, sizeof(s_lvgl_frame_a));
    memset(s_lvgl_frame_b, 0, sizeof(s_lvgl_frame_b));
    memset(s_lvgl_extra_pools, 0, sizeof(s_lvgl_extra_pools));
    memset(s_lvgl_pool_guard_offsets, 0, sizeof(s_lvgl_pool_guard_offsets));
    s_lvgl_extra_pool_count = 0U;
    s_lvgl_pool_guard_count = 0U;
    s_lvgl_pool_guard_last_bad = 0xFFU;
    s_lvgl_pool_guard_failures = 0U;
    s_display = NULL;
    s_pending_pixels = NULL;
    s_flush_waiting = 0U;
    s_native_status_captured = 0U;
    s_inside_timer_handler = 0U;
    s_direct_rgb565_disable_pending = 0U;
    s_anim_timer = NULL;
    s_refr_timer = NULL;
    s_anim_post_cb = NULL;
    s_timer_profile_hook_ready = 0U;
    memset(s_dma2d_immutable, 0, sizeof(s_dma2d_immutable));
    s_dma2d_unit = NULL;
    s_dma2d_original_evaluate = NULL;
    s_dma2d_original_dispatch = NULL;
    s_sw_unit = NULL;
    s_sw_original_dispatch = NULL;
    s_residual_profile_enabled = 0U;
    s_anim_invalidation_batch_enabled = 0U;
    s_direct_rgb565_batch_enabled = 0U;
    s_direct_rgb565_marker_src = NULL;
    s_direct_rgb565_sprites = NULL;
    s_direct_rgb565_sprite_count = 0U;
    s_anim_fast_restart_enabled = 0U;
    s_anim_fast_restart_expected_count = 0U;
    s_anim_ultra_enabled = 0U;
    s_anim_ultra_contract_valid = 0U;
    s_anim_ultra_expected_count = 0U;
    s_timer_deadline_gating_enabled = 0U;
    s_timer_deadline_valid = 0U;
    s_timer_deadline_tick = 0U;
    s_high_rate_timers_enabled = 0U;
    s_high_rate_timer_period_ms = LV_DEF_REFR_PERIOD;
    s_wire_present_pipeline_enabled = 0U;
    s_production_defaults_configured = 0U;
    s_production_apply_failures = 0U;
    s_dma2d_profile_active = 0U;
    s_dma2d_profile_active_started_cycles = 0U;
    s_dma2d_opt.flags = LVGL_PORT_DMA2D_DEFAULT_FLAGS;
    s_dma2d_opt.hook_ready = 0U;
    s_dma2d_opt.immutable_range_count = 0U;
    s_dma2d_opt.reserved = 0U;
    s_dma2d_opt.fill_min_pixels = LVGL_PORT_DMA2D_DEFAULT_FILL_MIN_PIXELS;
    s_dma2d_opt.image_min_pixels = LVGL_PORT_DMA2D_DEFAULT_IMAGE_MIN_PIXELS;
    s_core_initialized = 0U;
    s_allocator_ready = 0U;
    s_active = 0U;
    s_init_status = LVGL_PORT_INIT_NOT_RUN;
    s_mem_info.extra_pool_address = 0U;

    if (!LCD_IsInitialized()) {
        s_init_status = LVGL_PORT_INIT_LCD_NOT_READY;
        lvgl_snapshot_memory();
        return 0U;
    }

    /* DWT 同时承担 DMA2D 超时安全保护和周期诊断。独立使用 LCD+LVGL 集成不能依赖 `app_perf_init()` 或摄像头 SCCB
     * “顺便开启 DWT”这种隐式副作用；移植层初始化必须自己验证 CYCCNT 可用。 */
    if (!lvgl_dwt_ensure_cycle_counter()) {
        s_init_status = LVGL_PORT_INIT_DWT_UNAVAILABLE;
        lvgl_snapshot_memory();
        return 0U;
    }

    /* 阶段-2 的正确性依赖链接器与 MPU 同时把所有 LVGL DMA2D 可写内存放在 WT 区。
     * 这里先验证本移植层自己掌握的绘制缓冲区 / extra 堆；内建 work_mem_int 的地址
     * 在 lv_init() 之后通过第一次内存分配器探针间接观察，并由分散加载文件区域负责放置。 */
    if (!BSP_Memory_IsLvglDma2dMpuReady() ||
        !BSP_Memory_IsWriteThroughSdram(s_lvgl_frame_a, sizeof(s_lvgl_frame_a)) ||
        !BSP_Memory_IsWriteThroughSdram(s_lvgl_frame_b, sizeof(s_lvgl_frame_b)) ||
        !BSP_Memory_IsWriteThroughSdram(s_lvgl_extra_heap, sizeof(s_lvgl_extra_heap))) {
        s_init_status = LVGL_PORT_INIT_MEMORY_POLICY_INVALID;
        lvgl_snapshot_memory();
        return 0U;
    }

    /* lv_global/TLSF 控制状态留片内 SRAM；内建 work_mem_int 由分散加载文件捕获到 WT SDRAM。
     * LVGL 9.5 的 DMA2D 绘制单元会在 lv_init() 内创建；interrupt=0 + LV_OS_NONE 使它保持
     * 轮询/裸机模式。它与 LCD BSP 的整帧桥接只在渲染/刷新提交两个阶段分时使用 DMA2D。 */
    lv_init();
    s_core_initialized = 1U;

    /* LVGL 9.5 的 STM32 DMA2D 初始化即使在 `LV_USE_DRAW_DMA2D_INTERRUPT=0` 时也会打开 NVIC 行；
     * 当前项目明确使用 LV_OS_NONE + 轮询传输，因此这里把 NVIC 状态也收敛到该合同。
     * 原生绘制写 CR 时不会置 TCIE；LCD 桥接同样轮询，所以关闭 IRQ 不影响任何正常传输。 */
    NVIC_DisableIRQ(DMA2D_IRQn);
    NVIC_ClearPendingIRQ(DMA2D_IRQn);

    if (!lvgl_dma2d_install_evaluator_hook()) {
        s_init_status = LVGL_PORT_INIT_DMA2D_OPT_HOOK_FAILED;
        lvgl_snapshot_memory();
        return 0U;
    }
    s_dma2d_opt.hook_ready = 1U;
    lvgl_dma2d_refresh_draw_unit_callbacks();
    memset(&s_stats, 0, sizeof(s_stats));

    if (!lv_is_initialized() || lv_mem_test() != LV_RESULT_OK) {
        s_init_status = LVGL_PORT_INIT_CORE_HEAP_INVALID;
        lvgl_snapshot_memory();
        return 0U;
    }
    s_allocator_ready = 1U;

    probe = lv_malloc(64U);
    if (probe == NULL) {
        s_init_status = LVGL_PORT_INIT_CORE_ALLOC_FAILED;
        lvgl_snapshot_memory();
        return 0U;
    }
    s_mem_info.probe_address = (uint32_t)(uintptr_t)probe;
    if (!BSP_Memory_IsWriteThroughSdram(probe, 64U)) {
        lv_free(probe);
        s_init_status = LVGL_PORT_INIT_MEMORY_POLICY_INVALID;
        lvgl_snapshot_memory();
        return 0U;
    }
    lv_free(probe);

    lv_mem_monitor(&mon);
    if (mon.free_biggest_size < (16U * 1024U)) {
        s_init_status = LVGL_PORT_INIT_CORE_HEAP_TOO_SMALL;
        lvgl_snapshot_memory();
        return 0U;
    }

    /* 4 MiB allocator payload 仍按当前 TLSF 单池上限自动切片；每两个 pool 之间额外插入一条 32B red-zone。
     * red-zone 不属于任何 TLSF pool，所以跨池尾写越界会先破坏固定哨兵，而不是直接命中下一池控制块。 */
    {
        uint32_t payload_offset = 0U;
        uint32_t storage_offset = 0U;
        uint32_t pool_index = 0U;

        if (!lvgl_allocator_guard_add(storage_offset)) {
            s_allocator_ready = 0U;
            s_init_status = LVGL_PORT_INIT_CORE_HEAP_INVALID;
            lvgl_snapshot_memory();
            return 0U;
        }
        storage_offset += LVGL_PORT_POOL_GUARD_BYTES;

        while (payload_offset < LVGL_PORT_EXTRA_HEAP_BYTES && pool_index < LVGL_PORT_EXTRA_POOL_MAX_COUNT) {
            uint32_t remaining = LVGL_PORT_EXTRA_HEAP_BYTES - payload_offset;
            uint32_t pool_bytes = (remaining > LVGL_PORT_EXTRA_POOL_BYTES)
                                  ? LVGL_PORT_EXTRA_POOL_BYTES : remaining;
            if (pool_bytes < LVGL_PORT_MIN_POOL_BYTES) break;
            if (storage_offset > (LVGL_PORT_EXTRA_HEAP_STORAGE_BYTES - pool_bytes)) break;

            s_lvgl_extra_pools[pool_index] = lv_mem_add_pool(&s_lvgl_extra_heap[storage_offset], pool_bytes);
            if (s_lvgl_extra_pools[pool_index] == NULL) break;
            ++s_lvgl_extra_pool_count;
            ++pool_index;
            payload_offset += pool_bytes;
            storage_offset += pool_bytes;

            if (!lvgl_allocator_guard_add(storage_offset)) break;
            storage_offset += LVGL_PORT_POOL_GUARD_BYTES;
        }
    }

    if (s_lvgl_pool_guard_count != (uint16_t)((uint32_t)s_lvgl_extra_pool_count + 1U) || !lvgl_allocator_guards_ok()) {
        s_allocator_ready = 0U;
        s_init_status = LVGL_PORT_INIT_CORE_HEAP_INVALID;
        lvgl_snapshot_memory();
        return 0U;
    }

    if (lv_mem_test() != LV_RESULT_OK) {
        s_allocator_ready = 0U;
        s_init_status = LVGL_PORT_INIT_CORE_HEAP_INVALID;
        lvgl_snapshot_memory();
        return 0U;
    }

    /* 部分池注册成功也不能当作“4 MiB 扩展堆可用”。压力基准测试依赖固定
     * 堆合同；若静默缩水，压力树可能变轻且启动日志仍显示初始化=1，诊断会失真。 */
    if (s_lvgl_extra_pool_count != (uint8_t)LVGL_PORT_EXTRA_POOL_MAX_COUNT) {
        s_init_status = LVGL_PORT_INIT_EXTRA_POOL_INCOMPLETE;
        lvgl_snapshot_memory();
        return 0U;
    }

    lv_tick_set_cb(lvgl_tick_get);
    s_display = lv_display_create((int32_t)LCD_GetWidth(), (int32_t)LCD_GetHeight());
    if (s_display == NULL) {
        s_init_status = LVGL_PORT_INIT_DISPLAY_CREATE_FAILED;
        lvgl_snapshot_memory();
        return 0U;
    }

    lv_display_set_default(s_display);
    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_display, s_lvgl_frame_a, s_lvgl_frame_b,
                           (uint32_t)sizeof(s_lvgl_frame_a), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(s_display, lvgl_flush_cb);

    /* 阶段-7 时序钩子只使用 LVGL 9.5 公开定时器 API，并继续调用原始工作器；因此性能分析器不改变动画/刷新行为。 */
    if (!lvgl_install_timer_profile_hooks()) {
        s_init_status = LVGL_PORT_INIT_TIMER_PROFILE_HOOK_FAILED;
        lvgl_snapshot_memory();
        return 0U;
    }

    s_initialized = 1U;
    /* 通用生产环境策略是“移植层初始化成功”的不变量，不是应用层/基准测试之后再选择的 opt-in。
     * 在策略真正应用并回读健康状态=0 之前绝不能发布 `INIT_OK`；否则只记录 init_status 的集成者会把生产环境失败误认成成功初始化。 */
    if (!lvgl_apply_production_defaults() || !LVGL_Port_IsProductionReady()) {
        s_init_status = LVGL_PORT_INIT_PRODUCTION_DEFAULTS_FAILED;
        lvgl_snapshot_memory();
        return 0U;
    }
    s_init_status = LVGL_PORT_INIT_OK;
    /* 独立使用 LCD+LVGL 必须按文档做到“初始化 + 服务即可工作”。而本项目这种多渲染器应用在其它页面拥有面板时，
     * 会由内部应用层调度器显式 `LVGL_Port_SetActive(0)` 暂停 LVGL；普通集成者无需知道这个所有者开关。 */
    LVGL_Port_SetActive(1U);
    lvgl_snapshot_memory();
    return 1U;
}

/**
 * @brief 内部多渲染器所有者开关；控制本移植层是否允许推进 LVGL 定时器/刷新提交。
 * @param active 1=把 LVGL 移植层设为当前显示所有者；0=暂停推进 LVGL 运行时。
 */
void LVGL_Port_SetActive(uint8_t active)
{
    /* 局部变量：`requested`：调用者传入的启用值归一化后的 0/1 状态。 */
    uint8_t requested = active ? 1U : 0U;

    /* `s_initialized` 只表示 lv_init/display 等核心对象已经建立；Production defaults 失败时它会故意保持 1，
     * 以阻止再次 lv_init()。这种 sticky half-init 绝不能被当成可运行 runtime，因此 owner 开关只接受完整 INIT_OK。 */
    if (!s_initialized || s_init_status != LVGL_PORT_INIT_OK || s_active == requested) return;
    s_active = requested;
    s_timer_deadline_valid = 0U;
    if (s_active) {
        lv_obj_invalidate(lv_screen_active());
    } else if (s_flush_waiting && s_display != NULL) {
        /* 处于 waiting 的帧尚未成功复制到 LCD 内部帧缓冲，可以直接取消；已成功提交的帧
         * 在提交当次就已经 flush_ready，不会继续占用 LVGL 绘制缓冲。 */
        s_flush_waiting = 0U;
        s_pending_pixels = NULL;
        lv_display_flush_ready(s_display);
    }
}

/**
 * @brief 只推进 LVGL 运行时；调用方已经在本检查点先执行过 LCD_Service()。
 * @details 这是完整应用层为保持已验证协作式服务顺序使用的内部入口。普通独立使用
 *          集成必须调用公开的 LVGL_Port_Service()，不要绕过 LCD 状态机推进。
 */
static void lvgl_port_service_after_lcd(void)
{
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now;

    /* `s_initialized` 在不可重试的 sticky half-init 中也可能为1；公开 `IsInitialized()` 的合同是只有
     * Production defaults/后置健康检查全部成功才算可用。完整应用即使继续经过固定 service point，
     * 也不能在半初始化状态推进 `lv_timer_handler()` 或提交新的 LVGL flush。 */
    if (!s_initialized || s_init_status != LVGL_PORT_INIT_OK) return;

    if (s_flush_waiting) lvgl_try_submit_pending();
    if (!s_active || s_flush_waiting) return;

    now = HAL_GetTick();
    if (s_timer_deadline_gating_enabled && s_timer_deadline_valid &&
        (uint32_t)(now - s_timer_deadline_tick) >= 0x80000000UL) {
        ++s_stats.timer_gate_skips;
        return;
    }

    if (lvgl_dma2d_begin_native_window()) {
        /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
        uint32_t start_cycles = DWT->CYCCNT;
        /* 局部变量：`wait_ms`：时间量，单位毫秒；只在 `lvgl_port_service_after_lcd()` 本次调用内作为快照/计算中间值。 */
        uint32_t wait_ms;
        s_inside_timer_handler = 1U;
        wait_ms = lv_timer_handler();
        s_inside_timer_handler = 0U;
        s_stats.timer_handler_cycles_last = DWT->CYCCNT - start_cycles;
        s_stats.timer_handler_cycles_total += (uint64_t)s_stats.timer_handler_cycles_last;
        if (s_stats.timer_handler_cycles_last > s_stats.timer_handler_cycles_max)
            s_stats.timer_handler_cycles_max = s_stats.timer_handler_cycles_last;
        ++s_stats.timer_handler_calls;
        if (s_timer_deadline_gating_enabled) {
            /* LVGL 返回“距离下一个定时器到期还有多久”；`UINT32_MAX` 表示当前没有定时器就绪。
             * 即使如此也要限制最大 sleep horizon，保证外部无效区域更新/状态变化仍能在合理时间内被服务观察到。 */
            if (wait_ms == UINT32_MAX || wait_ms > 20U) wait_ms = 20U;
            s_timer_deadline_tick = HAL_GetTick() + wait_ms;
            s_timer_deadline_valid = 1U;
            s_stats.timer_gate_last_wait_ms = wait_ms;
            ++s_stats.timer_gate_runs;
        }
        lvgl_dma2d_end_native_window();
        lvgl_apply_deferred_specialized_fallbacks();
    }
}

/**
 * @brief 独立使用/普通集成的唯一高频运行时入口；先推进 LCD，再推进 LVGL。
 */
void LVGL_Port_Service(void)
{
    /* 独立使用零配置合同：`LCD_Init()` + `LVGL_Port_Init()` 成功后，集成者只需要持续调用这个公开服务。
     * `LCD_Service()` 仍刻意留在 IRQ 之外；把它折叠进这里既保留协作式错误-恢复/超时所有者，
     * 又消除了普通 LVGL 集成还要记第二个服务及调用顺序的负担。 */
    LCD_Service();
    lvgl_port_service_after_lcd();
}

/**
 * @brief 完整应用层内部入口；假设本轮已经执行过 `LCD_Service()`，只推进 LVGL 部分。
 */
void LVGL_Port_ServiceAfterLCD(void)
{
    /* 内部 multi-渲染器/应用层专用入口：调用者已经在经过验证的检查点执行过 `LCD_Service()`。
     * 单独保留此入口可避免一次主循环重复服务 LCD，同时保持历史应用层的 LCD→UART→摄像头→演示→LVGL 调度顺序。 */
    lvgl_port_service_after_lcd();
}

/**
 * @brief 低频检查 LVGL 扩展 TLSF pool 之间固定 red-zone 是否仍完整。
 * @return 1=未初始化（无需测试）或全部固定 pool red-zone 完整；0=已检测到 pool 边界越界或 allocator 已锁存为不可信。
 * @details
 * 本接口只供 App 的长稳守护在超级循环安全点低频调用；它不遍历 TLSF free-list。失败时立即清除 `s_allocator_ready`，
 * 这样后续 status/memory snapshot 不会再调用 `lv_mem_monitor()` 遍历一个已经被证明损坏的堆。
 */
uint8_t LVGL_Port_TestAllocatorPoolGuards(void)
{
    if (!s_core_initialized || !s_initialized) return 1U;
    if (!s_allocator_ready) return 0U;
    if (!lvgl_allocator_guards_ok()) {
        s_allocator_ready = 0U;
        return 0U;
    }
    return 1U;
}

uint8_t LVGL_Port_TestAllocatorIntegrity(void)
{
    if (!s_core_initialized || !s_initialized) return 1U;
    if (!LVGL_Port_TestAllocatorPoolGuards()) return 0U;
    /* `lv_mem_test()` 会遍历 TLSF free-list。它适合人工/受控深检，但一旦链表指针本身已被破坏，
     * 遍历过程可能在返回 FAIL 前触发精确 BusFault/UNALIGNED，因此不再由长稳主循环周期自动调用。 */
    if (lv_mem_test() != LV_RESULT_OK) {
        s_allocator_ready = 0U;
        return 0U;
    }
    return 1U;
}


/**
 * @brief 返回公开初始化语义：只有 `LVGL_Port_Init()` 完整成功才为 1。
 * @return 1 仅表示公开的 `LVGL_Port_Init()` 已完整成功；内部核心半初始化状态不会对业务层报告为成功。
 */
uint8_t LVGL_Port_IsInitialized(void)
{
    /* 公开“是否初始化”语义必须与 `LVGL_Port_Init()` 的返回值一致：如果 `lv_init()` 后才发生失败，内部核心/显示对象图可能已经存在，
     * 但那只是供 cleanup/门控使用的粘滞内部状态，不是可用运行时。`s_initialized` 可以继续保留内部含义，
     * 却绝不能通过公开 API 把这种半成功状态暴露给集成者。 */
    return (uint8_t)(s_initialized && s_init_status == LVGL_PORT_INIT_OK);
}

/**
 * @brief 返回当前是否正在 LVGL timer handler 调用栈内；只读，不改变任何调度状态。
 */
uint8_t LVGL_Port_IsTimerHandlerActive(void)
{
    return s_inside_timer_handler;
}

/**
 * @brief 返回当前多渲染器所有者状态。
 * @return 1 表示当前应用层所有者允许移植层执行 LVGL 定时器/渲染服务；0 表示页面调度已暂停 LVGL。
 */
uint8_t LVGL_Port_IsActive(void)
{
    return s_active;
}

/**
 * @brief 返回最近一次移植层初始化结果码。
 * @return 最近一次 `LVGL_Port_Init()` 发布的 `LVGL_PortInitStatus`，可区分 LCD/DWT/内存/内存分配器/显示/生产环境等失败阶段。
 */
LVGL_PortInitStatus LVGL_Port_GetInitStatus(void)
{
    return s_init_status;
}

/**
 * @brief 读取 LVGL 内存分配器/MPU/额外池的诊断快照。
 * @param out_info 调用者提供的输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Port_GetMemoryInfo(LVGL_PortMemoryInfo *out_info)
{
    if (out_info == NULL) return;
    lvgl_snapshot_memory();
    *out_info = s_mem_info;
}

/**
 * @brief 复制移植层运行时统计结构，供基准测试/状态读取。
 * @param out_stats 调用者提供的统计输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Port_GetStats(LVGL_PortStats *out_stats)
{
    if (out_stats == NULL) return;
    s_stats.wire_pipeline_queued_starts = LCD_GetWirePipelineQueuedStartCount();
    s_stats.wire_pipeline_queue_full = LCD_GetWirePipelineQueueFullCount();
    s_stats.wire_pipeline_drops = LCD_GetWirePipelineDropCount();
    *out_stats = s_stats;
}

/**
 * @brief 仅供内部基准测试切换历史 DMA2D 缓存感知/阈值实验策略。
 * @param flags DMA2D 历史实验策略位图。
 * @param fill_min_pixels 填充任务的 DMA2D 面积阈值，单位像素；0=不限制。
 * @param image_min_pixels 图像任务的 DMA2D 面积阈值，单位像素；0=不限制。
 */
void LVGL_Port_SetDma2dOptimization(uint8_t flags, uint32_t fill_min_pixels, uint32_t image_min_pixels)
{
    /* 局部变量：`allowed`：目标优化请求是否满足当前生产环境/diagnostic 前置条件的布尔判定。 */
    const uint8_t allowed = LVGL_PORT_DMA2D_OPT_CACHE_AWARE | LVGL_PORT_DMA2D_OPT_SMALL_TASK_THRESHOLD;

    s_dma2d_opt.flags = flags & allowed;
    s_dma2d_opt.fill_min_pixels = fill_min_pixels;
    s_dma2d_opt.image_min_pixels = image_min_pixels;
    lvgl_dma2d_refresh_draw_unit_callbacks();
    __DMB();
}

/**
 * @brief 读取当前历史 DMA2D 优化策略配置。
 * @param out_info 调用者提供的输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Port_GetDma2dOptimization(LVGL_PortDma2dOptimization *out_info)
{
    if (out_info == NULL) return;
    *out_info = s_dma2d_opt;
}

/**
 * @brief 启停残余开销性能分析器，并透明安装/恢复 SW/DMA2D 分派包装器。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LVGL_Port_SetResidualProfiling(uint8_t enabled)
{
    s_residual_profile_enabled = (enabled && s_timer_profile_hook_ready) ? 1U : 0U;
    s_inside_anim_timer_profile = 0U;
    /* 性能分析窗口只在处理函数边界切换；清掉跨窗口墙钟跨度标记，统计本身用 snapshot 增量。 */
    s_dma2d_profile_active = 0U;
    s_dma2d_profile_active_started_cycles = 0U;
    if (s_residual_profile_enabled) {
        /* 最大是绝对值而不是可做无符号增量的累计量，因此每个显式窗口单独归零。 */
        s_stats.dma2d_profile_setup_cycles_max = 0U;
        s_stats.dma2d_profile_invalidate_cycles_max = 0U;
        s_stats.dma2d_profile_active_span_cycles_max = 0U;
        s_stats.anim_timer_profile_cycles_max = 0U;
        s_stats.refr_timer_profile_cycles_max = 0U;
    }
    lvgl_dma2d_refresh_draw_unit_callbacks();
    __DMB();
}

/**
 * @brief 查询残余开销性能分析器是否开启。
 * @return 1 表示残余开销性能分析包装器当前开启；0 表示生产环境正常路径未启用该诊断。
 */
uint8_t LVGL_Port_IsResidualProfiling(void)
{
    return s_residual_profile_enabled;
}

/**
 * @brief 查询当前调用栈是否位于被性能分析器包装的动画定时器内。
 * @return 1 表示当前调用栈位于被残余开销性能分析器包装的动画定时器回调内；否则返回 0。
 */
uint8_t LVGL_Port_IsInsideAnimationTimerProfile(void)
{
    return (uint8_t)(s_residual_profile_enabled && s_inside_anim_timer_profile);
}

/**
 * @brief 切换 FULL-渲染动画无效区域更新批处理；生产环境默认开启。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LVGL_Port_SetAnimationInvalidationBatching(uint8_t enabled)
{
    s_anim_invalidation_batch_enabled = (enabled && s_timer_profile_hook_ready) ? 1U : 0U;
    __DMB();
}

/**
 * @brief 查询动画无效区域更新批处理当前状态。
 * @return 1 表示动画无效区域更新批处理当前启用；0 表示使用普通 LVGL 无效区域更新行为。
 */
uint8_t LVGL_Port_IsAnimationInvalidationBatching(void)
{
    return s_anim_invalidation_batch_enabled;
}

/**
 * @brief 登记动画通过完成后、显示刷新前同步执行的可选合成器回调。
 * @param cb 可选回调；NULL 表示解除当前回调。
 */
void LVGL_Port_SetAnimationPostCallback(LVGL_PortAnimationPostCallback cb)
{
    /* 阶段-11 最大统计属于单次运行窗口；每次基准测试重新绑定合成器时都会从新的干净窗口开始，避免跨 run 累积。 */
    if (cb != NULL) s_stats.batch_compose_cycles_max = 0U;
    s_anim_post_cb = cb;
    __DMB();
}

/**
 * @brief 使用 DMA2D 同步把多条 ARGB8888 精灵图命令合成到目标 ARGB8888 图层。
 * @param dest 目标像素缓冲首地址；必须满足函数说明中的 DMA2D 可达/格式合同。
 * @param dest_width 目标图像宽度，单位像素。
 * @param dest_height 目标图像高度，单位像素。
 * @param dest_stride_bytes 目标相邻两行首地址之间的字节跨度。
 * @param sprites 精灵图命令数组首地址；同步调用期间必须保持稳定。
 * @param sprite_count 精灵图命令数量。
 * @return 1 表示整批 ARGB8888 精灵图已按合同成功由 DMA2D 合成；0 表示参数/内存/所有权不满足条件或硬件传输失败。
 */
uint8_t LVGL_Port_Dma2dComposeArgb8888(void *dest, uint32_t dest_width, uint32_t dest_height,
                                       uint32_t dest_stride_bytes,
                                       const LVGL_PortArgb8888Sprite *sprites, uint32_t sprite_count)
{
    /* 局部变量：`conf`：本笔 DMA2D 传输的临时配置结构；在启动硬件前完整填充，传输完成后即可丢弃。 */
    lv_draw_dma2d_configuration_t conf;
    /* 局部变量：`started_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t started_cycles;
    /* 局部变量：`timeout_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t timeout_cycles;
    /* 局部变量：`wait_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t wait_cycles;
    /* 局部变量：`wait_total`：本次多笔 DMA2D 组合操作累计的硬件等待周期数。 */
    uint64_t wait_total = 0ULL;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`dest_total_footprint`：整个目标 ARGB8888 图层的完整内存字节足迹，包含相邻行间步幅。 */
    size_t dest_total_footprint;
    /* 局部变量：`dest_total_scan`：整个目标图层按完整 stride 扫描的字节数，仅用于范围合同。 */
    size_t dest_total_scan;
    /* 局部变量：`dest_width_bytes`：目标 ARGB8888 整行有效字节数；先 checked arithmetic 再参与 stride/range 判定。 */
    uint32_t dest_width_bytes;
    /* 局部变量：`clear_line_offset`：整图透明清屏使用的 DMA2D OOR 行尾像素数，已经过 14-bit 合同验证。 */
    uint32_t clear_line_offset;
    /* 局部变量：`ok`：当前复合操作是否仍保持成功的布尔标志；任一步失败后用于阻止继续发布结果。 */
    uint8_t ok = 0U;

    if (dest == NULL || sprites == NULL || sprite_count == 0U || dest_width == 0U || dest_height == 0U ||
        !s_initialized || s_init_status != LVGL_PORT_INIT_OK || !s_inside_timer_handler ||
        __HAL_RCC_DMA2D_IS_CLK_ENABLED() == 0U || (DMA2D->CR & DMA2D_CR_START) != 0U ||
        !lvgl_u32_mul_checked(dest_width, 4U, &dest_width_bytes) ||
        !lvgl_dma2d_geometry_checked(dest_width, dest_height, dest_stride_bytes, 4U, &clear_line_offset) ||
        !lvgl_dma2d_area_bytes(dest_width_bytes, dest_height, dest_stride_bytes, &dest_total_footprint, &dest_total_scan) ||
        !BSP_Memory_DMA2DCanAccess(dest, dest_total_footprint) || !BSP_Memory_IsWriteThroughSdram(dest, dest_total_footprint)) {
        ++s_stats.batch_compose_errors;
        return 0U;
    }

    timeout_cycles = lvgl_timeout_cycles_from_ms(LVGL_PORT_BATCH_DMA2D_TIMEOUT_MS);
    started_cycles = DWT->CYCCNT;
    ++s_stats.batch_compose_calls;

    /* 透明清屏。WT 目标在运行期从不由 CPU 读写像素，整个操作期间像素所有权完全属于 DMA2D，因此无需 CPU 侧逐块维护缓存。 */
    memset(&conf, 0, sizeof(conf));
    conf.mode = LV_DRAW_DMA2D_MODE_REGISTER_TO_MEMORY;
    conf.w = dest_width;
    conf.h = dest_height;
    conf.output_address = dest;
    conf.output_offset = clear_line_offset;
    conf.output_cf = LV_DRAW_DMA2D_OUTPUT_CF_ARGB8888;
    conf.reg_to_mem_mode_color = 0U;
    wait_cycles = 0U;
    if (!lvgl_batch_dma2d_transfer(&conf, timeout_cycles, &wait_cycles)) goto finish;
    wait_total += (uint64_t)wait_cycles;
    ++s_stats.batch_compose_clear_transfers;
    s_stats.batch_compose_pixels = lvgl_u32_add_wrap(s_stats.batch_compose_pixels,
                                                      (uint64_t)dest_width * (uint64_t)dest_height);

    for (i = 0U; i < sprite_count; ++i) {
        /* 局部变量：`sp`：当前正在处理的预计算精灵图命令指针；只读借用命令数组元素。 */
        const LVGL_PortArgb8888Sprite *sp = &sprites[i];
        /* 局部变量：`dx`：当前精灵图目标左上角 X 坐标或 X 方向偏移，单位像素。 */
        int32_t dx = sp->dst_x;
        /* 局部变量：`dy`：当前精灵图目标左上角 Y 坐标或 Y 方向偏移，单位像素。 */
        int32_t dy = sp->dst_y;
        /* 局部变量：`sx`：裁剪后源图像的起始 X 偏移，单位像素。 */
        uint32_t sx = 0U;
        /* 局部变量：`sy`：裁剪后源图像的起始 Y 偏移，单位像素。 */
        uint32_t sy = 0U;
        /* 局部变量：`w`：当前直接合成器精灵图的源宽度，单位像素；初值来自命令描述符。 */
        uint32_t w = sp->width;
        /* 局部变量：`h`：当前精灵图经裁剪前的源高度，单位像素；后续随上下边界裁剪同步缩减。 */
        uint32_t h = sp->height;
        /* 局部变量：`src`：裁剪后实际参与 DMA2D 的精灵图首像素地址；仅作为硬件只读源。 */
        const uint8_t *src;
        /* 局部变量：`dst`：裁剪后精灵图在目标帧缓冲中的首像素地址；DMA2D 只写本次矩形范围。 */
        uint8_t *dst;
        /* 局部变量：`src_footprint`：源数据的地址/尺寸/步长临时信息；源内存所有权不由本函数接管。 */
        size_t src_footprint;
        /* 局部变量：`src_scan`：源数据的地址/尺寸/步长临时信息；源内存所有权不由本函数接管。 */
        size_t src_scan;
        /* 局部变量：`src_width_bytes`：裁剪后 ARGB8888 源矩形单行有效字节数。 */
        uint32_t src_width_bytes;
        /* 局部变量：`dst_width_bytes`：裁剪后 ARGB8888 目标矩形单行有效字节数。 */
        uint32_t dst_width_bytes;
        /* 局部变量：`src_offset`：裁剪后源首像素相对命令源首地址的字节偏移。 */
        size_t src_offset;
        /* 局部变量：`dst_offset`：裁剪后目标首像素相对目标图层首地址的字节偏移。 */
        size_t dst_offset;
        /* 局部变量：`dst_rect_footprint`：本笔 DMA2D 目标矩形从裁剪首像素开始的完整地址覆盖范围。 */
        size_t dst_rect_footprint;
        /* 局部变量：`dst_rect_scan`：本笔目标矩形按完整 stride 扫描的字节数。 */
        size_t dst_rect_scan;
        /* 局部变量：`src_addr`：在真正形成指针前经 UINTPTR_MAX 检查的源地址整数值。 */
        uintptr_t src_addr;
        /* 局部变量：`dst_addr`：在真正形成指针前经目标范围与 UINTPTR_MAX 检查的目标地址整数值。 */
        uintptr_t dst_addr;
        /* 局部变量：`output_line_offset/src_line_offset`：经 DMA2D 14-bit offset 合同验证后的目标/源行尾像素数。 */
        uint32_t output_line_offset;
        uint32_t src_line_offset;

        if (sp->src == NULL || w == 0U || h == 0U ||
            !lvgl_u32_mul_checked(w, 4U, &src_width_bytes) || sp->src_stride_bytes < src_width_bytes ||
            (sp->src_stride_bytes & 3U) != 0U) goto finish;
        if (dx < 0) {
            /* 局部变量：`cut`：目标矩形越过屏幕左/上边界的裁剪像素数，用于同步推进源坐标。 */
            uint32_t cut = (uint32_t)(-(int64_t)dx);
            if (cut >= w) continue;
            sx += cut;
            w -= cut;
            dx = 0;
        }
        if (dy < 0) {
            /* 局部变量：`cut`：目标矩形越过屏幕左/上边界的裁剪像素数，用于同步推进源坐标。 */
            uint32_t cut = (uint32_t)(-(int64_t)dy);
            if (cut >= h) continue;
            sy += cut;
            h -= cut;
            dy = 0;
        }
        if ((uint32_t)dx >= dest_width || (uint32_t)dy >= dest_height) continue;
        if (w > (dest_width - (uint32_t)dx)) w = dest_width - (uint32_t)dx;
        if (h > (dest_height - (uint32_t)dy)) h = dest_height - (uint32_t)dy;
        if (w == 0U || h == 0U) continue;
        if (!lvgl_dma2d_geometry_checked(w, h, dest_stride_bytes, 4U, &output_line_offset) ||
            !lvgl_dma2d_geometry_checked(w, h, sp->src_stride_bytes, 4U, &src_line_offset)) goto finish;

        if (!lvgl_u32_mul_checked(w, 4U, &src_width_bytes) ||
            !lvgl_size_offset_2d(sy, sp->src_stride_bytes, sx, 4U, &src_offset) ||
            !lvgl_dma2d_area_bytes(src_width_bytes, h, sp->src_stride_bytes, &src_footprint, &src_scan)) goto finish;
        src_addr = (uintptr_t)sp->src;
        if ((uintptr_t)src_offset > (UINTPTR_MAX - src_addr)) goto finish;
        src_addr += (uintptr_t)src_offset;
        src = (const uint8_t *)src_addr;
        if (!BSP_Memory_DMA2DCanAccess(src, src_footprint) || !lvgl_dma2d_is_immutable_source(src, src_footprint)) goto finish;

        if (!lvgl_u32_mul_checked(w, 4U, &dst_width_bytes) ||
            !lvgl_size_offset_2d((uint32_t)dy, dest_stride_bytes, (uint32_t)dx, 4U, &dst_offset) ||
            !lvgl_dma2d_area_bytes(dst_width_bytes, h, dest_stride_bytes, &dst_rect_footprint, &dst_rect_scan) ||
            dst_offset > dest_total_footprint ||
            dst_rect_footprint > (dest_total_footprint - dst_offset)) goto finish;
        dst_addr = (uintptr_t)dest;
        if ((uintptr_t)dst_offset > (UINTPTR_MAX - dst_addr)) goto finish;
        dst = (uint8_t *)(dst_addr + (uintptr_t)dst_offset);

        memset(&conf, 0, sizeof(conf));
        conf.mode = LV_DRAW_DMA2D_MODE_MEMORY_TO_MEMORY_WITH_BLENDING;
        conf.w = w;
        conf.h = h;
        conf.output_address = dst;
        conf.output_offset = output_line_offset;
        conf.output_cf = LV_DRAW_DMA2D_OUTPUT_CF_ARGB8888;
        conf.fg_address = src;
        conf.fg_offset = src_line_offset;
        conf.fg_cf = LV_DRAW_DMA2D_FGBG_CF_ARGB8888;
        conf.fg_alpha_mode = (sp->opa < LV_OPA_MAX) ?
                             LV_DRAW_DMA2D_ALPHA_MODE_MULTIPLY_IMAGE_ALPHA_CHANNEL :
                             LV_DRAW_DMA2D_ALPHA_MODE_NO_MODIFY_IMAGE_ALPHA_CHANNEL;
        conf.fg_alpha = sp->opa;
        conf.bg_address = dst;
        conf.bg_offset = conf.output_offset;
        conf.bg_cf = LV_DRAW_DMA2D_FGBG_CF_ARGB8888;
        conf.bg_alpha_mode = LV_DRAW_DMA2D_ALPHA_MODE_NO_MODIFY_IMAGE_ALPHA_CHANNEL;
        conf.bg_alpha = 0xFFU;

        wait_cycles = 0U;
        if (!lvgl_batch_dma2d_transfer(&conf, timeout_cycles, &wait_cycles)) goto finish;
        wait_total += (uint64_t)wait_cycles;
        ++s_stats.batch_compose_blend_transfers;
        s_stats.batch_compose_pixels = lvgl_u32_add_wrap(s_stats.batch_compose_pixels,
                                                          (uint64_t)w * (uint64_t)h);
    }

    ok = 1U;

finish:
    {
        /* 局部变量：`total_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
        uint32_t total_cycles = DWT->CYCCNT - started_cycles;
        s_stats.batch_compose_cycles_total += (uint64_t)total_cycles;
        s_stats.batch_compose_wait_cycles_total += wait_total;
        if (total_cycles > s_stats.batch_compose_cycles_max) s_stats.batch_compose_cycles_max = total_cycles;
    }
    if (!ok) {
        ++s_stats.batch_compose_errors;
        lvgl_batch_dma2d_abort();
    }
    return ok;
}

/**
 * @brief 绑定或解除严格识别的直接-RGB565 合成标记/精灵图命令集合。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @param marker_src 用于唯一识别合成标记绘制任务的源地址。
 * @param sprites 精灵图命令数组首地址；同步调用期间必须保持稳定。
 * @param sprite_count 精灵图命令数量。
 * @return 1 表示直接-RGB565 请求已通过完整合同检查并应用；0 表示请求被安全拒绝，移植层保持原有路径。
 */
uint8_t LVGL_Port_SetDirectRgb565Batch(uint8_t enabled, const void *marker_src,
                                       const LVGL_PortArgb8888Sprite *sprites, uint32_t sprite_count)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (on) {
        if (!s_dma2d_opt.hook_ready || marker_src == NULL || sprites == NULL || sprite_count == 0U ||
            s_direct_rgb565_disable_pending || s_stats.direct_rgb565_errors != 0U)
            return 0U;
        s_direct_rgb565_marker_src = marker_src;
        s_direct_rgb565_sprites = sprites;
        s_direct_rgb565_sprite_count = sprite_count;
        s_stats.direct_rgb565_cycles_max = 0U;
    } else {
        s_direct_rgb565_disable_pending = 0U;
        s_direct_rgb565_marker_src = NULL;
        s_direct_rgb565_sprites = NULL;
        s_direct_rgb565_sprite_count = 0U;
    }
    s_direct_rgb565_batch_enabled = on;
    lvgl_dma2d_refresh_draw_unit_callbacks();
    __DMB();
    return 1U;
}

/**
 * @brief 查询直接-RGB565 合成标记专项路径是否启用。
 * @return 1 表示直接-RGB565 专用批合成路径当前处于启用且参数有效状态；否则返回 0。
 */
uint8_t LVGL_Port_IsDirectRgb565BatchEnabled(void)
{
    return s_direct_rgb565_batch_enabled;
}

/**
 * @brief 配置阶段-12 动画快速重启的期望动画数量合同。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @param expected_count 专项动画快速路径期望的真实动画数量；必须与场景严格一致。
 */
void LVGL_Port_SetAnimationFastRestart(uint8_t enabled, uint16_t expected_count)
{
    s_anim_fast_restart_enabled = (enabled && expected_count != 0U) ? 1U : 0U;
    s_anim_fast_restart_expected_count = s_anim_fast_restart_enabled ? expected_count : 0U;
    if (s_anim_fast_restart_enabled) {
        s_anim_ultra_enabled = 0U;
        s_anim_ultra_contract_valid = 0U;
        s_anim_ultra_expected_count = 0U;
    }
    __DMB();
}

/**
 * @brief 查询动画快速重启是否启用。
 * @return 1 表示动画快速重启专用路径已启用并绑定期望动画数量；否则返回 0。
 */
uint8_t LVGL_Port_IsAnimationFastRestartEnabled(void)
{
    return s_anim_fast_restart_enabled;
}

/**
 * @brief 配置严格数量合同下的 Ultra 动画工作器。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @param expected_count 专项动画快速路径期望的真实动画数量；必须与场景严格一致。
 */
void LVGL_Port_SetUltraAnimationEngine(uint8_t enabled, uint16_t expected_count)
{
    s_anim_ultra_enabled = (enabled && expected_count != 0U && s_timer_profile_hook_ready) ? 1U : 0U;
    s_anim_ultra_expected_count = s_anim_ultra_enabled ? expected_count : 0U;
    s_anim_ultra_contract_valid = 0U;
    /* Ultra 已经把阶段-12 快速重启折叠进自身完成路径；启用 Ultra 时不能再额外执行第二遍时基处理后 linked-列表扫描，
     * 否则不仅浪费 CPU，还可能重复修改同一组内部状态位。 */
    if (s_anim_ultra_enabled) {
        s_anim_fast_restart_enabled = 0U;
        s_anim_fast_restart_expected_count = 0U;
    }
    __DMB();
}

/**
 * @brief 查询 Ultra 动画工作器是否启用。
 * @return 1 表示 Ultra 动画工作器已启用；0 表示继续使用 LVGL 原生动画定时器。
 */
uint8_t LVGL_Port_IsUltraAnimationEngineEnabled(void)
{
    return s_anim_ultra_enabled;
}

/**
 * @brief 重新验证当前动画链是否仍满足 Ultra 工作器的严格合同。
 * @return 1 表示当前动画链表仍精确满足 Ultra 工作器的数量/回调/重复等运行时合同；0 表示必须停用或回退。
 */
uint8_t LVGL_Port_IsUltraAnimationContractValid(void)
{
    /* 局部变量：`state`：LVGL 全局动画状态对象的借用指针；包含动画链表及 `anim_list_changed` 等合同字段，本函数不拥有其生命周期。 */
    lv_anim_state_t *state = &LV_GLOBAL_DEFAULT()->anim_state;

    return (uint8_t)(s_anim_ultra_enabled &&
                     s_anim_ultra_contract_valid &&
                     s_anim_ultra_expected_count != 0U &&
                     !state->anim_list_changed);
}

/**
 * @brief 启停 `lv_timer_handler()` 截止时刻门控。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LVGL_Port_SetTimerDeadlineGating(uint8_t enabled)
{
    s_timer_deadline_gating_enabled = enabled ? 1U : 0U;
    s_timer_deadline_valid = 0U;
    __DMB();
}

/**
 * @brief 查询截止时刻门控当前状态。
 * @return 1 表示 `lv_timer_handler()` 截止时刻门当前启用；0 表示每次服务都允许直接进入 LVGL 定时器处理函数。
 */
uint8_t LVGL_Port_IsTimerDeadlineGating(void)
{
    return s_timer_deadline_gating_enabled;
}

/**
 * @brief 把动画/显示刷新定时器切换到指定高频周期，或恢复默认周期。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @param period_ms 目标定时器周期，单位毫秒。
 * @return 1 表示动画/刷新定时器周期请求已安全应用；0 表示定时器钩子未建立或周期参数非法。
 */
uint8_t LVGL_Port_SetHighRateTimers(uint8_t enabled, uint32_t period_ms)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;
    /* 局部变量：`period`：本次准备写入 LVGL 定时器的周期，单位毫秒。 */
    uint32_t period = on ? period_ms : (uint32_t)LV_DEF_REFR_PERIOD;

    if (!s_timer_profile_hook_ready || s_anim_timer == NULL || s_refr_timer == NULL) return 0U;
    if (on && (period == 0U || period > (uint32_t)LV_DEF_REFR_PERIOD)) return 0U;

    lv_timer_set_period(s_anim_timer, period);
    lv_timer_set_period(s_refr_timer, period);
    /* 改变节拍后立即让新周期生效，避免等待旧截止时刻；动画仍按绝对时间推进，因此可见速度/时长语义不变。 */
    lv_timer_ready(s_anim_timer);
    lv_timer_ready(s_refr_timer);
    s_high_rate_timers_enabled = on;
    s_high_rate_timer_period_ms = period;
    s_timer_deadline_valid = 0U;
    __DMB();
    return 1U;
}

/**
 * @brief 查询高频定时器策略是否启用。
 * @return 1 表示高频动画/刷新定时器周期覆盖当前启用；否则返回 0。
 */
uint8_t LVGL_Port_IsHighRateTimersEnabled(void)
{
    return s_high_rate_timers_enabled;
}

/**
 * @brief 读取当前高频定时器周期，单位毫秒。
 * @return 当前高频定时器覆盖周期，单位毫秒；未启用时返回 0。
 */
uint32_t LVGL_Port_GetHighRateTimerPeriodMs(void)
{
    return s_high_rate_timer_period_ms;
}

/**
 * @brief 启停 LCD 线序帧缓冲单深度流水线。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LVGL_Port_SetWirePresentPipeline(uint8_t enabled)
{
    s_wire_present_pipeline_enabled = enabled ? 1U : 0U;
    __DMB();
}

/**
 * @brief 查询线序帧缓冲流水线当前状态。
 * @return 1 表示 LVGL 刷新提交当前使用双线序帧缓冲的单深度异步提交管线；否则返回 0。
 */
uint8_t LVGL_Port_IsWirePresentPipelineEnabled(void)
{
    return s_wire_present_pipeline_enabled;
}

/**
 * @brief 登记一个 CPU 不再修改的 DMA2D 只读源地址区间，供缓存感知快速路径做安全判定。
 * @param address 待检查/登记内存区间首地址。
 * @param length 连续区间长度，单位字节。
 * @return 1 表示该源区间已经登记或成功加入不可变列表并完成必要缓存所有权交接；0 表示地址/长度/容量不满足合同。
 */
uint8_t LVGL_Port_RegisterImmutableDma2dSource(const void *address, size_t length)
{
    /* 局部变量：`start`：待登记不可变 DMA2D 源区间的首地址整数值。 */
    uintptr_t start;
    /* 局部变量：`end`：待登记不可变 DMA2D 源区间的尾后地址；由 `start+length` 得到且先检查地址回绕。 */
    uintptr_t end;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    if (!s_dma2d_opt.hook_ready || address == NULL || length == 0U ||
        !BSP_Memory_DMA2DCanAccess(address, length)) return 0U;
    start = (uintptr_t)address;
    if ((uintptr_t)length > (UINTPTR_MAX - start)) return 0U;
    end = start + (uintptr_t)length;

    for (i = 0U; i < s_dma2d_opt.immutable_range_count; ++i) {
        if (start >= s_dma2d_immutable[i].start && end <= s_dma2d_immutable[i].end) return 1U;
    }
    if (s_dma2d_opt.immutable_range_count >= LVGL_PORT_DMA2D_IMMUTABLE_MAX_RANGES) return 0U;

    /* 注册动作本身就是唯一一次 CPU->DMA 所有权交接。成功后像素必须保持不可变。 */
    BSP_Memory_PrepareDmaTx(address, length);
    i = s_dma2d_opt.immutable_range_count;
    s_dma2d_immutable[i].start = start;
    s_dma2d_immutable[i].end = end;
    ++s_dma2d_opt.immutable_range_count;
    __DSB();
    return 1U;
}
