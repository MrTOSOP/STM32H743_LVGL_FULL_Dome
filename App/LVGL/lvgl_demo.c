/**
 * @file lvgl_demo.c
 * @brief 多场景 LVGL 动画展示与高对象数压力场景。
 *
 * @details
 * 本模块只创建/删除/动画化 LVGL 对象，不知道 SPI5 DMA、帧缓冲地址或刷新提交生命周期。
 * 所有显示提交仍由 `lvgl_port.c -> LCD BSP` 完成。
 *
 * 普通 LVGL 页面默认每 6 秒自动轮播 9 种视觉负载；UART `lvgl scene N` 会锁定手选场景，
 * `lvgl scene auto` 才恢复轮播。场景包括粒子、均衡器、卡片、文字流、气泡、扫描线、彗星雨、
 * 视差层和压力 Mixer。完整压力 Mixer 维护 146 个对象和 363 条 LVGL 动画，并大量使用
 * 透明度、圆角、边框、阴影、尺寸/位置变化，使软件渲染、样式计算、对象遍历和整屏刷新同时受压。
 */

#define LVGL_DEMO_INTERNAL_DIAGNOSTICS 1
#define LVGL_PORT_INTERNAL_DIAGNOSTICS 1
#include "lvgl_demo.h"

#include "lcd.h"
#include "bsp_memory.h"
#include "board_assets.h"
#include "app_assets.h"
#include "app_fonts.h"
#include "lvgl.h"
#include "lvgl_port.h"
#include "fault_diag.h"
#include "main.h"
#include "src/draw/lv_draw_private.h"
#include "src/draw/sw/lv_draw_sw.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LVGL_DEMO_AUTO_SCENE_MS       6000U
#define LVGL_DEMO_HEADER_H            28
#define LVGL_DEMO_STRESS_COLS         16U
#define LVGL_DEMO_STRESS_ROWS         8U
#define LVGL_DEMO_STRESS_LABELS       16U
#define LVGL_DEMO_STRESS_TILES        (LVGL_DEMO_STRESS_COLS * LVGL_DEMO_STRESS_ROWS)
#define LVGL_DEMO_STRESS_X_ANIMS      ((LVGL_DEMO_STRESS_TILES + 2U) / 3U)
#define LVGL_DEMO_STRESS_ROT_ANIMS    ((LVGL_DEMO_STRESS_TILES + 3U) / 4U)
#define LVGL_DEMO_MAX_TREE_DEPTH       32U

/*
 * 高频通用变换旋转会触发 LVGL 变换图层，H743 DMA2D 又不具备几何旋转能力。
 * 阶段-3 真机性能分析已证明：把 32 个高频实时变换改成 ARGB8888 预计算帧后，
 * 处理函数由约 321 ms 降到约 101 ms。阶段-4 因此把这条路径升级为普通演示的默认旋转实现，
 * 同时保留基准测试的实时变换基线用于回归。
 *
 * 用户明确允许容量型图形缓存大量使用外部 SDRAM、但要求片内 SRAM 尽量保留。因此旋转帧不再从
 * LVGL 堆动态申请，而是固定放 20 MiB WB SDRAM。R9 HAS2 起正常启动从 W25Q64 冷副本一次性加载并 CRC，
 * 只有资源缺失/工厂首刷时才用原算法生成；登记 immutable 后后续只读，DMA2D 直接把它们作为 variable-图像源。
 * 8 个尺寸桶(5..12 px) × 25 个 1°角度
 * (-12°..+12°) 显著减小旧 4-尺寸/7-angle 版本的视觉阶梯，同时完全不增加片内 SRAM 大对象。
 */
#define LVGL_DEMO_ROT_COLORS           2U
#define LVGL_DEMO_ROT_SIZES            8U
#define LVGL_DEMO_ROT_ANGLES           25U
#define LVGL_DEMO_ROT_FRAME_W          18U
#define LVGL_DEMO_ROT_FRAME_H          18U
#define LVGL_DEMO_ROT_FRAME_BYTES      (LVGL_DEMO_ROT_FRAME_W * LVGL_DEMO_ROT_FRAME_H * 4U)
#define LVGL_DEMO_ROT_FRAME_COUNT      (LVGL_DEMO_ROT_COLORS * LVGL_DEMO_ROT_SIZES * LVGL_DEMO_ROT_ANGLES)
#define LVGL_DEMO_ROT_PIXEL_BYTES      (LVGL_DEMO_ROT_FRAME_BYTES * LVGL_DEMO_ROT_FRAME_COUNT)

/*
 * 阶段-10: 其余 96 个非旋转压力图块的圆角/边框/阴影都是静态样式，只有
 * 尺寸/opa/x 在动画中变化。每帧在最大 26x26 存储槽中按实际尺寸建立 ARGB8888 图像：
 * 阴影图块保留 ±7 px 原任务边界，无阴影图块只保留本体，因此不会用大透明画布放大 DMA2D 工作。
 * 96 * 8 * 26 * 26 * 4 = 2,076,672 B，全部放 20 MiB WB SDRAM。
 */
#define LVGL_DEMO_TILE_SPRITE_STYLES       (LVGL_DEMO_STRESS_TILES - LVGL_DEMO_STRESS_ROT_ANIMS)
#define LVGL_DEMO_TILE_SPRITE_SIZES        LVGL_DEMO_ROT_SIZES
#define LVGL_DEMO_TILE_SPRITE_FRAME_W      26U
#define LVGL_DEMO_TILE_SPRITE_FRAME_H      26U
#define LVGL_DEMO_TILE_SPRITE_SHADOW_MARGIN 7
#define LVGL_DEMO_TILE_SPRITE_FRAME_BYTES  (LVGL_DEMO_TILE_SPRITE_FRAME_W * LVGL_DEMO_TILE_SPRITE_FRAME_H * 4U)
#define LVGL_DEMO_TILE_SPRITE_FRAME_COUNT  (LVGL_DEMO_TILE_SPRITE_STYLES * LVGL_DEMO_TILE_SPRITE_SIZES)
#define LVGL_DEMO_TILE_SPRITE_PIXEL_BYTES  (LVGL_DEMO_TILE_SPRITE_FRAME_BYTES * LVGL_DEMO_TILE_SPRITE_FRAME_COUNT)

_Static_assert(LVGL_DEMO_ROT_PIXEL_BYTES == BOARD_ASSETS_LVGL_ROT_ATLAS_BYTES,
               "W25Q64 rot atlas ABI size mismatch");
_Static_assert(LVGL_DEMO_TILE_SPRITE_PIXEL_BYTES == BOARD_ASSETS_LVGL_TILE_ATLAS_BYTES,
               "W25Q64 tile atlas ABI size mismatch");

/* 阶段-11：128 个精灵图对象的状态仍由全部 363 条真实 LVGL 动画推进，只是这些图块对象不再让刷新 walker 逐个生成绘制任务。
 * 每次动画定时器完成后，DMA2D 把它们当前的 ARGB8888 精灵图合成为一张透明整屏 WT 图层；随后根对象只发出一个 LVGL 图像任务。 */
#define LVGL_DEMO_BATCH_LAYER_W           ((uint32_t)LCD_WIDTH)
#define LVGL_DEMO_BATCH_LAYER_H           ((uint32_t)LCD_HEIGHT)
#define LVGL_DEMO_BATCH_LAYER_STRIDE      (LVGL_DEMO_BATCH_LAYER_W * 4U)
#define LVGL_DEMO_BATCH_LAYER_BYTES       (LVGL_DEMO_BATCH_LAYER_STRIDE * LVGL_DEMO_BATCH_LAYER_H)
#define LVGL_DEMO_BATCH_TILE_COUNT        LVGL_DEMO_STRESS_TILES

#if !LV_USE_DRAW_SW || !LV_DRAW_SW_SUPPORT_ARGB8888 || !LV_DRAW_SW_COMPLEX
#error "Stage-10 tile sprite atlas requires LVGL SW draw + ARGB8888 + complex renderer."
#endif
#if LVGL_DEMO_TILE_SPRITE_STYLES != 96U || LVGL_DEMO_TILE_SPRITE_SIZES != 8U
#error "Stage-10 tile sprite cache dimensions are out of sync with Stress Mixer."
#endif
#if LVGL_DEMO_TILE_SPRITE_FRAME_W < (12U + 2U * LVGL_DEMO_TILE_SPRITE_SHADOW_MARGIN) || \
    LVGL_DEMO_TILE_SPRITE_FRAME_H < (12U + 2U * LVGL_DEMO_TILE_SPRITE_SHADOW_MARGIN)
#error "Stage-10 tile sprite storage is too small for max size + shadow task margin."
#endif
#if LVGL_DEMO_BATCH_TILE_COUNT != 128U
#error "Stage-11 batch compositor assumes exactly 128 Stress tile objects."
#endif
MEM_STATIC_ASSERT(LVGL_DEMO_BATCH_LAYER_BYTES == ((uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT * 4U),
                  stage11_batch_layer_must_be_full_screen_argb8888);


#if LVGL_DEMO_STRESS_EXPECTED_OBJECTS != (2U + LVGL_DEMO_STRESS_TILES + LVGL_DEMO_STRESS_LABELS)
#error "LVGL stress object integrity target is out of sync with the scene layout."
#endif
#if LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS != \
    ((2U * LVGL_DEMO_STRESS_TILES) + LVGL_DEMO_STRESS_X_ANIMS + LVGL_DEMO_STRESS_ROT_ANIMS + \
     (2U * LVGL_DEMO_STRESS_LABELS))
#error "LVGL stress animation integrity target is out of sync with the scene layout."
#endif

static lv_obj_t *s_root; /**< 当前演示场景的根容器对象；所有普通场景控件都挂在该根对象下，切场景时统一做动画脱离后清理子树。 */
static uint8_t s_initialized; /**< 演示是否已完成初始化并拥有可用根对象；只有生产环境-就绪移植层上才允许置 1。 */
static uint8_t s_auto_scene_enabled; /**< 演示内部场景自动轮播开关；与应用层层页面轮播是两个独立概念。 */
static uint8_t s_scene; /**< 当前演示场景编号，范围 `[0, LVGL_DEMO_SCENE_COUNT)`；场景 8 为压力 Mixer。 */
static uint8_t s_benchmark_mode; /**< 是否处于基准测试锁定模式；启用时禁止普通自动场景切换污染测试窗口。 */
static uint8_t s_scene_before_benchmark; /**< 进入基准测试前的场景编号；退出测试时用于恢复用户原先看到的页面。 */
static uint8_t s_profile_variant; /**< 当前压力残余开销性能分析变体编号，例如无阴影/无圆角/无文字；只用于历史 A/B 诊断。 */
static uint8_t s_draw_probe_enabled; /**< 是否安装/启用绘制-event 探针；用于统计对象绘制行为，不属于生产环境必需路径。 */
static uint32_t s_scene_started_ms; /**< 当前场景建立完成时的 HAL tick，单位 ms；自动 6 s 轮播通过无符号时间差判断。 */
static LVGL_DemoStats s_stats; /**< 演示的对象、动画、场景重建等累计统计快照。 */
static LVGL_DemoDrawProfile s_draw_profile; /**< 压力绘制回调/性能分析累计统计；只在显式性能分析器模式更新。 */
static LVGL_DemoAnimProfile s_anim_profile; /**< 压力动画执行/路径的 DWT 性能分析统计；只在移植层动画-定时器防护为真时计量。 */
static lv_image_dsc_t s_rot_cache_dsc[LVGL_DEMO_ROT_FRAME_COUNT] LVGL_MEM_ASSET; /**< 400 帧旋转 atlas 的 LVGL 描述符表；描述符运行时重建并指向 WB-SDRAM hot cache。 */
static uint8_t s_rot_cache_pixels[LVGL_DEMO_ROT_PIXEL_BYTES] LVGL_MEM_ASSET; /**< 旋转 atlas 的 WB-SDRAM hot cache；正常由 AppAssets/HAS2 冷副本加载，缺失时用已验证算法生成回退。 */
static AppAssetCache s_rot_asset_cache = APP_ASSET_CACHE_BIND(BOARD_ASSET_LVGL_ROT_ATLAS,
                                                               s_rot_cache_pixels, sizeof(s_rot_cache_pixels));
static uint8_t s_rot_cache_ready; /**< 旋转精灵图图集是否已成功构建并可安全复用。 */
static lv_image_dsc_t s_tile_sprite_cache_dsc[LVGL_DEMO_TILE_SPRITE_FRAME_COUNT] LVGL_MEM_ASSET; /**< 96 个非旋转样式图块的精灵图描述符表。 */
static uint8_t s_tile_sprite_cache_pixels[LVGL_DEMO_TILE_SPRITE_PIXEL_BYTES] LVGL_MEM_ASSET; /**< 阶段-10 tile atlas 的约 2 MiB WB-SDRAM hot cache；冷副本通过 AppAssets/HAS2 加载。 */
static AppAssetCache s_tile_asset_cache = APP_ASSET_CACHE_BIND(BOARD_ASSET_LVGL_TILE_ATLAS,
                                                                s_tile_sprite_cache_pixels, sizeof(s_tile_sprite_cache_pixels));
static uint8_t s_tile_sprite_cache_ready; /**< 样式图块图集是否已完整生成并登记为可用。 */
static uint8_t s_benchmark_tile_sprite; /**< 基准测试是否使用阶段-10 图块-精灵图表示；普通生产环境场景不依赖此实验开关。 */
static uint8_t s_benchmark_fast_churn; /**< 基准测试是否启用阶段-18 压力->压力整树周期重建快速路径。 */
static uint8_t s_fast_churn_rebuild_active; /**< 当前是否正在执行经过验证的完整压力->压力快速重建；只在同步重建区间短暂置 1。 */
static uint8_t s_fast_churn_scanless_start_safe; /**< 当前新树是否已证明可以用无冲突动画启动；一旦所有权/计数不匹配立即清零并回退。 */
static LVGL_DemoFastChurnStats s_fast_churn_stats; /**< 阶段-18 周期重建快速路径的 bulk 删除、回退、scanless 启动等完整性统计。 */
/* 生产环境产品路径与基准测试标志刻意分离。这样历史 A/B 模式仍可逐项关闭/恢复实验优化，
 * 而不会改变普通演示的默认产品策略，也不会让一次基准测试遗留状态污染正常页面。 */
static LVGL_DemoProductionStatus s_release_stats; /**< 普通演示的生产环境专用状态；与基准测试标志分离，记录压力直接/Ultra 是否真正就绪。 */
static uint8_t s_cold_fallback_recorded; /**< 本次启动是否已把“W25Q64 冷资源缺失/损坏而改用本地生成”计入生产回退；防止双图集重复累计。 */

/* R9-LVHEAP-DIAG1：只服务 normal/manual LVGL 场景生命周期定位，不进入 benchmark/fast-churn 性能合同。
 * 目标是在旧树 teardown / clean / 新树 build 的边界执行受控 `lv_mem_test()`，把“第一次 TLSF 从 OK 变坏”
 * 的阶段直接锁死。生产签字前必须在根因关闭后撤掉或编译关闭这组深检，因为它会额外遍历 TLSF 链表。 */
#define LVGL_DEMO_HEAP_DIAG_ENABLED        1U
#define LVGL_DEMO_HEAP_DIAG_TAG            0x48454150UL /* ASCII 'HEAP' */
#define LVGL_DEMO_HEAP_DIAG_GUARD_MASK     (1UL << 1) /* 与 App 的 LVGL heap guard 位保持同一数值语义。 */

typedef enum {
    LVGL_DEMO_HEAP_PHASE_ENTRY = 1U,
    LVGL_DEMO_HEAP_PHASE_ANIM_TEARDOWN = 2U,
    LVGL_DEMO_HEAP_PHASE_OBJ_CLEAN = 3U,
    LVGL_DEMO_HEAP_PHASE_SCENE_BUILD = 4U
} LVGL_DemoHeapDiagPhase;

/** @brief 当前是否允许执行深度 heap 诊断；benchmark/fast-churn 保持历史性能语义，不插入 `lv_mem_test()`。 */
static uint8_t demo_heap_diag_enabled(void)
{
    return (uint8_t)(LVGL_DEMO_HEAP_DIAG_ENABLED && !s_benchmark_mode && !s_fast_churn_rebuild_active);
}

/**
 * @brief 在高风险场景生命周期阶段开始前发布 Fault-safe breadcrumb。
 * @param from_scene 当前/旧场景编号。
 * @param to_scene 目标/新场景编号。
 * @param phase `LVGL_DemoHeapDiagPhase` 阶段编码。
 * @details CTX0 编码为 `from<<16 | to`，CTX1 为 phase；若阶段内部直接 BusFault，FaultDiag 会原样输出。
 */
static void demo_heap_diag_mark(uint8_t from_scene, uint8_t to_scene, LVGL_DemoHeapDiagPhase phase)
{
    if (!demo_heap_diag_enabled()) return;
    FaultDiag_SetBreadcrumb(LVGL_DEMO_HEAP_DIAG_TAG,
                            ((uint32_t)from_scene << 16) | (uint32_t)to_scene,
                            (uint32_t)phase);
}

/**
 * @brief 在阶段结束后执行一次 red-zone + TLSF 深度完整性检查。
 * @details 如果 `lv_mem_test()` 自身因严重损坏而 Fault，breadcrumb 会告诉现场正在检查哪个阶段；
 *          如果它正常返回 FAIL，则立即进入不依赖普通 UART/DMA 的 GuardPanic，避免继续使用已证明不可信的堆。
 */
static void demo_heap_diag_check(uint8_t from_scene, uint8_t to_scene, LVGL_DemoHeapDiagPhase phase)
{
    if (!demo_heap_diag_enabled()) return;

    demo_heap_diag_mark(from_scene, to_scene, phase);
    if (!LVGL_Port_TestAllocatorIntegrity()) {
        s_auto_scene_enabled = 0U;
        s_stats.auto_scene = 0U;
        FaultDiag_GuardPanic(LVGL_DEMO_HEAP_DIAG_GUARD_MASK, LVGL_DEMO_HEAP_DIAG_GUARD_MASK);
    }
}

/**
 * @brief 阶段-11/12 合成器为单个压力图块保存的最小运行时状态。
 * @details 这里只保存对象身份和当前不透明度；位置、尺寸和精灵图源每次 compose 前从真实对象/图集重新采样，
 *          因而动画仍由真实 LVGL 对象驱动，本结构不形成第二套界面状态机。
 */
typedef struct {
    lv_obj_t *obj;        /**< 对应的真实压力图块对象；对象保持存活用于动画/状态所有权。 */
    uint8_t opa;          /**< 从对象当前样式/状态采样的透明度，范围 0~255。 */
    uint8_t reserved[3];  /**< 仅用于结构对齐和未来诊断扩展；当前逻辑不读取这些字节。 */
} LVGL_DemoBatchTileState;

static LVGL_DemoBatchTileState s_batch_tile_state[LVGL_DEMO_BATCH_TILE_COUNT] LVGL_MEM_CAPACITY; /**< 128 个压力图块的合成器状态表；保存对象指针和当前不透明度，不保存像素本体。 */
static LVGL_PortArgb8888Sprite s_batch_commands[LVGL_DEMO_BATCH_TILE_COUNT] LVGL_MEM_CAPACITY; /**< 每个动画通过后由 CPU 更新的 128 条精灵图混合命令；移植层同步合成器借用读取。 */
static uint8_t s_batch_layer_pixels[LVGL_DEMO_BATCH_LAYER_BYTES] LVGL_MEM_DRAW; /**< 阶段-11 中间整屏 WT ARGB8888 图层；阶段-12 直接路径启用时不再用于整屏预合成。 */
static lv_image_dsc_t s_batch_layer_dsc; /**< 把 `s_batch_layer_pixels` 描述成 LVGL 图像的描述符；仅阶段-11 批处理合成器需要。 */
static uint8_t s_batch_layer_ready; /**< 阶段-11 批处理图层描述符/像素区是否已完成初始化。 */
static uint8_t s_benchmark_batch_compositor; /**< 基准测试是否启用阶段-11 ARGB8888 批处理合成器。 */
static uint8_t s_benchmark_direct_compositor; /**< 基准测试是否启用阶段-12 直接-RGB565 合成器。 */
static uint8_t s_batch_draw_event_installed; /**< 根对象上用于生成合成图像任务的绘制 event 回调是否已安装，防止重复注册。 */
static uint8_t s_batch_last_compose_ok; /**< 最近一次批处理/直接合成器构建或合成是否成功；失败时用于触发安全可见回退。 */
static uint8_t s_release_fallback_pending; /**< 产品压力专项路径在动画后合成阶段发现命令/坐标合同漂移时置 1；由下一次 `LVGL_Demo_Service()` 在 LVGL callback 栈外安全降级。 */

static const char *const s_scene_names[LVGL_DEMO_SCENE_COUNT] = {
    "Particle Swarm",
    "Equalizer",
    "Motion Cards",
    "Text Stream",
    "Bubble Morph",
    "Scanlines",
    "Comet Rain",
    "Parallax Lanes",
    "Stress Mixer"
};

static const char *const s_profile_variant_names[LVGL_DEMO_PROFILE_COUNT] = {
    "full",
    "no-shadow",
    "no-round",
    "no-text",
    "no-rotation",
    "sprite-rot",
    "dma2d-flat"
};

/**
 * @brief 判断当前演示性能分析变体是否要求关闭 `shadow` 视觉特性。
 * @return 1 表示当前性能分析变体要求关闭阴影；否则返回 0。
 */
static uint8_t demo_profile_no_shadow(void)
{
    return (uint8_t)(s_profile_variant == LVGL_DEMO_PROFILE_NO_SHADOW ||
                     s_profile_variant == LVGL_DEMO_PROFILE_DMA2D_FLAT);
}

/**
 * @brief 判断当前演示性能分析变体是否要求关闭 `round` 视觉特性。
 * @return 1 表示当前性能分析变体要求关闭圆角；否则返回 0。
 */
static uint8_t demo_profile_no_round(void)
{
    return (uint8_t)(s_profile_variant == LVGL_DEMO_PROFILE_NO_ROUND ||
                     s_profile_variant == LVGL_DEMO_PROFILE_DMA2D_FLAT);
}

/**
 * @brief 判断当前演示性能分析变体是否要求关闭 `text` 视觉特性。
 * @return 1 表示当前性能分析变体要求关闭文本；否则返回 0。
 */
static uint8_t demo_profile_no_text(void)
{
    return (uint8_t)(s_profile_variant == LVGL_DEMO_PROFILE_NO_TEXT ||
                     s_profile_variant == LVGL_DEMO_PROFILE_DMA2D_FLAT);
}

/**
 * @brief 判断当前演示性能分析变体是否要求关闭 `rotation` 视觉特性。
 * @return 1 表示当前性能分析变体要求关闭旋转；否则返回 0。
 */
static uint8_t demo_profile_no_rotation(void)
{
    return (uint8_t)(s_profile_variant == LVGL_DEMO_PROFILE_NO_ROTATION ||
                     s_profile_variant == LVGL_DEMO_PROFILE_DMA2D_FLAT);
}

/**
 * @brief 判断当前性能分析变体是否使用预计算精灵图旋转。
 * @return 1 表示当前性能分析变体使用预计算精灵图旋转；否则返回 0。
 */
static uint8_t demo_profile_sprite_rotation(void)
{
    return (uint8_t)(s_profile_variant == LVGL_DEMO_PROFILE_SPRITE_ROTATION);
}

/**
 * @brief 判断当前性能分析是否采用最扁平的视觉样式组合。
 * @return 1 表示当前性能分析变体要求使用扁平化样式；否则返回 0。
 */
static uint8_t demo_profile_flat(void)
{
    return (uint8_t)(s_profile_variant == LVGL_DEMO_PROFILE_DMA2D_FLAT);
}

/**
 * @brief 统计压力 Mixer 生成的绘制-任务类型，并按 LVGL 9.5 DMA2D 填充规则预测可接管填充。
 * @note 事件发生在绘制单元 evaluate 之前，因此这里不把“eligible”伪装成真实 DMA2D 传输；
 *       真实原生 DMA2D 执行仍由 lvgl_port 在硬件 TC 标志上统计。
 * @param e LVGL 事件对象；函数通过它读取当前绘制任务，不保存该指针。
 */
static void demo_draw_task_event(lv_event_t *e)
{
    /* 局部变量：`task`：当前 LVGL 绘制任务指针；生命周期由 LVGL 调度器拥有。 */
    lv_draw_task_t *task;
    /* 局部变量：`type`：当前绘制任务、事件或模式的枚举类型，用于选择对应统计/处理分支。 */
    lv_draw_task_type_t type;

    if (!s_draw_probe_enabled || e == NULL) return;
    task = lv_event_get_draw_task(e);
    if (task == NULL) return;

    type = lv_draw_task_get_type(task);
    ++s_draw_profile.total;
    switch (type) {
        case LV_DRAW_TASK_TYPE_FILL: {
            /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
            lv_draw_fill_dsc_t *dsc = (lv_draw_fill_dsc_t *)lv_draw_task_get_draw_dsc(task);
            ++s_draw_profile.fill;
            if (dsc != NULL && dsc->radius == 0 && dsc->grad.dir == LV_GRAD_DIR_NONE &&
                dsc->base.layer != NULL && dsc->base.layer->color_format == LV_COLOR_FORMAT_RGB565)
                ++s_draw_profile.dma2d_fill_eligible;
            break;
        }
        case LV_DRAW_TASK_TYPE_BORDER:
            ++s_draw_profile.border;
            break;
        case LV_DRAW_TASK_TYPE_BOX_SHADOW:
            ++s_draw_profile.box_shadow;
            break;
        case LV_DRAW_TASK_TYPE_LETTER:
            ++s_draw_profile.letter;
            break;
        case LV_DRAW_TASK_TYPE_LABEL:
            ++s_draw_profile.label;
            break;
        case LV_DRAW_TASK_TYPE_IMAGE:
            ++s_draw_profile.image;
            break;
        case LV_DRAW_TASK_TYPE_LAYER:
            ++s_draw_profile.layer;
            break;
        case LV_DRAW_TASK_TYPE_LINE:
        case LV_DRAW_TASK_TYPE_ARC:
        case LV_DRAW_TASK_TYPE_TRIANGLE:
            ++s_draw_profile.line_arc_triangle;
            break;
        default:
            ++s_draw_profile.other;
            break;
    }
}

/**
 * @brief 以可验证方式给对象追加一个 event descriptor。
 * @param obj 目标 LVGL 对象。
 * @param cb event callback。
 * @param filter 事件过滤码。
 * @param user_data 回调用户参数。
 * @return 1=descriptor 确实出现在 event array 新尾项；0=分配/扩容/发布任一步失败。
 * @details LVGL 9.5 的 `lv_event_add()` 会先分配 descriptor，再调用 `lv_array_push_back()`；
 *          该版本没有把 push-back 失败向上传递，因此仅检查 `lv_obj_add_event_cb()!=NULL` 不能证明
 *          descriptor 真正进入对象 event list。这里额外验证 count 单调 +1 且新尾项就是返回 descriptor，
 *          把低内存下的“返回非 NULL 但 event array 未扩容成功”收敛为 fail-closed。
 */
static uint8_t demo_add_event_checked(lv_obj_t *obj, lv_event_cb_t cb, lv_event_code_t filter, void *user_data)
{
    uint32_t before;
    uint32_t after;
    lv_event_dsc_t *dsc;

    if (obj == NULL || cb == NULL) return 0U;
    before = lv_obj_get_event_count(obj);
    if (before == UINT32_MAX) return 0U;

    dsc = lv_obj_add_event_cb(obj, cb, filter, user_data);
    if (dsc == NULL) return 0U;

    after = lv_obj_get_event_count(obj);
    if (after != (before + 1U)) return 0U;
    if (lv_obj_get_event_dsc(obj, before) != dsc) return 0U;
    return 1U;
}

/**
 * @brief 为对象安装仅诊断使用的绘制-任务事件探针，用于统计真实任务类型。
 * @param obj 目标 LVGL 对象；函数不接管对象生命周期。
 */
static void demo_attach_draw_probe(lv_obj_t *obj)
{
    if (obj == NULL || !s_draw_probe_enabled) return;
    /* 诊断探针不是业务正确性的必要条件。descriptor/array 发布失败时保持对象原样，
     * 不能只打开 SEND_DRAW_TASK_EVENTS 却没有对应 observer，更不能在低内存状态继续扩大 event-list churn。 */
    if (demo_add_event_checked(obj, demo_draw_task_event, LV_EVENT_DRAW_TASK_ADDED, NULL))
        lv_obj_add_flag(obj, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
}

static const uint32_t s_demo_palette[8] = {
    0x38BDF8UL, 0x22C55EUL, 0xF59E0BUL, 0xF43F5EUL,
    0xA78BFAUL, 0x2DD4BFUL, 0xFB7185UL, 0x60A5FAUL
};

/* 压力 Mixer 中参与旋转的 `i % 4 == 0` 图块只会命中 palette 0/4。
 * 因此只缓存这两个颜色；阶段-4 把角度/尺寸分辨率提高到 25×8 后，像素缓存仍只有 518,400 B，
 * 全部位于 WB SDRAM，不占 LVGL 堆或片内 SRAM。 */
static const uint8_t s_rot_palette_index[LVGL_DEMO_ROT_COLORS] = {0U, 4U}; /**< 旋转精灵图使用的颜色索引集合；静态只读，用于组合预计算图集变体。 */

/**
 * @brief 从演示固定调色板中取得一个 LVGL 颜色。
 * @param i 调色板选择索引；函数仅使用低 3 位，因此任意 uint32_t 输入都会安全映射到 8 个颜色之一。
 * @return 对应 0xRRGGBB 调色板项转换得到的 `lv_color_t`。
 */
static lv_color_t demo_color(uint32_t i)
{
    return lv_color_hex(s_demo_palette[i & 7U]);
}

/* -12..+12 度每 1° 一帧；Q15 表放 Flash，不消耗 SRAM。尺寸桶精确覆盖压力的 5..12 px。 */
static const int16_t s_rot_sin_q15[LVGL_DEMO_ROT_ANGLES] = {
    -6813, -6252, -5690, -5126, -4560, -3993, -3425, -2856, -2286, -1715,
    -1144,  -572,     0,   572,  1144,  1715,  2286,  2856,  3425,  3993,
     4560,  5126,  5690,  6252,  6813
};
static const int16_t s_rot_cos_q15[LVGL_DEMO_ROT_ANGLES] = {
    32051, 32165, 32269, 32364, 32448, 32523, 32587, 32642, 32687, 32722,
    32747, 32762, 32767, 32762, 32747, 32722, 32687, 32642, 32587, 32523,
    32448, 32364, 32269, 32165, 32051
};
static const uint8_t s_rot_sizes[LVGL_DEMO_ROT_SIZES] = {5U, 6U, 7U, 8U, 9U, 10U, 11U, 12U}; /**< 旋转精灵图的离散逻辑尺寸表；动画只选择预计算尺寸，不在运行时做任意缩放。 */

/**
 * @brief 根据颜色槽、尺寸槽和角度槽计算旋转精灵图缓存的线性帧下标。
 * @param color 旋转精灵图缓存的颜色槽下标。
 * @param size_idx 预计算精灵图缓存的离散尺寸下标。
 * @param angle_idx 预计算旋转缓存的离散角度下标。
 * @return 对应 `s_rot_cache_dsc[]` 与 `s_rot_cache_pixels[]` 的线性帧编号。
 */
static uint32_t demo_rot_frame_index(uint32_t color, uint32_t size_idx, uint32_t angle_idx)
{
    return ((color & 7U) * LVGL_DEMO_ROT_SIZES + size_idx) * LVGL_DEMO_ROT_ANGLES + angle_idx;
}

/**
 * @brief 把连续动画尺寸值量化为旋转精灵图缓存的离散尺寸下标。
 * @param value 当前动画插值后的整数值。
 * @return 旋转精灵图尺寸缓存下标，范围 `0 .. LVGL_DEMO_ROT_SIZES-1`；输入小于/大于边界时夹紧到首/末槽。
 */
static uint8_t demo_rot_size_index(int32_t value)
{
    if (value <= 5) return 0U;
    if (value >= 12) return (uint8_t)(LVGL_DEMO_ROT_SIZES - 1U);
    return (uint8_t)(value - 5);
}

/**
 * @brief 把连续旋转角量化为预计算旋转缓存的离散角度下标。
 * @param value 当前动画插值后的整数值。
 * @return 旋转精灵图角度缓存下标，范围 `0 .. LVGL_DEMO_ROT_ANGLES-1`；输入先夹紧到 -12.0°..+12.0° 再按 1° 最近邻量化。
 */
static uint8_t demo_rot_angle_index(int32_t value)
{
    /* 局部变量：`clamped`：把调用者输入限制到缓存/硬件支持范围后的值，后续量化不会越界。 */
    int32_t clamped = value;
    if (clamped < -120) clamped = -120;
    if (clamped > 120) clamped = 120;
    /* LVGL 旋转单位为 0.1°；+120 把范围平移到 0..240，再按 1°(10 units)最近邻取样。 */
    return (uint8_t)((clamped + 125) / 10);
}

/**
 * @brief 离线生成一个指定颜色/尺寸/角度的 ARGB8888 旋转精灵图缓存帧。
 * @param dst 目标 ARGB8888 像素地址；调用者保证该地址指向当前预计算帧内的一个完整 32 位像素。
 * @param rgb 24 位 RGB 颜色值，格式为 `0x00RRGGBB`；函数会在写入前补上计算得到的透明度。
 * @param size_idx 离散尺寸缓存下标。
 * @param angle_idx 离散旋转角缓存下标。
 */
static void demo_rot_render_frame(uint32_t *dst, uint32_t rgb, uint8_t size_idx, uint8_t angle_idx)
{
    /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
    uint32_t x;
    /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
    uint32_t y;
    /* 局部变量：`half_q8`：旋转方块半边长的 Q8 定点值，用于亚像素精度的边缘覆盖计算。 */
    int32_t half_q8 = (int32_t)s_rot_sizes[size_idx] * 128;
    /* 局部变量：`sin_q15`：当前离散旋转角对应的 Q15 正弦值，来自 Flash 预计算表。 */
    int32_t sin_q15 = s_rot_sin_q15[angle_idx];
    /* 局部变量：`cos_q15`：当前离散旋转角对应的 Q15 余弦值，来自 Flash 预计算表。 */
    int32_t cos_q15 = s_rot_cos_q15[angle_idx];

    for (y = 0U; y < LVGL_DEMO_ROT_FRAME_H; ++y) {
        for (x = 0U; x < LVGL_DEMO_ROT_FRAME_W; ++x) {
            /* 局部变量：`dx_q8`：当前目标像素中心相对精灵图中心的 X 偏移，Q8 定点。 */
            int32_t dx_q8 = ((int32_t)(2U * x + 1U) - (int32_t)LVGL_DEMO_ROT_FRAME_W) * 128;
            /* 局部变量：`dy_q8`：当前目标像素中心相对精灵图中心的 Y 偏移，Q8 定点。 */
            int32_t dy_q8 = ((int32_t)(2U * y + 1U) - (int32_t)LVGL_DEMO_ROT_FRAME_H) * 128;
            /* 局部变量：`sx_q8`：逆旋转后映射到未旋转精灵图空间的 X 坐标，Q8 定点。 */
            int32_t sx_q8 = (int32_t)(((int64_t)dx_q8 * cos_q15 + (int64_t)dy_q8 * sin_q15) >> 15);
            /* 局部变量：`sy_q8`：逆旋转后映射到未旋转精灵图空间的 Y 坐标，Q8 定点。 */
            int32_t sy_q8 = (int32_t)((-(int64_t)dx_q8 * sin_q15 + (int64_t)dy_q8 * cos_q15) >> 15);
            /* 局部变量：`ax`：旋转空间 X 坐标的绝对值，用于计算到正方形边缘的距离。 */
            int32_t ax = (sx_q8 < 0) ? -sx_q8 : sx_q8;
            /* 局部变量：`ay`：旋转空间 Y 坐标的绝对值，用于计算到正方形边缘的距离。 */
            int32_t ay = (sy_q8 < 0) ? -sy_q8 : sy_q8;
            /* 局部变量：`edge_q8`：当前像素中心到旋转方块边缘的有符号 Q8 距离，用于生成抗锯齿透明度。 */
            int32_t edge_q8 = half_q8 - ((ax > ay) ? ax : ay);
            /* 局部变量：`alpha`：当前预渲染像素的 8 位透明度，写入 ARGB8888 高字节。 */
            uint32_t alpha;

            /* 一像素宽的轻量 AA：边界 ±0.5 px 内线性覆盖，其余全透明/全不透明。 */
            if (edge_q8 <= -128) alpha = 0U;
            else if (edge_q8 >= 128) alpha = 255U;
            else alpha = (uint32_t)(((edge_q8 + 128) * 255) / 256);
            dst[y * LVGL_DEMO_ROT_FRAME_W + x] = (alpha << 24) | (rgb & 0x00FFFFFFUL);
        }
    }
}

/** @brief 冷资源缺失/损坏时只给 Production fallback 记一次，防止两套 atlas 各自重复累计。 */
static void demo_cold_asset_note_fallback(void)
{
    if (!s_cold_fallback_recorded) {
        s_cold_fallback_recorded = 1U;
        ++s_release_stats.fallbacks;
    }
}

/** @brief 根据固定图集 ABI 重建旋转 atlas 的 LVGL 描述符；像素必须已经存在于 hot cache。 */
static void demo_rot_cache_build_descriptors(void)
{
    uint32_t color;
    uint32_t size_idx;
    uint32_t angle_idx;
    memset(s_rot_cache_dsc, 0, sizeof(s_rot_cache_dsc));
    for (color = 0U; color < LVGL_DEMO_ROT_COLORS; ++color) {
        for (size_idx = 0U; size_idx < LVGL_DEMO_ROT_SIZES; ++size_idx) {
            for (angle_idx = 0U; angle_idx < LVGL_DEMO_ROT_ANGLES; ++angle_idx) {
                uint32_t frame = demo_rot_frame_index(color, size_idx, angle_idx);
                uint8_t *pixels = s_rot_cache_pixels + (size_t)frame * LVGL_DEMO_ROT_FRAME_BYTES;
                lv_image_dsc_t *dsc = &s_rot_cache_dsc[frame];
                dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
                dsc->header.cf = LV_COLOR_FORMAT_ARGB8888;
                dsc->header.flags = 0U;
                dsc->header.w = LVGL_DEMO_ROT_FRAME_W;
                dsc->header.h = LVGL_DEMO_ROT_FRAME_H;
                dsc->header.stride = LVGL_DEMO_ROT_FRAME_W * 4U;
                dsc->header.reserved_2 = 0U;
                dsc->data_size = LVGL_DEMO_ROT_FRAME_BYTES;
                dsc->data = pixels;
                dsc->reserved = NULL;
                dsc->reserved_2 = NULL;
            }
        }
    }
}

/** @brief 把已经填好的旋转像素区登记成不可变 DMA2D hot cache。 */
static uint8_t demo_rot_cache_activate(uint8_t source)
{
    demo_rot_cache_build_descriptors();
    if (!LVGL_Port_RegisterImmutableDma2dSource(s_rot_cache_pixels, sizeof(s_rot_cache_pixels))) return 0U;
    s_rot_cache_ready = 1U;
    s_release_stats.rot_cache_source = source;
    return 1U;
}

/** @brief 只尝试从 HAS2 W25Q64 冷资源读取旋转 atlas；不做本地生成回退。 */
static uint8_t demo_rot_cache_load_w25q64(void)
{
    AppAssetView view;

    if (s_rot_cache_ready) return 1U;
    if (!BSP_Memory_DMA2DCanAccess(s_rot_cache_pixels, sizeof(s_rot_cache_pixels))) return 0U;
    if (AppAssets_EnsureView(&s_rot_asset_cache, &view) != BOARD_ASSETS_OK) return 0U;
    if (view.data != (const void *)s_rot_cache_pixels ||
        view.size != sizeof(s_rot_cache_pixels) ||
        view.format != (uint32_t)BOARD_ASSET_FORMAT_LVGL_ROT_ATLAS) {
        AppAssets_InvalidateCache(&s_rot_asset_cache);
        return 0U;
    }
    return demo_rot_cache_activate(LVGL_DEMO_COLD_SOURCE_W25Q64);
}

/** @brief 使用当前固件已经真机验证过的算法在 WB SDRAM 重新生成旋转 atlas。 */
static uint8_t demo_rot_cache_generate(uint8_t source)
{
    uint32_t color;
    uint32_t size_idx;
    uint32_t angle_idx;
    if (s_rot_cache_ready) return 1U;
    if (!BSP_Memory_DMA2DCanAccess(s_rot_cache_pixels, sizeof(s_rot_cache_pixels))) return 0U;
    for (color = 0U; color < LVGL_DEMO_ROT_COLORS; ++color) {
        for (size_idx = 0U; size_idx < LVGL_DEMO_ROT_SIZES; ++size_idx) {
            for (angle_idx = 0U; angle_idx < LVGL_DEMO_ROT_ANGLES; ++angle_idx) {
                uint32_t frame = demo_rot_frame_index(color, size_idx, angle_idx);
                uint8_t *pixels = s_rot_cache_pixels + (size_t)frame * LVGL_DEMO_ROT_FRAME_BYTES;
                demo_rot_render_frame((uint32_t *)(void *)pixels, s_demo_palette[s_rot_palette_index[color]],
                                      (uint8_t)size_idx, (uint8_t)angle_idx);
            }
        }
    }
    return demo_rot_cache_activate(source);
}

/**
 * @brief 确保旋转 atlas hot cache 可用；正常优先 W25Q64，缺失/损坏时保留旧本地生成路径作为安全回退。
 */
static uint8_t demo_rot_cache_ensure(void)
{
    if (s_rot_cache_ready) return 1U;
    if (demo_rot_cache_load_w25q64()) return 1U;
    if (!demo_rot_cache_generate(LVGL_DEMO_COLD_SOURCE_GENERATED)) return 0U;
    demo_cold_asset_note_fallback();
    return 1U;
}

/**
 * @brief 把原压力图块下标（排除 `i % 4 == 0` 的旋转图块）压缩到 0..95 的缓存样式槽。
 * @param tile_index 压力图块的逻辑下标，范围必须落在场景图块总数以内。
 * @param slot 输出参数；成功时写入对应的预渲染样式槽编号。
 * @return 1 表示映射成功；0 表示输出指针为空、下标越界或该图块属于旋转对象而不应进入此缓存。
 */
static uint8_t demo_tile_sprite_style_slot(uint32_t tile_index, uint8_t *slot)
{
    /* 局部变量：`compact`：去掉每 4 个图块中旋转对象后得到的连续图块序号，用于映射 96 个样式槽。 */
    uint32_t compact;

    if (slot == NULL || tile_index >= LVGL_DEMO_STRESS_TILES || (tile_index % 4U) == 0U) return 0U;
    compact = tile_index - ((tile_index + 3U) / 4U);
    if (compact >= LVGL_DEMO_TILE_SPRITE_STYLES) return 0U;
    *slot = (uint8_t)compact;
    return 1U;
}

/**
 * @brief 根据样式槽和尺寸下标计算图块精灵图缓存的线性帧下标。
 * @param style_slot 预渲染图块样式槽下标。
 * @param size_idx 离散尺寸缓存下标。
 * @return `s_tile_sprite_dsc[]`/像素图集中的线性帧下标，由样式槽和尺寸槽唯一确定。
 */
static uint32_t demo_tile_sprite_frame_index(uint8_t style_slot, uint8_t size_idx)
{
    return (uint32_t)style_slot * LVGL_DEMO_TILE_SPRITE_SIZES + (uint32_t)size_idx;
}

/**
 * @brief 返回指定压力图块的预留视觉边距，用于合成位置和裁剪计算。
 * @param tile_index 压力图块下标。
 * @return 对应 LVGL 原生路径评估器计算出的当前动画插值值；本包装器只增加统计，不修改结果。
 */
static int32_t demo_tile_sprite_margin(uint32_t tile_index)
{
    return ((tile_index % 3U) == 0U) ? LVGL_DEMO_TILE_SPRITE_SHADOW_MARGIN : 0;
}

/**
 * @brief 返回指定压力图块/尺寸状态的实际精灵图外接尺寸。
 * @param tile_index 压力图块下标。
 * @param size_idx 离散尺寸缓存下标。
 * @return 指定图块/尺寸槽对应的预渲染精灵图外接正方形边长，单位像素。
 */
static uint32_t demo_tile_sprite_extent(uint32_t tile_index, uint8_t size_idx)
{
    return (uint32_t)s_rot_sizes[size_idx] + (uint32_t)(2 * demo_tile_sprite_margin(tile_index));
}

/**
 * @brief 用 LVGL 9.5 自己的 SW 阴影/填充/边框渲染器离线建立一帧可变尺寸 ARGB8888 图块。
 * @details 这里故意不自己近似圆角/阴影算法；离线生成成本不计入基准测试窗口，换取运行期只剩
 *          variable-图像任务。阴影图块使用 7 px 透明边界匹配原 `_real_area`，无阴影图块不加边界；
 *          运行时图像 x/y 同步减相同 margin，因此 body 的视觉位置和原 lv_obj 一致。
 * @param pixels 目标预渲染像素缓冲首地址。
 * @param tile_index 压力图块的逻辑下标。
 * @param size_idx 预计算精灵图缓存的离散尺寸下标。
 */
static uint8_t demo_tile_sprite_render_frame(uint8_t *pixels, uint32_t tile_index, uint8_t size_idx)
{
    /* 局部变量：`draw_buf`：临时 LVGL 绘制缓冲描述符；只包装本函数正在生成的预渲染像素，不拥有底层 SDRAM 存储。 */
    lv_draw_buf_t draw_buf;
    /* 局部变量：`layer`：当前 LVGL 绘制图层指针；绘制缓冲所有权由 LVGL 渲染器管理。 */
    lv_layer_t layer;
    /* 局部变量：`task`：当前 LVGL 绘制任务指针；生命周期由 LVGL 调度器拥有。 */
    lv_draw_task_t task;
    /* 局部变量：`full`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
    lv_area_t full;
    /* 局部变量：`body`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
    lv_area_t body;
    /* 局部变量：`size`：当前预渲染图块的主体逻辑尺寸，单位像素。 */
    uint32_t size;
    /* 局部变量：`extent`：包含主体、圆角、边框/阴影后的精灵图外接尺寸，单位像素。 */
    uint32_t extent;
    /* 局部变量：`margin`：把图块主体居中放进预渲染精灵图画布时四周预留的像素边距。 */
    int32_t margin;

    if (pixels == NULL || size_idx >= LVGL_DEMO_TILE_SPRITE_SIZES) return 0U;
    size = (uint32_t)s_rot_sizes[size_idx];
    margin = demo_tile_sprite_margin(tile_index);
    extent = demo_tile_sprite_extent(tile_index, size_idx);
    if (extent > LVGL_DEMO_TILE_SPRITE_FRAME_W) return 0U;
    memset(pixels, 0, LVGL_DEMO_TILE_SPRITE_FRAME_BYTES);
    if (lv_draw_buf_init(&draw_buf,
                         extent,
                         extent,
                         LV_COLOR_FORMAT_ARGB8888,
                         LVGL_DEMO_TILE_SPRITE_FRAME_W * 4U,
                         pixels,
                         LVGL_DEMO_TILE_SPRITE_FRAME_BYTES) != LV_RESULT_OK) return 0U;
    lv_draw_buf_set_flag(&draw_buf, LV_IMAGE_FLAGS_MODIFIABLE);

    full.x1 = 0;
    full.y1 = 0;
    full.x2 = (int32_t)extent - 1;
    full.y2 = (int32_t)extent - 1;
    body.x1 = margin;
    body.y1 = margin;
    body.x2 = body.x1 + (int32_t)size - 1;
    body.y2 = body.y1 + (int32_t)size - 1;

    lv_layer_init(&layer);
    layer.draw_buf = &draw_buf;
    layer.buf_area = full;
    layer.phy_clip_area = full;
    layer._clip_area = full;
    layer.color_format = LV_COLOR_FORMAT_ARGB8888;
    layer.opa = LV_OPA_COVER;
    layer.all_tasks_added = true;

    memset(&task, 0, sizeof(task));
    task.area = body;
    task._real_area = full;
    task.clip_area_original = full;
    task.clip_area = full;
    task.target_layer = &layer;
    task.opa = LV_OPA_COVER;

    if ((tile_index % 3U) == 0U) {
        /* 局部变量：`shadow`：当前图块的 LVGL 阴影绘制描述符；只用于离线生成这一帧精灵图。 */
        lv_draw_box_shadow_dsc_t shadow;
        lv_draw_box_shadow_dsc_init(&shadow);
        shadow.radius = (int32_t)(tile_index % 7U);
        shadow.color = demo_color(tile_index + 2U);
        shadow.width = 7;
        shadow.spread = 0;
        shadow.ofs_x = 0;
        shadow.ofs_y = 0;
        shadow.opa = (lv_opa_t)110;
        shadow.bg_cover = 1U;
        lv_draw_sw_box_shadow(&task, &shadow, &body);
    }

    {
        /* 局部变量：`fill`：当前图块的 LVGL 填充绘制描述符；只用于离线生成这一帧精灵图。 */
        lv_draw_fill_dsc_t fill;
        lv_draw_fill_dsc_init(&fill);
        fill.radius = (int32_t)(tile_index % 7U);
        fill.color = demo_color(tile_index);
        fill.opa = LV_OPA_COVER;
        lv_draw_sw_fill(&task, &fill, &body);
    }

    if ((tile_index & 1U) != 0U) {
        /* 局部变量：`border`：当前图块的 LVGL 边框绘制描述符；只用于离线生成这一帧精灵图。 */
        lv_draw_border_dsc_t border;
        lv_draw_border_dsc_init(&border);
        border.radius = (int32_t)(tile_index % 7U);
        border.color = lv_color_hex(0xF8FAFCUL);
        border.width = 1;
        border.opa = LV_OPA_COVER;
        border.side = LV_BORDER_SIDE_FULL;
        lv_draw_sw_border(&task, &border, &body);
    }

    return 1U;
}

/** @brief 根据固定 Stress 样式槽映射重建 tile atlas 的 LVGL 描述符。 */
static void demo_tile_sprite_cache_build_descriptors(void)
{
    uint32_t tile_index;
    uint32_t size_idx;
    memset(s_tile_sprite_cache_dsc, 0, sizeof(s_tile_sprite_cache_dsc));
    for (tile_index = 0U; tile_index < LVGL_DEMO_STRESS_TILES; ++tile_index) {
        uint8_t slot;
        if (!demo_tile_sprite_style_slot(tile_index, &slot)) continue;
        for (size_idx = 0U; size_idx < LVGL_DEMO_TILE_SPRITE_SIZES; ++size_idx) {
            uint32_t frame = demo_tile_sprite_frame_index(slot, (uint8_t)size_idx);
            uint8_t *pixels = s_tile_sprite_cache_pixels + (size_t)frame * LVGL_DEMO_TILE_SPRITE_FRAME_BYTES;
            lv_image_dsc_t *dsc = &s_tile_sprite_cache_dsc[frame];
            dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
            dsc->header.cf = LV_COLOR_FORMAT_ARGB8888;
            dsc->header.flags = 0U;
            dsc->header.w = demo_tile_sprite_extent(tile_index, (uint8_t)size_idx);
            dsc->header.h = dsc->header.w;
            dsc->header.stride = LVGL_DEMO_TILE_SPRITE_FRAME_W * 4U;
            dsc->header.reserved_2 = 0U;
            dsc->data_size = LVGL_DEMO_TILE_SPRITE_FRAME_BYTES;
            dsc->data = pixels;
            dsc->reserved = NULL;
            dsc->reserved_2 = NULL;
        }
    }
}

static uint8_t demo_tile_sprite_cache_activate(uint8_t source)
{
    demo_tile_sprite_cache_build_descriptors();
    if (!LVGL_Port_RegisterImmutableDma2dSource(s_tile_sprite_cache_pixels,
                                                 sizeof(s_tile_sprite_cache_pixels))) return 0U;
    s_tile_sprite_cache_ready = 1U;
    s_release_stats.tile_cache_source = source;
    return 1U;
}

/** @brief 只尝试从 HAS2 W25Q64 冷资源读取 tile atlas；不做本地生成回退。 */
static uint8_t demo_tile_sprite_cache_load_w25q64(void)
{
    AppAssetView view;

    if (s_tile_sprite_cache_ready) return 1U;
    if (!BSP_Memory_DMA2DCanAccess(s_tile_sprite_cache_pixels, sizeof(s_tile_sprite_cache_pixels))) return 0U;
    if (AppAssets_EnsureView(&s_tile_asset_cache, &view) != BOARD_ASSETS_OK) return 0U;
    if (view.data != (const void *)s_tile_sprite_cache_pixels ||
        view.size != sizeof(s_tile_sprite_cache_pixels) ||
        view.format != (uint32_t)BOARD_ASSET_FORMAT_LVGL_TILE_ATLAS) {
        AppAssets_InvalidateCache(&s_tile_asset_cache);
        return 0U;
    }
    return demo_tile_sprite_cache_activate(LVGL_DEMO_COLD_SOURCE_W25Q64);
}

/** @brief 使用 LVGL 9.5 当前 SW renderer 在 WB SDRAM 生成 tile atlas；factory 与安全回退共用同一算法。 */
static uint8_t demo_tile_sprite_cache_generate(uint8_t source)
{
    uint32_t tile_index;
    uint32_t size_idx;
    if (s_tile_sprite_cache_ready) return 1U;
    if (!BSP_Memory_DMA2DCanAccess(s_tile_sprite_cache_pixels, sizeof(s_tile_sprite_cache_pixels))) return 0U;
    for (tile_index = 0U; tile_index < LVGL_DEMO_STRESS_TILES; ++tile_index) {
        uint8_t slot;
        if (!demo_tile_sprite_style_slot(tile_index, &slot)) continue;
        for (size_idx = 0U; size_idx < LVGL_DEMO_TILE_SPRITE_SIZES; ++size_idx) {
            uint32_t frame = demo_tile_sprite_frame_index(slot, (uint8_t)size_idx);
            uint8_t *pixels = s_tile_sprite_cache_pixels + (size_t)frame * LVGL_DEMO_TILE_SPRITE_FRAME_BYTES;
            if (!demo_tile_sprite_render_frame(pixels, tile_index, (uint8_t)size_idx)) return 0U;
        }
    }
    return demo_tile_sprite_cache_activate(source);
}

/**
 * @brief 确保 tile atlas hot cache 可用；正常优先 W25Q64，缺失/损坏时使用原 Stage-10 生成路径回退。
 */
static uint8_t demo_tile_sprite_cache_ensure(void)
{
    if (s_tile_sprite_cache_ready) return 1U;
    if (demo_tile_sprite_cache_load_w25q64()) return 1U;
    if (!demo_tile_sprite_cache_generate(LVGL_DEMO_COLD_SOURCE_GENERATED)) return 0U;
    demo_cold_asset_note_fallback();
    return 1U;
}

/**
 * @brief 读取图块精灵图对象当前样式槽和离散尺寸状态。
 * @param obj 目标 LVGL 对象；函数不接管对象生命周期。
 * @param style_slot 预渲染图块样式槽下标。
 * @param size_idx 离散尺寸缓存下标。
 * @return 1 表示对象源描述符属于图块精灵图图集且成功解码出样式/尺寸槽；0 表示对象不匹配该缓存合同。
 */
static uint8_t demo_tile_sprite_get_state(lv_obj_t *obj, uint8_t *style_slot, uint8_t *size_idx)
{
    /* 局部变量：`src`：当前 `lv_image` 对象绑定的图像源描述符指针；只读用于判断它是否属于本演示的预渲染图集。 */
    const void *src;
    /* 局部变量：`src_addr`：当前图像源描述符转换后的整数地址，用于与图集描述符数组地址范围比较。 */
    uintptr_t src_addr;
    /* 局部变量：`base_addr`：对应预渲染图集描述符数组的首地址；线性帧号由 `src_addr-base_addr` 解码。 */
    uintptr_t base_addr;
    /* 局部变量：`span`：整个图集描述符数组占用的字节跨度，用于拒绝指向数组之外的 LVGL 图像源。 */
    uintptr_t span;
    /* 局部变量：`offset`：当前描述符相对图集首地址的字节偏移；必须按 `sizeof(lv_image_dsc_t)` 整除后才能转换为帧号。 */
    uintptr_t offset;
    /* 局部变量：`frame`：根据 `lv_image_get_src()` 指向描述符数组的字节偏移解码出的图块精灵图线性帧号。 */
    uint32_t frame;

    if (obj == NULL || style_slot == NULL || size_idx == NULL || !s_tile_sprite_cache_ready) return 0U;
    src = lv_image_get_src(obj);
    if (src == NULL) return 0U;
    src_addr = (uintptr_t)src;
    base_addr = (uintptr_t)s_tile_sprite_cache_dsc;
    span = (uintptr_t)sizeof(lv_image_dsc_t) * (uintptr_t)LVGL_DEMO_TILE_SPRITE_FRAME_COUNT;
    if (src_addr < base_addr || src_addr >= (base_addr + span)) return 0U;
    offset = src_addr - base_addr;
    if ((offset % (uintptr_t)sizeof(lv_image_dsc_t)) != 0U) return 0U;
    frame = (uint32_t)(offset / (uintptr_t)sizeof(lv_image_dsc_t));
    *style_slot = (uint8_t)(frame / LVGL_DEMO_TILE_SPRITE_SIZES);
    *size_idx = (uint8_t)(frame % LVGL_DEMO_TILE_SPRITE_SIZES);
    return (*style_slot < LVGL_DEMO_TILE_SPRITE_STYLES) ? 1U : 0U;
}

/**
 * @brief 更新图块精灵图对象状态，并绑定对应预渲染缓存帧。
 * @param obj 目标 LVGL 对象；函数不接管对象生命周期。
 * @param style_slot 预渲染图块样式槽下标。
 * @param size_idx 离散尺寸缓存下标。
 */
static void demo_tile_sprite_set_state(lv_obj_t *obj, uint8_t style_slot, uint8_t size_idx)
{
    /* 局部变量：`frame`：目标图块精灵图的图集线性帧号；用于从描述符数组选择新的图像源。 */
    uint32_t frame;
    if (obj == NULL || !s_tile_sprite_cache_ready || style_slot >= LVGL_DEMO_TILE_SPRITE_STYLES ||
        size_idx >= LVGL_DEMO_TILE_SPRITE_SIZES) return;
    frame = demo_tile_sprite_frame_index(style_slot, size_idx);
    lv_image_set_src(obj, &s_tile_sprite_cache_dsc[frame]);
}

/**
 * @brief 创建一个使用预渲染图块图集的压力图块图像对象，并写入其初始缓存状态。
 * @param parent 父 LVGL 对象；新对象生命周期跟随父对象树。
 * @param tile_index 压力图块逻辑下标，用于选择样式和图集槽位。
 * @param initial_size 初始逻辑尺寸，随后会量化到预计算尺寸桶。
 * @return 新建 LVGL 图像对象；创建失败时返回 NULL。
 */
static lv_obj_t *demo_tile_sprite(lv_obj_t *parent, uint32_t tile_index, int32_t initial_size)
{
    /* 局部变量：`obj`：当前 LVGL 对象指针；本局部变量只借用，不负责释放对象。 */
    lv_obj_t *obj;
    /* 局部变量：`slot`：当前缓存/双缓冲/队列槽位下标；有效范围由对应固定容量限定。 */
    uint8_t slot;

    if (!demo_tile_sprite_style_slot(tile_index, &slot) || !demo_tile_sprite_cache_ensure()) return NULL;
    obj = lv_image_create(parent);
    if (obj == NULL) return NULL;
    ++s_stats.object_count;
    demo_attach_draw_probe(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    demo_tile_sprite_set_state(obj, slot, demo_rot_size_index(initial_size));
    lv_obj_set_style_image_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

/**
 * @brief 维护阶段-11 批量合成器的缓存、绑定或同步合成状态。
 * @return 1 表示阶段-11 批合成中间层及其描述符已经建立；0 表示内存或初始化前提不满足。
 */
static uint8_t demo_batch_layer_ensure(void)
{
    if (s_batch_layer_ready) return 1U;
    if (!BSP_Memory_DMA2DCanAccess(s_batch_layer_pixels, sizeof(s_batch_layer_pixels)) ||
        !BSP_Memory_IsWriteThroughSdram(s_batch_layer_pixels, sizeof(s_batch_layer_pixels))) return 0U;

    memset(&s_batch_layer_dsc, 0, sizeof(s_batch_layer_dsc));
    s_batch_layer_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_batch_layer_dsc.header.cf = LV_COLOR_FORMAT_ARGB8888;
    s_batch_layer_dsc.header.flags = 0U;
    s_batch_layer_dsc.header.w = LVGL_DEMO_BATCH_LAYER_W;
    s_batch_layer_dsc.header.h = LVGL_DEMO_BATCH_LAYER_H;
    s_batch_layer_dsc.header.stride = LVGL_DEMO_BATCH_LAYER_STRIDE;
    s_batch_layer_dsc.header.reserved_2 = 0U;
    s_batch_layer_dsc.data_size = LVGL_DEMO_BATCH_LAYER_BYTES;
    s_batch_layer_dsc.data = s_batch_layer_pixels;
    s_batch_layer_dsc.reserved = NULL;
    s_batch_layer_dsc.reserved_2 = NULL;
    s_batch_layer_ready = 1U;
    return 1U;
}

/**
 * @brief 维护发布级压力专项优化的启停、验证和恢复流程。
 * @return 1 表示当前发布压力场景正处于直接-RGB565 生产环境专用路径；否则返回 0。
 */
static uint8_t demo_release_direct_active(void)
{
    return (uint8_t)(!s_benchmark_mode && s_release_stats.enabled && s_release_stats.stress_optimized);
}

/**
 * @brief 查询当前压力专项合成器是否处于可用/启用状态。
 * @return 1 表示直接合成器当前既被请求又已通过移植层 readiness 检查；否则返回 0。
 */
static uint8_t demo_direct_compositor_active(void)
{
    return (uint8_t)(s_benchmark_direct_compositor || demo_release_direct_active());
}

/**
 * @brief 查询当前压力专项合成器是否处于可用/启用状态。
 * @return 1 表示批处理合成器或直接合成器至少有一个当前生效；否则返回 0。
 */
static uint8_t demo_any_compositor_active(void)
{
    return (uint8_t)(s_benchmark_batch_compositor || demo_direct_compositor_active());
}

/**
 * @brief 从压力图块对象的用户数据/状态表中定位其阶段-11 批量合成状态记录。
 * @param obj 待查询的真实 LVGL 图块对象。
 * @return 对应状态记录指针；对象不属于批量合成表时返回 NULL。
 */
static LVGL_DemoBatchTileState *demo_batch_state_from_obj(lv_obj_t *obj)
{
    /* 局部变量：`user`：当前 LVGL 对象保存的 user_data 值；本函数只读取并验证，不接管其指向对象。 */
    void *user;
    /* 局部变量：`addr`：对象 `user_data` 转换后的整数地址，用于验证其是否精确落在 batch 图块状态数组的某个元素边界。 */
    uintptr_t addr;
    /* 局部变量：`base`：`s_batch_tile_state[]` 第一个元素的首地址，作为 user_data 范围/对齐校验基准。 */
    uintptr_t base;
    /* 局部变量：`end`：`s_batch_tile_state[]` 数组尾后地址；与 `base` 一起验证 user_data 是否真指向某个完整状态元素。 */
    uintptr_t end;

    if (obj == NULL || !demo_any_compositor_active()) return NULL;
    user = lv_obj_get_user_data(obj);
    if (user == NULL) return NULL;
    addr = (uintptr_t)user;
    base = (uintptr_t)&s_batch_tile_state[0];
    end = (uintptr_t)&s_batch_tile_state[LVGL_DEMO_BATCH_TILE_COUNT];
    if (addr < base || addr >= end || ((addr - base) % sizeof(s_batch_tile_state[0])) != 0U) return NULL;
    if (((LVGL_DemoBatchTileState *)user)->obj != obj) return NULL;
    return (LVGL_DemoBatchTileState *)user;
}

/** @brief 在本 tick 的所有动画回调都推进完成后，按最新对象状态生成 128 条直接-DMA2D 精灵图命令。 */
static void demo_batch_compose_after_anim(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`count`：本轮已经成功生成的直接合成器精灵图命令数量；始终不超过 `LVGL_DEMO_BATCH_TILE_COUNT`。 */
    uint32_t count = 0U;

    if (!demo_any_compositor_active() || !s_batch_layer_ready ||
        s_scene != LVGL_DEMO_SCENE_STRESS_MIXER) return;
    s_batch_last_compose_ok = 0U;

    /* LVGL 9.5 的样式位置/尺寸设置接口只会把 layout 标记为脏，`obj->coords` 通常要到后续显示刷新才更新。
     * 阶段-11 合成器却发生在刷新之前，因此必须先在这里显式结算一次待处理 layout，再读取 128 个隐藏图块的最终坐标。 */
    if (s_root == NULL) return;
    lv_obj_update_layout(s_root);

    for (i = 0U; i < LVGL_DEMO_BATCH_TILE_COUNT; ++i) {
        /* 局部变量：`state`：当前图块/对象绑定的模块私有状态记录指针；记录对象、透明度及直接合成器所需的稳定用户数据。 */
        LVGL_DemoBatchTileState *state = &s_batch_tile_state[i];
        /* 局部变量：`cmd`：当前正在填写的直接/批处理精灵图命令元素指针；元素所有权仍属于模块静态命令数组。 */
        LVGL_PortArgb8888Sprite *cmd = &s_batch_commands[count];
        /* 局部变量：`src`：当前隐藏图块的 `lv_image` 源描述符；只读借用，用于提取预渲染精灵图像素和格式。 */
        const void *src;
        /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
        const lv_image_dsc_t *dsc;
        /* 局部变量：`coords`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
        lv_area_t coords;

        if (state->obj == NULL) break;
        src = lv_image_get_src(state->obj);
        if (src == NULL || lv_image_src_get_type(src) != LV_IMAGE_SRC_VARIABLE) break;
        dsc = (const lv_image_dsc_t *)src;
        if (dsc->header.magic != LV_IMAGE_HEADER_MAGIC || dsc->header.cf != LV_COLOR_FORMAT_ARGB8888 ||
            dsc->header.flags != 0U || dsc->data == NULL || dsc->header.w == 0U || dsc->header.h == 0U ||
            dsc->header.w > UINT16_MAX || dsc->header.h > UINT16_MAX ||
            dsc->header.stride < ((uint32_t)dsc->header.w * 4U) || (dsc->header.stride & 3U) != 0U) break;

        lv_obj_get_coords(state->obj, &coords);
        /* Direct 命令 ABI 刻意用 int16 坐标压缩 128 条元数据。当前 240x320 页面永远落在该范围内，
         * 但未来若布局/transform 把对象坐标扩展到 int16 之外，必须拒绝本帧专用路径，不能静默截断后让 DMA2D 写错目标地址。 */
        if (coords.x1 < INT16_MIN || coords.x1 > INT16_MAX ||
            coords.y1 < INT16_MIN || coords.y1 > INT16_MAX) break;
        cmd->src = dsc->data;
        cmd->src_stride_bytes = dsc->header.stride;
        cmd->dst_x = (int16_t)coords.x1;
        cmd->dst_y = (int16_t)coords.y1;
        cmd->width = (uint16_t)dsc->header.w;
        cmd->height = (uint16_t)dsc->header.h;
        cmd->opa = state->opa;
        cmd->reserved[0] = 0U;
        cmd->reserved[1] = 0U;
        cmd->reserved[2] = 0U;
        ++count;
    }

    /* 若隐藏对象树意外不完整，则刻意以 `count=0` 调用移植层，让移植层自己增加错误计数；不要静默吞掉结构破坏。 */
    if (count != LVGL_DEMO_BATCH_TILE_COUNT) {
        if (!s_benchmark_mode && demo_release_direct_active())
            s_release_fallback_pending = 1U;
        if (s_benchmark_batch_compositor) {
            (void)LVGL_Port_Dma2dComposeArgb8888(s_batch_layer_pixels,
                                                  LVGL_DEMO_BATCH_LAYER_W, LVGL_DEMO_BATCH_LAYER_H,
                                                  LVGL_DEMO_BATCH_LAYER_STRIDE, s_batch_commands, 0U);
        }
        return;
    }

    if (demo_direct_compositor_active()) {
        /* 阶段-12 在这里仅快照 128 条当前精灵图命令。根对象随后生成的合成图像任务会在正确 z-顺序处被 DMA2D 绘制单元拦截，
         * 并直接混合到活动 RGB565 图层；因此动画定时器中不再发生整屏 ARGB8888 预合成。 */
        s_batch_last_compose_ok = 1U;
        return;
    }

    s_batch_last_compose_ok = LVGL_Port_Dma2dComposeArgb8888(s_batch_layer_pixels,
                                                              LVGL_DEMO_BATCH_LAYER_W, LVGL_DEMO_BATCH_LAYER_H,
                                                              LVGL_DEMO_BATCH_LAYER_STRIDE,
                                                              s_batch_commands, LVGL_DEMO_BATCH_TILE_COUNT);
}

/**
 * @brief 用一个透明整屏图像绘制任务替代 128 个隐藏图块各自的图像绘制任务，同时保持正确的绘制顺序依赖。
 * @param e LVGL 绘制事件对象；函数只在回调期间读取当前图层，不保存该指针。
 */
static void demo_batch_draw_event(lv_event_t *e)
{
    /* 局部变量：`layer`：当前 LVGL 绘制图层指针；绘制缓冲所有权由 LVGL 渲染器管理。 */
    lv_layer_t *layer;
    /* 局部变量：`dsc`：当前 LVGL 绘制描述符指针；有效期随对应绘制任务。 */
    lv_draw_image_dsc_t dsc;
    /* 局部变量：`full`：当前绘制对象使用的 LVGL 矩形区域；坐标单位为像素，只在本次绘制/裁剪计算期间有效。 */
    lv_area_t full;

    if (!demo_any_compositor_active() || !s_batch_layer_ready ||
        !s_batch_last_compose_ok || e == NULL) return;
    layer = lv_event_get_layer(e);
    if (layer == NULL) return;

    lv_draw_image_dsc_init(&dsc);
    /* LVGL 9.5 的 DMA2D 评估器会解引用 `dsc.base.layer->color_format`。
     * `lv_draw_image()` 会把该描述符复制进绘制任务，所以这里必须先显式填写绘制基线，不能依赖未初始化字段。 */
    dsc.base.layer = layer;
    dsc.base.obj = s_root;
    dsc.src = &s_batch_layer_dsc;
    dsc.opa = LV_OPA_COVER;
    full.x1 = 0;
    full.y1 = 0;
    full.x2 = (int32_t)LVGL_DEMO_BATCH_LAYER_W - 1;
    full.y2 = (int32_t)LVGL_DEMO_BATCH_LAYER_H - 1;
    lv_draw_image(layer, &dsc, &full);
}

/**
 * @brief 维护阶段-11 批量合成器的缓存、绑定或同步合成状态。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
static void demo_batch_bind(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    /* 根对象的 DRAW_MAIN 回调在 Demo_Init() 中一次性安装并保持到根对象销毁。
     * 旧实现每次进入/离开 Stress 场景都会 add/remove，同一个持久 root 的 lv_event_list 因而反复
     * realloc/shrink event array。2026-08-30 实板长稳的 faulting Thumb 序列与 LVGL 9.5
     * `lv_event_send(): dsc = *event_array_at(list, i); if(dsc->cb == NULL)` 高度吻合；在没有同固件
     * .axf/.map 前不能把它宣布为唯一根因，但这个 callback 本身已经有 disabled fast-return，
     * 因此完全没有必要让生产长稳承担动态 event-list churn。这里只切换真正的合成 owner。 */
    LVGL_Port_SetAnimationPostCallback(on ? demo_batch_compose_after_anim : NULL);
    if (on && !s_batch_draw_event_installed) {
        /* 安装失败属于初始化/内存异常；调用者后续合同检查会回退，不能在这里尝试运行期重建 event array。 */
        s_batch_last_compose_ok = 0U;
    }
    if (!on) s_batch_last_compose_ok = 0U;
}

/** 生产环境压力专用路径的销毁入口；这里只释放产品路径资源/绑定，刻意不修改基准测试已保存或正在使用的策略。 */
static void demo_release_stress_disable(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 即使状态位因异常路径没有同步更新，也必须先无条件撤销跨帧 callback/Direct owner；
     * 只有旧场景明确处于 optimized 状态时才借用 tile 对象指针恢复可见性，避免在状态不可信时解引用潜在 stale object。 */
    uint8_t restore_tiles = s_release_stats.stress_optimized;

    (void)LVGL_Port_SetDirectRgb565Batch(0U, NULL, NULL, 0U);
    demo_batch_bind(0U);

    /* 如果生产环境专用路径在设置/构建中途失败，必须降级回“可见的独立图像对象”，不能在直接合成器已关闭后仍把已创建图块留在 hidden 状态。
     * 正常场景退出时这些对象本来马上就会被清理，因此统一执行恢复循环没有副作用，却能保证失败/正常销毁共用一套安全出口。 */
    if (restore_tiles) {
        for (i = 0U; i < LVGL_DEMO_BATCH_TILE_COUNT; ++i) {
            if (s_batch_tile_state[i].obj != NULL)
                lv_obj_remove_flag(s_batch_tile_state[i].obj, LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_batch_last_compose_ok = 0U;
    s_release_fallback_pending = 0U;
    s_release_stats.stress_optimized = 0U;
    s_release_stats.direct_ready = 0U;
}

/**
 * @brief 为发布版压力场景准备已经验证的专项资源与对象绑定。
 * @param scene 准备启用发布级专项优化的演示场景编号。
 * @return 1 表示无需专项资源或准备成功；0 表示缓存/图层等资源准备失败并已记录回退。
 * @details 该函数只允许在旧普通演示对象树已经彻底销毁后进入，避免新旧对象树同时持有专项资源。
 */
static uint8_t demo_release_stress_prepare(uint8_t scene)
{
    if (s_benchmark_mode) return 1U;

    if (!s_release_stats.enabled || scene != LVGL_DEMO_SCENE_STRESS_MIXER) return 1U;

    if (s_release_stats.stress_optimized) return 1U;
    if (!demo_rot_cache_ensure() || !demo_tile_sprite_cache_ensure() || !demo_batch_layer_ensure()) {
        ++s_release_stats.fallbacks;
        return 0U;
    }
    s_release_stats.tile_cache_ready = 1U;
    if (!LVGL_Port_SetDirectRgb565Batch(1U, &s_batch_layer_dsc, s_batch_commands,
                                        LVGL_DEMO_BATCH_TILE_COUNT)) {
        ++s_release_stats.fallbacks;
        return 0U;
    }

    s_release_stats.stress_optimized = 1U;
    demo_batch_bind(1U);
    if (!s_batch_draw_event_installed || !LVGL_Port_IsDirectRgb565BatchEnabled()) {
        ++s_release_stats.fallbacks;
        demo_release_stress_disable();
        return 0U;
    }
    s_release_stats.direct_ready = 1U;
    ++s_release_stats.stress_activations;
    return 1U;
}

/**
 * @brief 从旋转精灵图对象的内部状态/用户数据中解码当前离散缓存索引。
 * @param obj 目标 LVGL 对象；函数不接管对象生命周期。
 * @param color 输出旋转图集的颜色槽编号；成功时范围为 `0..LVGL_DEMO_ROT_COLORS-1`。
 * @param size_idx 离散尺寸缓存下标。
 * @param angle_idx 离散旋转角缓存下标。
 * @return 1 表示对象源描述符属于旋转精灵图图集且成功解码颜色/尺寸/角度槽；0 表示不匹配或参数非法。
 */
static uint8_t demo_rot_sprite_get_state(lv_obj_t *obj, uint8_t *color, uint8_t *size_idx, uint8_t *angle_idx)
{
    /* 局部变量：`src`：当前 `lv_image` 对象绑定的图像源描述符指针；只读用于判断它是否属于本演示的预渲染图集。 */
    const void *src;
    /* 局部变量：`src_addr`：当前图像源描述符转换后的整数地址，用于与图集描述符数组地址范围比较。 */
    uintptr_t src_addr;
    /* 局部变量：`base_addr`：对应预渲染图集描述符数组的首地址；线性帧号由 `src_addr-base_addr` 解码。 */
    uintptr_t base_addr;
    /* 局部变量：`span`：整个图集描述符数组占用的字节跨度，用于拒绝指向数组之外的 LVGL 图像源。 */
    uintptr_t span;
    /* 局部变量：`offset`：当前描述符相对图集首地址的字节偏移；必须按 `sizeof(lv_image_dsc_t)` 整除后才能转换为帧号。 */
    uintptr_t offset;
    /* 局部变量：`frame`：根据当前图像描述符相对旋转图集基址的偏移解码出的线性帧号，随后拆成颜色/尺寸/角度。 */
    uint32_t frame;
    /* 局部变量：`per_color`：每个颜色槽包含的预渲染帧数，即“尺寸槽数量 × 角度槽数量”。 */
    uint32_t per_color = LVGL_DEMO_ROT_SIZES * LVGL_DEMO_ROT_ANGLES;

    if (obj == NULL || color == NULL || size_idx == NULL || angle_idx == NULL || !s_rot_cache_ready) return 0U;
    src = lv_image_get_src(obj);
    if (src == NULL) return 0U;

    src_addr = (uintptr_t)src;
    base_addr = (uintptr_t)s_rot_cache_dsc;
    span = (uintptr_t)sizeof(lv_image_dsc_t) * (uintptr_t)LVGL_DEMO_ROT_FRAME_COUNT;
    if (src_addr < base_addr || src_addr >= (base_addr + span)) return 0U;
    offset = src_addr - base_addr;
    if ((offset % (uintptr_t)sizeof(lv_image_dsc_t)) != 0U) return 0U;

    frame = (uint32_t)(offset / (uintptr_t)sizeof(lv_image_dsc_t));
    *color = (uint8_t)(frame / per_color);
    frame %= per_color;
    *size_idx = (uint8_t)(frame / LVGL_DEMO_ROT_ANGLES);
    *angle_idx = (uint8_t)(frame % LVGL_DEMO_ROT_ANGLES);
    return 1U;
}

/**
 * @brief 更新旋转精灵图对象的离散缓存索引，并切换到对应预渲染图像。
 * @param obj 目标 LVGL 对象；函数不接管对象生命周期。
 * @param color 输出旋转图集的颜色槽编号；成功时范围为 `0..LVGL_DEMO_ROT_COLORS-1`。
 * @param size_idx 离散尺寸缓存下标。
 * @param angle_idx 离散旋转角缓存下标。
 */
static void demo_rot_sprite_set_state(lv_obj_t *obj, uint8_t color, uint8_t size_idx, uint8_t angle_idx)
{
    /* 局部变量：`frame`：颜色槽、尺寸桶、角度桶合成的旋转图集线性帧号；直接索引预渲染图像描述符。 */
    uint32_t frame;

    if (obj == NULL || !s_rot_cache_ready || color >= LVGL_DEMO_ROT_COLORS ||
        size_idx >= LVGL_DEMO_ROT_SIZES || angle_idx >= LVGL_DEMO_ROT_ANGLES) return;
    frame = demo_rot_frame_index(color, size_idx, angle_idx);
    lv_image_set_src(obj, &s_rot_cache_dsc[frame]);
}

/**
 * @brief 把场景颜色索引映射到旋转精灵图缓存的有限调色槽。
 * @param color_index 演示场景使用的全局颜色索引；函数只取低 3 位并映射到旋转图集的有限颜色槽。
 * @param slot 输出样式槽下标。
 * @return 1 表示给定 palette 索引属于旋转缓存支持的颜色集合并写出槽号；0 表示该颜色未缓存。
 */
static uint8_t demo_rot_color_slot(uint32_t color_index, uint8_t *slot)
{
    /* 局部变量：`palette_index`：演示全局调色板的低 3 位颜色编号（0..7）；随后在有限的旋转缓存颜色表中查找对应槽位。 */
    uint8_t palette_index = (uint8_t)(color_index & 7U);
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint8_t i;

    if (slot == NULL) return 0U;
    for (i = 0U; i < LVGL_DEMO_ROT_COLORS; ++i) {
        if (s_rot_palette_index[i] == palette_index) {
            *slot = i;
            return 1U;
        }
    }
    return 0U;
}

/**
 * @brief 创建一个使用预计算旋转图集的 LVGL 图像对象，代替运行时图像变换。
 * @param parent 父 LVGL 对象。
 * @param color_index 演示调色板颜色下标；函数会映射到可缓存的有限旋转颜色槽。
 * @param initial_size 初始逻辑尺寸，随后量化到 5..12 像素离散桶。
 * @return 新建精灵图对象；缓存/对象创建失败时返回 NULL。
 */
static lv_obj_t *demo_rot_sprite(lv_obj_t *parent, uint32_t color_index, int32_t initial_size)
{
    /* 局部变量：`obj`：当前 LVGL 对象指针；本局部变量只借用，不负责释放对象。 */
    lv_obj_t *obj;
    /* 局部变量：`size_idx`：`initial_size` 量化后的旋转精灵图尺寸桶下标；直接决定初始图集图像描述符。 */
    uint8_t size_idx;
    /* 局部变量：`color_slot`：`color_index` 在旋转精灵图缓存支持颜色集合中的槽号；不是原始 RGB 值。 */
    uint8_t color_slot;

    if (!demo_rot_color_slot(color_index, &color_slot) || !demo_rot_cache_ensure()) return NULL;
    obj = lv_image_create(parent);
    if (obj == NULL) return NULL;
    ++s_stats.object_count;
    demo_attach_draw_probe(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    size_idx = demo_rot_size_index(initial_size);
    demo_rot_sprite_set_state(obj, color_slot, size_idx, 12U);
    lv_obj_set_style_image_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_sprite_size(void *var, int32_t value)
{
    /* 局部变量：`obj`：当前 LVGL 对象指针；本局部变量只借用，不负责释放对象。 */
    lv_obj_t *obj = (lv_obj_t *)var;
    /* 局部变量：`color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint8_t color;
    /* 局部变量：`angle_idx`：对象当前旋转图集角度桶下标；调整尺寸时保持该角度不变。 */
    uint8_t angle_idx;
    /* 局部变量：`size_idx`：对象当前精灵图尺寸桶下标；与 `next_size` 比较后仅在跨桶时更新图像源。 */
    uint8_t size_idx;
    /* 局部变量：`style_slot`：当前缓存/双缓冲/队列槽位下标；有效范围由对应固定容量限定。 */
    uint8_t style_slot;
    /* 局部变量：`next_size`：本轮准备提交的新状态/下一状态临时值，只有通过后续校验才会生效。 */
    uint8_t next_size;

    if (obj == NULL) return;
    next_size = demo_rot_size_index(value);
    if (demo_rot_sprite_get_state(obj, &color, &size_idx, &angle_idx)) {
        if (size_idx != next_size) demo_rot_sprite_set_state(obj, color, next_size, angle_idx);
        return;
    }
    if (demo_tile_sprite_get_state(obj, &style_slot, &size_idx)) {
        if (size_idx != next_size) demo_tile_sprite_set_state(obj, style_slot, next_size);
    }
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_sprite_rotation(void *var, int32_t value)
{
    /* 局部变量：`obj`：当前 LVGL 对象指针；本局部变量只借用，不负责释放对象。 */
    lv_obj_t *obj = (lv_obj_t *)var;
    /* 局部变量：`color`：当前绘制/合成使用的颜色或调色板索引，格式由所在绘图函数约定。 */
    uint8_t color;
    /* 局部变量：`size_idx`：旋转精灵图当前尺寸桶下标；旋转动画更新角度时必须保持尺寸桶不变。 */
    uint8_t size_idx;
    /* 局部变量：`angle_idx`：旋转精灵图当前角度桶下标；与 `next_angle` 相同则无需重新绑定图集图像。 */
    uint8_t angle_idx;

    if (obj == NULL) return;
    if (!demo_rot_sprite_get_state(obj, &color, &size_idx, &angle_idx)) return;
    {
        /* 局部变量：`next_angle`：本轮准备提交的新状态/下一状态临时值，只有通过后续校验才会生效。 */
        uint8_t next_angle = demo_rot_angle_index(value);
        if (angle_idx == next_angle) return;
        demo_rot_sprite_set_state(obj, color, size_idx, next_angle);
    }
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_sprite_opa(void *var, int32_t value)
{
    /* 局部变量：`obj`：当前 LVGL 对象指针；本局部变量只借用，不负责释放对象。 */
    lv_obj_t *obj = (lv_obj_t *)var;
    /* 局部变量：`state`：当前图块/对象绑定的模块私有状态记录指针；记录对象、透明度及直接合成器所需的稳定用户数据。 */
    LVGL_DemoBatchTileState *state;

    if (obj == NULL) return;
    state = demo_batch_state_from_obj(obj);
    if (state != NULL) state->opa = (uint8_t)value;
    lv_obj_set_style_image_opa(obj, (lv_opa_t)value, 0);
}

/**
 * @brief 创建演示场景共用的基础矩形对象，并应用统一尺寸、背景色和默认样式。
 * @param parent 父 LVGL 对象。
 * @param w 初始宽度，单位像素。
 * @param h 初始高度，单位像素。
 * @param color_index 演示调色板下标。
 * @return 新建对象；LVGL 分配失败时返回 NULL。
 */
static lv_obj_t *demo_obj(lv_obj_t *parent, int32_t w, int32_t h, uint32_t color_index)
{
    /* 局部变量：`obj`：当前 LVGL 对象指针；本局部变量只借用，不负责释放对象。 */
    lv_obj_t *obj = lv_obj_create(parent);
    if (obj == NULL) return NULL;
    ++s_stats.object_count;
    demo_attach_draw_probe(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_bg_color(obj, demo_color(color_index), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

/**
 * @brief 创建演示场景共用的文本标签并应用统一文字样式。
 * @param parent 父 LVGL 对象。
 * @param text 初始 UTF-8 文本；由 LVGL 按其标签 API 语义保存/复制。
 * @return 新建标签对象；创建失败时返回 NULL。
 */
static lv_obj_t *demo_label(lv_obj_t *parent, const char *text)
{
    /* 局部变量：`label`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
    lv_obj_t *label = lv_label_create(parent);
    if (label == NULL) return NULL;
    ++s_stats.object_count;
    demo_attach_draw_probe(label);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(0xEAF2FFUL), 0);
    {
        /* Production 页面优先使用 W25Q64 -> SDRAM 的 AppFonts；Factory 首次缺包时保持 LVGL 默认字体，
         * 首刷后正式固件会在 Demo_Init 前已经准备好 UI14。 */
        const lv_font_t *ui_font = AppFonts_Get(APP_FONT_UI_14);
        if (ui_font != NULL) lv_obj_set_style_text_font(label, ui_font, 0);
    }
    return label;
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_opa(void *var, int32_t value)
{
    lv_obj_set_style_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_bg_opa(void *var, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_noop_invalidate(void *var, int32_t value)
{
    (void)value;
    /* 消融测试仍保留动画回调和无效区域更新压力，只去掉目标视觉特性本身。
     * 这样无旋转/无文字的差值更接近“绘制该特性”的成本，而不是少跑一条动画。 */
    if (var != NULL) lv_obj_invalidate((lv_obj_t *)var);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_square_size(void *var, int32_t value)
{
    lv_obj_set_size((lv_obj_t *)var, value, value);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_height(void *var, int32_t value)
{
    lv_obj_set_height((lv_obj_t *)var, value);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_width(void *var, int32_t value)
{
    lv_obj_set_width((lv_obj_t *)var, value);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_rotation(void *var, int32_t value)
{
    /* LVGL 变换旋转单位为 0.1 度；该负载会增加软件绘制/临时图层压力。 */
    lv_obj_set_style_transform_rotation((lv_obj_t *)var, value, 0);
}

/**
 * @brief LVGL 动画执行回调：把插值值应用到目标对象属性，并保持当前场景的预定视觉语义。
 * @param started 输出/输入 DWT 起始周期快照，用于配对性能分析器计时。
 * @return 1 表示当前处于有效动画性能分析器窗口并已写入 DWT 起始周期；0 表示本次回调不需要计时。
 */
static uint8_t demo_anim_profile_begin(uint32_t *started)
{
    if (started == NULL || !LVGL_Port_IsInsideAnimationTimerProfile()) return 0U;
    *started = DWT->CYCCNT;
    return 1U;
}

/**
 * @brief 结束一次动画执行/路径性能采样，并把本次 DWT 周期差累加到指定统计槽。
 * @param active `demo_anim_profile_begin()` 的返回值；1 表示本次确实开启了计时，0 表示当前不在性能分析窗口。
 * @param started 本次回调开始前保存的 DWT->CYCCNT 快照；仅在 `active=1` 时有效。
 * @param calls 对应回调的累计调用次数指针；成功计时时自增 1，不负责清零。
 * @param cycles 对应回调的累计 DWT 周期数指针；以 32 位无符号差值支持 CYCCNT 自然回绕。
 */
static void demo_anim_profile_end(uint8_t active, uint32_t started,
                                  uint32_t *calls, uint64_t *cycles)
{
    if (!active || calls == NULL || cycles == NULL) return;
    ++(*calls);
    *cycles += (uint64_t)(uint32_t)(DWT->CYCCNT - started);
}

/**
 * @brief 阶段-8 残余开销性能分析包装器：执行实时图块尺寸动画，并单独统计其执行回调周期。
 * @details 只有明确启用残余开销 profiler 时才替换原回调；普通阶段-4基准测试继续使用原始回调，
 *          因而历史 10.0~10.1 FPS 基线不会被性能分析包装器本身污染。
 * @param var 目标图块的 `lv_obj_t *`，所有权仍属于演示对象树；本函数只借用并修改尺寸。
 * @param value 当前动画插值得到的目标边长，单位像素，随后原样交给 `demo_anim_square_size()`。
 */
static void demo_anim_prof_tile_size_live(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    demo_anim_square_size(var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.tile_size_live_calls,
                          &s_anim_profile.tile_size_live_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_tile_size_sprite(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    demo_anim_sprite_size(var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.tile_size_sprite_calls,
                          &s_anim_profile.tile_size_sprite_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_tile_opa_live(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    demo_anim_opa(var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.tile_opa_live_calls,
                          &s_anim_profile.tile_opa_live_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_tile_opa_sprite(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    demo_anim_sprite_opa(var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.tile_opa_sprite_calls,
                          &s_anim_profile.tile_opa_sprite_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_tile_x(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    lv_obj_set_x((lv_obj_t *)var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.tile_x_calls,
                          &s_anim_profile.tile_x_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_sprite_rotation(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    demo_anim_sprite_rotation(var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.sprite_rotation_calls,
                          &s_anim_profile.sprite_rotation_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_label_x(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    lv_obj_set_x((lv_obj_t *)var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.label_x_calls,
                          &s_anim_profile.label_x_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param var LVGL 动画执行回调传入的目标对象/状态指针。
 * @param value 当前动画插值后的整数值。
 */
static void demo_anim_prof_label_opa(void *var, int32_t value)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    demo_anim_opa(var, value);
    demo_anim_profile_end(active, started, &s_anim_profile.label_opa_calls,
                          &s_anim_profile.label_opa_cycles);
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param a 当前 LVGL 动画实例；回调只读取或更新该动画的运行期字段，不取得动画对象所有权。
 * @return 对应 LVGL 原生路径评估器计算出的当前动画插值值；本包装器只增加统计，不修改结果。
 */
static int32_t demo_anim_prof_path_ease(const lv_anim_t *a)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`value`：底层 LVGL 路径评估器计算出的插值结果；统计完成后原样返回给动画引擎。 */
    int32_t value;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    value = lv_anim_path_ease_in_out(a);
    demo_anim_profile_end(active, started, &s_anim_profile.path_ease_calls,
                          &s_anim_profile.path_ease_cycles);
    return value;
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param a 当前 LVGL 动画实例；回调只读取或更新该动画的运行期字段，不取得动画对象所有权。
 * @return 对应 LVGL 原生路径评估器计算出的当前动画插值值；本包装器只增加统计，不修改结果。
 */
static int32_t demo_anim_prof_path_bounce(const lv_anim_t *a)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`value`：底层 LVGL 路径评估器计算出的插值结果；统计完成后原样返回给动画引擎。 */
    int32_t value;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    value = lv_anim_path_bounce(a);
    demo_anim_profile_end(active, started, &s_anim_profile.path_bounce_calls,
                          &s_anim_profile.path_bounce_cycles);
    return value;
}

/**
 * @brief 执行对应动画/路径回调，并同时记录该回调的 DWT 调用次数与周期。
 * @param a 当前 LVGL 动画实例；回调只读取或更新该动画的运行期字段，不取得动画对象所有权。
 * @return 对应 LVGL 原生路径评估器计算出的当前动画插值值；本包装器只增加统计，不修改结果。
 */
static int32_t demo_anim_prof_path_linear(const lv_anim_t *a)
{
    /* 局部变量：`started`：时间/性能统计起点或周期量；通常保存 DWT CYCCNT 快照，后续只用无符号差值计算当前操作耗时，不跨调用保存。 */
    uint32_t started = 0U;
    /* 局部变量：`value`：底层 LVGL 路径评估器计算出的插值结果；统计完成后原样返回给动画引擎。 */
    int32_t value;
    /* 局部变量：`active`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t active = demo_anim_profile_begin(&started);
    value = lv_anim_path_linear(a);
    demo_anim_profile_end(active, started, &s_anim_profile.path_linear_calls,
                          &s_anim_profile.path_linear_cycles);
    return value;
}


/**
 * @brief 阶段-18：在固定压力动画合同下，以“已证明不存在冲突”的方式启动真实动画。
 * @details LVGL 9.5 的 `lv_anim_start()` 只要 `early_apply` 为真，就会先执行一次 O(N) 的 `remove_concurrent_anims()` 扫描。
 *          对刚刚完整重建的压力树，这个扫描可以严格证明为冗余：旧 363 条动画已在对象销毁前批量删除；
 *          新树中每个对象对同一个执行回调最多只创建一条动画，因此不可能已有相同 `var+exec_cb` 冲突项。
 *
 *          为了完全保留 LVGL 内存分配器/列表所有权，本辅助函数仍调用公开 `lv_anim_start()`，只是临时关闭 `early_apply`，跳过冗余冲突扫描。
 *          拿到真实 `lv_anim_t` 后，再恢复与原生完全一致的 early-apply 状态，使用 LVGL 公开 resolver 解析四个时间字段，
 *          并执行同样的一次初始路径+执行。固定压力合同保证 get/启动/custom/生命周期回调都为 NULL；
 *          LVGL 的路径 mapping 仍负责把负延迟的 `act_time` 钳位到起始值，因此动画可见语义不变。
 * @param a 待启动或验证的真实 `lv_anim_t` 对象。
 */
static lv_anim_t *demo_fast_churn_anim_start(lv_anim_t *a)
{
    /* 局部变量：`running`：`lv_anim_start()` 返回的、已经进入 LVGL 动画链表的真实动画对象；只用于恢复 early-apply 等字段并执行一次等价初始值计算。 */
    lv_anim_t *running;

    if (a == NULL || a->var == NULL || a->exec_cb == NULL || a->custom_exec_cb != NULL ||
        a->start_cb != NULL || a->completed_cb != NULL || a->deleted_cb != NULL ||
        a->get_value_cb != NULL || a->repeat_cnt != LV_ANIM_REPEAT_INFINITE ||
        a->duration == 0U || a->reverse_duration == 0U || a->repeat_delay != 0U ||
        a->reverse_delay != 0U || a->is_paused || !a->early_apply || a->path_cb == NULL) {
        ++s_fast_churn_stats.fallbacks;
        return lv_anim_start(a);
    }

    lv_anim_set_early_apply(a, false);
    running = lv_anim_start(a);
    lv_anim_set_early_apply(a, true);
    if (running == NULL) return NULL;

    /* `resolve_time()` 本身是 LVGL 私有函数，但其四项解析最终都使用公开 resolver。这里按相同步骤重复解析，
     * 即使未来压力持续时间改用 `lv_anim_speed()` 表达，也仍能保持原生 early-apply 的时间语义。 */
    running->duration = (int32_t)lv_anim_resolve_speed((uint32_t)running->duration,
                                                       running->start_value, running->end_value);
    running->reverse_duration = lv_anim_resolve_speed(running->reverse_duration,
                                                       running->start_value, running->end_value);
    running->reverse_delay = lv_anim_resolve_speed(running->reverse_delay,
                                                    running->start_value, running->end_value);
    running->repeat_delay = lv_anim_resolve_speed(running->repeat_delay,
                                                   running->start_value, running->end_value);
    running->early_apply = 1U;
    running->current_value = running->path_cb(running);
    running->exec_cb(running->var, running->current_value);
    ++s_fast_churn_stats.scanless_anim_starts;
    return running;
}

/**
 * @brief 按统一时序模板创建并启动一条 LVGL 动画，减少各场景重复样板代码。
 * @param obj 目标 LVGL 对象；函数不接管对象生命周期。
 * @param exec_cb 动画每次插值后执行的属性更新回调；由 LVGL 定时器在动画运行期调用。
 * @param start 动画起始整数值；单位由 `exec_cb` 对应的属性定义。
 * @param end 动画结束整数值；单位由 `exec_cb` 对应的属性定义。
 * @param duration 单程动画持续时间，单位毫秒。
 * @param delay 动画首次启动前的延迟时间，单位毫秒。
 * @param path_cb LVGL 动画路径函数，用于把线性时间映射成实际插值曲线；不得为无效函数指针。
 */
static void demo_start_anim(lv_obj_t *obj, lv_anim_exec_xcb_t exec_cb,
                            int32_t start, int32_t end, uint32_t duration,
                            uint32_t delay, lv_anim_path_cb_t path_cb)
{
    /* 局部变量：`a`：即将交给 `lv_anim_start()` 的完整动画描述结构；在栈上配置，LVGL 启动时复制其内容。 */
    lv_anim_t a;

    if (obj == NULL || exec_cb == NULL) return;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, exec_cb);
    lv_anim_set_values(&a, start, end);
    lv_anim_set_duration(&a, duration);
    lv_anim_set_delay(&a, delay);
    lv_anim_set_reverse_duration(&a, duration);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    if (path_cb != NULL) {
        if (s_benchmark_mode && s_scene == LVGL_DEMO_SCENE_STRESS_MIXER && LVGL_Port_IsResidualProfiling()) {
            if (path_cb == lv_anim_path_ease_in_out) path_cb = demo_anim_prof_path_ease;
            else if (path_cb == lv_anim_path_bounce) path_cb = demo_anim_prof_path_bounce;
            else if (path_cb == lv_anim_path_linear) path_cb = demo_anim_prof_path_linear;
        }
        lv_anim_set_path_cb(&a, path_cb);
    }

    /* `lv_anim_start()` 需要从 LVGL 内存分配器分配动画描述符。只有真正创建成功才计数，
     * 否则基准测试会把内存压力下的分配失败误报成“363/363 动画完整”。 */
    if ((s_fast_churn_scanless_start_safe ? demo_fast_churn_anim_start(&a) : lv_anim_start(&a)) != NULL)
        ++s_stats.animation_count;
}

/**
 * @brief 创建当前演示场景共用的标题/副标题区域。
 * @param subtitle 页面副标题 UTF-8 字符串；函数只在创建标签时读取，不保存可写所有权。
 */
static void demo_header(const char *subtitle)
{
    /* 局部变量：`title`：当前演示场景顶部主标题标签对象；由当前屏幕/根对象对象树拥有，场景清理时随树销毁。 */
    lv_obj_t *title;
    /* 局部变量：`sub`：当前演示场景顶部副标题标签对象；由当前屏幕/根对象对象树拥有，本函数只设置样式和位置。 */
    lv_obj_t *sub;

    title = demo_label(s_root, s_scene_names[s_scene]);
    if (title != NULL) {
        lv_obj_set_pos(title, 6, 3);
        lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFFUL), 0);
        if (s_benchmark_mode && demo_profile_no_text()) lv_obj_set_style_text_opa(title, LV_OPA_TRANSP, 0);
    }

    sub = demo_label(s_root, subtitle);
    if (sub != NULL) {
        lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_color(sub, lv_color_hex(0x7DD3FCUL), 0);
        if (s_benchmark_mode && demo_profile_no_text()) lv_obj_set_style_text_opa(sub, LV_OPA_TRANSP, 0);
        lv_obj_align(sub, LV_ALIGN_TOP_RIGHT, -6, 3);
    }
}

/**
 * @brief 创建 `particles` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_particles(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`y0`：当前演示场景可动画内容区的顶部 Y 坐标，位于固定页眉下方，单位像素。 */
    int32_t y0 = LVGL_DEMO_HEADER_H + 4;
    /* 局部变量：`span_y`：粒子可活动内容区从 `y0` 到底部安全边距之间的垂直跨度，单位像素。 */
    int32_t span_y = height - y0 - 12;

    demo_header("64 moving axes");
    for (i = 0U; i < 32U; ++i) {
        /* 局部变量：`size`：当前预渲染图块的主体逻辑尺寸，单位像素。 */
        int32_t size = 5 + (int32_t)(i & 3U) * 2;
        /* 局部变量：`p`：本轮粒子场景创建的一个 LVGL 小圆点对象；创建成功后由 `s_root` 对象树拥有，并绑定本对象自己的动画。 */
        lv_obj_t *p = demo_obj(s_root, size, size, i);
        if (p == NULL) continue;
        lv_obj_set_style_radius(p, LV_RADIUS_CIRCLE, 0);
        if ((i & 3U) == 0U) {
            lv_obj_set_style_shadow_width(p, 7, 0);
            lv_obj_set_style_shadow_opa(p, (lv_opa_t)120, 0);
            lv_obj_set_style_shadow_color(p, demo_color(i), 0);
        }
        demo_start_anim(p, (lv_anim_exec_xcb_t)lv_obj_set_x,
                        4, width - size - 4, 700U + (i % 9U) * 170U,
                        (i % 7U) * 31U, lv_anim_path_ease_in_out);
        demo_start_anim(p, (lv_anim_exec_xcb_t)lv_obj_set_y,
                        y0, y0 + span_y - size, 900U + (i % 11U) * 150U,
                        (i % 5U) * 47U, (i & 1U) ? lv_anim_path_linear : lv_anim_path_ease_in_out);
    }
}

/**
 * @brief 创建 `equalizer` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_equalizer(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`content_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    int32_t content_h = height - LVGL_DEMO_HEADER_H - 18;
    /* 局部变量：`bar_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
    int32_t bar_w = (width - 18) / 24;

    if (bar_w < 4) bar_w = 4;
    demo_header("24 height anims");
    for (i = 0U; i < 24U; ++i) {
        /* 局部变量：`max_h`：本轮计算得到的最大值/上界临时量，用于归一化或门限比较。 */
        int32_t max_h = 30 + (int32_t)((i * 23U) % (uint32_t)(content_h - 28));
        /* 局部变量：`bar`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *bar = demo_obj(s_root, bar_w - 2, 8, i);
        if (bar == NULL) continue;
        lv_obj_align(bar, LV_ALIGN_BOTTOM_LEFT, 9 + (int32_t)i * bar_w, -8);
        lv_obj_set_style_radius(bar, 3, 0);
        lv_obj_set_style_shadow_width(bar, (i & 1U) ? 4 : 0, 0);
        lv_obj_set_style_shadow_opa(bar, (lv_opa_t)90, 0);
        demo_start_anim(bar, demo_anim_height, 8, max_h,
                        240U + (i % 8U) * 85U, (i % 6U) * 27U,
                        (i & 1U) ? lv_anim_path_bounce : lv_anim_path_ease_in_out);
    }
}

/**
 * @brief 创建 `cards` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_cards(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`card_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
    int32_t card_w = (width - 30) / 3;
    /* 局部变量：`card_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    int32_t card_h = (height - LVGL_DEMO_HEADER_H - 34) / 4;

    demo_header("slide + fade + shadow");
    for (i = 0U; i < 12U; ++i) {
        /* 局部变量：`col`：当前二维缓冲区的列下标；仅用于本次循环寻址。 */
        int32_t col = (int32_t)(i % 3U);
        /* 局部变量：`row`：当前二维缓冲区的行下标；仅用于本次循环寻址。 */
        int32_t row = (int32_t)(i / 3U);
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x = 8 + col * (card_w + 7);
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = LVGL_DEMO_HEADER_H + 6 + row * (card_h + 4);
        /* 局部变量：`card`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *card = demo_obj(s_root, card_w, card_h, i + 2U);
        /* 局部变量：`tag`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *tag;
        if (card == NULL) continue;
        lv_obj_set_pos(card, x, y);
        lv_obj_set_style_radius(card, 9, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(0xE2E8F0UL), 0);
        lv_obj_set_style_shadow_width(card, 9, 0);
        lv_obj_set_style_shadow_opa(card, (lv_opa_t)100, 0);
        tag = demo_label(card, "UI");
        if (tag != NULL) lv_obj_center(tag);
        demo_start_anim(card, (lv_anim_exec_xcb_t)lv_obj_set_x,
                        x - 7, x + 7, 430U + (i % 5U) * 120U,
                        (i % 4U) * 50U, lv_anim_path_overshoot);
        demo_start_anim(card, demo_anim_opa, 90, 255,
                        520U + (i % 6U) * 110U, (i % 5U) * 37U,
                        lv_anim_path_ease_in_out);
    }
}

/**
 * @brief 创建 `text stream` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_text_stream(void)
{
    static const char *const words[] = {
        "LVGL 9.5", "SPI5 DMA", "CACHED SDRAM", "FULL DBUF",
        "RGB565", "STM32H743", "480 MHz", "ASYNC FLUSH"
    };
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();

    demo_header("text + alpha tiles");
    for (i = 0U; i < 14U; ++i) {
        /* 局部变量：`label`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *label = demo_label(s_root, words[i & 7U]);
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = LVGL_DEMO_HEADER_H + 4 + (int32_t)(i * 17U) % (height - LVGL_DEMO_HEADER_H - 20);
        if (label == NULL) continue;
        lv_obj_set_y(label, y);
        lv_obj_set_style_text_color(label, demo_color(i), 0);
        demo_start_anim(label, (lv_anim_exec_xcb_t)lv_obj_set_x,
                        -80, width + 8, 800U + (i % 7U) * 190U,
                        (i % 5U) * 90U, lv_anim_path_linear);
    }
    for (i = 0U; i < 48U; ++i) {
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x = 4 + (int32_t)((i * 37U) % (uint32_t)(width - 12));
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = LVGL_DEMO_HEADER_H + 4 + (int32_t)((i * 29U) % (uint32_t)(height - LVGL_DEMO_HEADER_H - 12));
        /* 局部变量：`tile`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *tile = demo_obj(s_root, 7, 7, i + 3U);
        if (tile == NULL) continue;
        lv_obj_set_pos(tile, x, y);
        lv_obj_set_style_radius(tile, 2, 0);
        demo_start_anim(tile, demo_anim_opa, 30, 210,
                        260U + (i % 9U) * 70U, (i % 7U) * 23U,
                        lv_anim_path_ease_in_out);
    }
}

/**
 * @brief 创建 `bubbles` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_bubbles(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`y0`：当前演示场景可动画内容区的顶部 Y 坐标，位于固定页眉下方，单位像素。 */
    int32_t y0 = LVGL_DEMO_HEADER_H + 4;

    demo_header("size + orbit-like motion");
    for (i = 0U; i < 28U; ++i) {
        /* 局部变量：`base`：当前 bubble 的基础边长，单位像素；按对象下标在 8..16 像素之间循环形成尺寸层次。 */
        int32_t base = 8 + (int32_t)(i % 5U) * 2;
        /* 局部变量：`bubble`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *bubble = demo_obj(s_root, base, base, i + 1U);
        if (bubble == NULL) continue;
        lv_obj_set_style_radius(bubble, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(bubble, (lv_opa_t)(110U + (i % 4U) * 30U), 0);
        lv_obj_set_style_border_width(bubble, 1, 0);
        lv_obj_set_style_border_color(bubble, lv_color_hex(0xFFFFFFUL), 0);
        demo_start_anim(bubble, demo_anim_square_size, base, base + 14,
                        450U + (i % 7U) * 100U, (i % 5U) * 35U,
                        lv_anim_path_ease_in_out);
        demo_start_anim(bubble, (lv_anim_exec_xcb_t)lv_obj_set_x,
                        3, width - 28, 1100U + (i % 10U) * 160U,
                        (i % 8U) * 41U, lv_anim_path_ease_in_out);
        demo_start_anim(bubble, (lv_anim_exec_xcb_t)lv_obj_set_y,
                        y0, height - 30, 1300U + (i % 9U) * 170U,
                        (i % 6U) * 53U, lv_anim_path_linear);
    }
}

/**
 * @brief 创建 `scanlines` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_scanlines(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();

    demo_header("bands + markers");
    for (i = 0U; i < 10U; ++i) {
        /* 局部变量：`band`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *band = demo_obj(s_root, width - 12 - (int32_t)(i % 3U) * 18, 5 + (int32_t)(i & 1U) * 3, i);
        if (band == NULL) continue;
        lv_obj_set_x(band, 6 + (int32_t)(i % 3U) * 9);
        lv_obj_set_style_bg_opa(band, (lv_opa_t)(80U + (i % 4U) * 35U), 0);
        lv_obj_set_style_radius(band, 4, 0);
        demo_start_anim(band, (lv_anim_exec_xcb_t)lv_obj_set_y,
                        LVGL_DEMO_HEADER_H, height - 12,
                        430U + (i % 6U) * 130U, i * 31U,
                        (i & 1U) ? lv_anim_path_linear : lv_anim_path_bounce);
    }
    for (i = 0U; i < 36U; ++i) {
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = LVGL_DEMO_HEADER_H + 8 + (int32_t)((i * 19U) % (uint32_t)(height - LVGL_DEMO_HEADER_H - 20));
        /* 局部变量：`m`：扫描线/彗星类场景中新建的单个运动标记对象；父对象为 `s_root`，当前循环只负责配置和启动动画。 */
        lv_obj_t *m = demo_obj(s_root, 5, 5, i + 4U);
        if (m == NULL) continue;
        lv_obj_set_y(m, y);
        lv_obj_set_style_radius(m, LV_RADIUS_CIRCLE, 0);
        demo_start_anim(m, (lv_anim_exec_xcb_t)lv_obj_set_x,
                        2, width - 7, 320U + (i % 12U) * 85U,
                        (i % 9U) * 17U, lv_anim_path_ease_in_out);
    }
}

/**
 * @brief 创建 `comet rain` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_comet_rain(void)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`y0`：彗星雨场景的初始 Y 坐标，位于固定页眉下方 2 像素处。 */
    int32_t y0 = LVGL_DEMO_HEADER_H + 2;

    demo_header("diagonal trails + glow");
    for (i = 0U; i < 26U; ++i) {
        /* 局部变量：`w`：当前压力场景装饰矩形的宽度，单位像素；按索引在有限的 13..25 像素模式中变化。 */
        int32_t w = 13 + (int32_t)(i % 5U) * 3;
        /* 局部变量：`x0`：当前彗星动画的起始 X 坐标；允许为负值，使彗星可从屏幕左侧外部进入。 */
        int32_t x0 = -w + (int32_t)((i * 41U) % (uint32_t)(width + w));
        /* 局部变量：`x1`：当前彗星 X 动画的结束坐标，相对 `x0` 向右移动一段与对象索引相关的距离。 */
        int32_t x1 = x0 + 18 + (int32_t)(i % 4U) * 7;
        /* 局部变量：`comet`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *comet = demo_obj(s_root, w, 3 + (int32_t)(i & 1U), i + 2U);
        if (comet == NULL) continue;
        lv_obj_set_pos(comet, x0, y0);
        lv_obj_set_style_radius(comet, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(comet, (lv_opa_t)(130U + (i % 4U) * 28U), 0);
        if ((i % 3U) == 0U) {
            lv_obj_set_style_shadow_width(comet, 8, 0);
            lv_obj_set_style_shadow_opa(comet, (lv_opa_t)120, 0);
            lv_obj_set_style_shadow_color(comet, demo_color(i), 0);
        }
        demo_start_anim(comet, (lv_anim_exec_xcb_t)lv_obj_set_y,
                        y0, height - 8, 560U + (i % 9U) * 105U,
                        (i % 7U) * 37U, lv_anim_path_linear);
        demo_start_anim(comet, (lv_anim_exec_xcb_t)lv_obj_set_x,
                        x0, x1, 560U + (i % 9U) * 105U,
                        (i % 7U) * 37U, lv_anim_path_ease_in_out);
        demo_start_anim(comet, demo_anim_opa, 45, 255,
                        310U + (i % 6U) * 80U, (i % 5U) * 29U,
                        lv_anim_path_ease_in_out);
    }
}

/**
 * @brief 创建 `parallax` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_parallax(void)
{
    /* 局部变量：`layer`：当前 LVGL 绘制图层指针；绘制缓冲所有权由 LVGL 渲染器管理。 */
    uint32_t layer;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`content_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    int32_t content_h = height - LVGL_DEMO_HEADER_H - 8;

    demo_header("4 depth lanes / 80+ anims");
    for (layer = 0U; layer < 4U; ++layer) {
        /* 局部变量：`lane_y`：当前视差层轨道的顶部 Y 坐标；4 个层级按内容区高度等距分布，单位像素。 */
        int32_t lane_y = LVGL_DEMO_HEADER_H + 7 + (int32_t)layer * (content_h / 4);
        /* 局部变量：`block_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
        int32_t block_h = 7 + (int32_t)layer * 3;
        for (i = 0U; i < 10U; ++i) {
            /* 局部变量：`block_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
            int32_t block_w = 12 + (int32_t)((i + layer) % 4U) * 5;
            /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
            int32_t x = (int32_t)((i * 29U + layer * 17U) % (uint32_t)width) - block_w;
            /* 局部变量：`travel`：当前视差层的水平运动幅度，单位像素；层级越深/浅使用不同位移量以形成视差感。 */
            int32_t travel = 20 + (int32_t)layer * 13;
            /* 局部变量：`block`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
            lv_obj_t *block = demo_obj(s_root, block_w, block_h, i + layer * 2U);
            if (block == NULL) continue;
            lv_obj_set_pos(block, x, lane_y + (int32_t)(i & 1U) * 4);
            lv_obj_set_style_radius(block, 3 + (int32_t)layer, 0);
            lv_obj_set_style_bg_opa(block, (lv_opa_t)(85U + layer * 42U), 0);
            if (layer >= 2U && (i % 3U) == 0U) {
                lv_obj_set_style_shadow_width(block, 6, 0);
                lv_obj_set_style_shadow_opa(block, (lv_opa_t)90, 0);
                lv_obj_set_style_shadow_color(block, demo_color(i + layer), 0);
            }
            demo_start_anim(block, (lv_anim_exec_xcb_t)lv_obj_set_x,
                            x, x + travel, 520U + (3U - layer) * 310U + (i % 5U) * 75U,
                            (i % 4U) * 43U, lv_anim_path_ease_in_out);
            demo_start_anim(block, demo_anim_width, block_w, block_w + 9 + (int32_t)layer * 3,
                            430U + (i % 6U) * 90U, (i % 5U) * 31U,
                            lv_anim_path_ease_in_out);
        }
    }
}

/**
 * @brief 决定当前压力图块是否使用 SDRAM 预计算旋转帧。
 * @details 普通演示默认走优化路径；普通基准测试必须保留实时变换作为不可作弊基线。
 *          性能分析仅在精灵图-rot 阶段显式打开该路径。
 * @param tile_index 压力图块的逻辑下标。
 */
static uint8_t demo_stress_wants_sprite_rotation(uint32_t tile_index)
{
    if ((tile_index % 4U) != 0U) return 0U;
    if (!s_benchmark_mode) return 1U;
    return demo_profile_sprite_rotation();
}

/**
 * @brief 判断指定压力图块在当前性能分析/生产环境模式下是否应使用预渲染精灵图。
 * @param tile_index 压力图块下标。
 * @return 1 表示该压力图块应走预计算图块精灵图路径；0 表示它属于旋转对象或当前变体要求原生绘制。
 */
static uint8_t demo_stress_wants_tile_sprite(uint32_t tile_index)
{
    /* 局部变量：`enabled`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t enabled = (uint8_t)((s_benchmark_mode && s_benchmark_tile_sprite) || demo_release_direct_active());
    return (uint8_t)(enabled && (tile_index % 4U) != 0U);
}

/**
 * @brief 创建 `stress` 演示场景的完整 LVGL 对象树和动画。
 */
static void demo_scene_stress(void)
{
    /* 局部变量：`row`：当前二维缓冲区的行下标；仅用于本次循环寻址。 */
    uint32_t row;
    /* 局部变量：`col`：当前二维缓冲区的列下标；仅用于本次循环寻址。 */
    uint32_t col;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i = 0U;
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`content_y`：压力网格内容区顶部 Y 坐标，位于固定页眉下方 2 像素处。 */
    int32_t content_y = LVGL_DEMO_HEADER_H + 2;
    /* 局部变量：`content_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    int32_t content_h = height - content_y - 2;
    /* 局部变量：`cell_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
    int32_t cell_w = width / (int32_t)LVGL_DEMO_STRESS_COLS;
    /* 局部变量：`cell_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    int32_t cell_h = content_h / (int32_t)LVGL_DEMO_STRESS_ROWS;
    /* 局部变量：`max_size`：本轮计算得到的最大值/上界临时量，用于归一化或门限比较。 */
    int32_t max_size = ((cell_w < cell_h) ? cell_w : cell_h) - 3;
    /* 局部变量：`anim_prof`：当前残余开销动画性能分析器是否开启；据此选择带计时包装的动画回调或普通回调。 */
    uint8_t anim_prof = LVGL_Port_IsResidualProfiling();

    if (max_size < 8) max_size = 8;
    demo_header(s_draw_probe_enabled ? s_profile_variant_names[s_profile_variant] :
                (s_benchmark_mode ? "128 tiles / 363 anims" :
                 (demo_release_direct_active() ? "128 sprites / Production direct + 363 anims" :
                  "128 tiles / SDRAM sprite rotation")));

    for (row = 0U; row < LVGL_DEMO_STRESS_ROWS; ++row) {
        for (col = 0U; col < LVGL_DEMO_STRESS_COLS; ++col, ++i) {
            /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
            int32_t x = (int32_t)col * cell_w + 2;
            /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
            int32_t y = content_y + (int32_t)row * cell_h + 2;
            /* 局部变量：`min_size`：本轮计算得到的最小值/下界临时量，用于水位或门限比较。 */
            int32_t min_size = 5 + (int32_t)(i & 3U);
            /* 局部变量：`sprite_rot`：当前图块是否使用预计算旋转精灵图的布尔标志。 */
            uint8_t sprite_rot = 0U;
            /* 局部变量：`sprite_style`：当前图块是否使用预计算样式精灵图的布尔标志。 */
            uint8_t sprite_style = 0U;
            /* 局部变量：`sprite_any`：当前图块是否走任一种精灵图快路径的汇总布尔值。 */
            uint8_t sprite_any;
            /* 局部变量：`tile_sprite_required`：根据图块下标和当前性能分析变体判定该图块是否必须使用预计算图块精灵图。 */
            uint8_t tile_sprite_required = demo_stress_wants_tile_sprite(i);
            /* 局部变量：`tile`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
            lv_obj_t *tile = NULL;

            if (demo_stress_wants_sprite_rotation(i)) {
                tile = demo_rot_sprite(s_root, i, min_size);
                if (tile != NULL) sprite_rot = 1U;
            }
            if (tile == NULL && tile_sprite_required) {
                tile = demo_tile_sprite(s_root, i, min_size);
                if (tile != NULL) sprite_style = 1U;
                else continue; /* 阶段-10 不允许静默回退；完整性门禁会直接拒绝/FAIL。 */
            }
            /* 普通演示/历史基准测试的精灵图-rot 建立异常仍可安全回退 live 对象；
             * 阶段-10 样式精灵图则由上面的 required 分支强制完整性。 */
            if (tile == NULL) tile = demo_obj(s_root, min_size, min_size, i);
            if (tile == NULL) continue;
            sprite_any = (uint8_t)(sprite_rot || sprite_style);
            if (sprite_rot) {
                /* 18x18 固定透明画布以覆盖全部预计算角度/尺寸；视觉中心仍落在原 cell 中央。 */
                lv_obj_set_pos(tile, x - 3, y - 3);
            } else if (sprite_style) {
                /* 局部变量：`margin`：把图块主体居中放进预渲染精灵图画布时四周预留的像素边距。 */
                int32_t margin = demo_tile_sprite_margin(i);
                lv_obj_set_pos(tile, x - margin, y - margin);
            } else {
                lv_obj_set_pos(tile, x, y);
                lv_obj_set_style_radius(tile, demo_profile_no_round() ? 0 : (int32_t)(i % 7U), 0);
                lv_obj_set_style_border_width(tile, demo_profile_flat() ? 0 : ((i & 1U) ? 1 : 0), 0);
                lv_obj_set_style_border_color(tile, lv_color_hex(0xF8FAFCUL), 0);
                if (!demo_profile_no_shadow() && (i % 3U) == 0U) {
                    lv_obj_set_style_shadow_width(tile, 7, 0);
                    lv_obj_set_style_shadow_opa(tile, (lv_opa_t)110, 0);
                    lv_obj_set_style_shadow_color(tile, demo_color(i + 2U), 0);
                }
            }
            if (demo_any_compositor_active()) {
                /* 局部变量：`state`：当前图块/对象绑定的模块私有状态记录指针；记录对象、透明度及直接合成器所需的稳定用户数据。 */
                LVGL_DemoBatchTileState *state = &s_batch_tile_state[i];
                state->obj = tile;
                state->opa = LV_OPA_COVER;
                state->reserved[0] = 0U;
                state->reserved[1] = 0U;
                state->reserved[2] = 0U;
                lv_obj_set_user_data(tile, state);
                /* 对象和全部动画继续真实存在并推进；变化仅在绘制表示：刷新不再为 128 个精灵图各创建一个图像任务。 */
                lv_obj_add_flag(tile, LV_OBJ_FLAG_HIDDEN);
            }
            {
                /* 局部变量：`size_cb`：当前图块尺寸动画使用的执行回调；精灵图路径只更新缓存槽，live 路径直接更新对象尺寸。 */
                lv_anim_exec_xcb_t size_cb = sprite_any ? demo_anim_sprite_size : demo_anim_square_size;
                lv_anim_exec_xcb_t opa_cb = sprite_any ? demo_anim_sprite_opa :
                                             (demo_profile_flat() ? demo_anim_bg_opa : demo_anim_opa);
                if (anim_prof) {
                    size_cb = sprite_any ? demo_anim_prof_tile_size_sprite : demo_anim_prof_tile_size_live;
                    opa_cb = sprite_any ? demo_anim_prof_tile_opa_sprite : demo_anim_prof_tile_opa_live;
                }
                demo_start_anim(tile, size_cb, min_size, max_size,
                                180U + (i % 11U) * 31U, (i % 13U) * 9U,
                                (i & 1U) ? lv_anim_path_ease_in_out : lv_anim_path_bounce);
                demo_start_anim(tile, opa_cb, 55, 255,
                                210U + (i % 9U) * 37U, (i % 17U) * 7U,
                                lv_anim_path_ease_in_out);
            }
            if ((i % 3U) == 0U) {
                int32_t base_x = sprite_rot ? (x - 3) :
                                 (sprite_style ? (x - demo_tile_sprite_margin(i)) : x);
                /* 局部变量：`x_cb`：当前图块 X 坐标动画使用的执行回调；性能分析器模式选择带 DWT 计时包装，否则直接调用 LVGL 设置接口。 */
                lv_anim_exec_xcb_t x_cb = anim_prof ? demo_anim_prof_tile_x : (lv_anim_exec_xcb_t)lv_obj_set_x;
                demo_start_anim(tile, x_cb,
                                base_x, base_x + ((col & 1U) ? -5 : 5),
                                260U + (i % 7U) * 53U, (i % 5U) * 11U,
                                lv_anim_path_ease_in_out);
            }
            if ((i % 4U) == 0U) {
                lv_anim_exec_xcb_t rot_cb = demo_profile_no_rotation() ? demo_anim_noop_invalidate :
                                            (sprite_rot ? demo_anim_sprite_rotation : demo_anim_rotation);
                if (anim_prof && sprite_rot && !demo_profile_no_rotation()) rot_cb = demo_anim_prof_sprite_rotation;
                demo_start_anim(tile, rot_cb, -120, 120,
                                330U + (i % 6U) * 61U, (i % 7U) * 13U,
                                lv_anim_path_ease_in_out);
            }
        }
    }

    for (i = 0U; i < LVGL_DEMO_STRESS_LABELS; ++i) {
        /* 局部变量：`label`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *label = demo_label(s_root, (i & 1U) ? "LVGL" : "DMA");
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = content_y + 4 + (int32_t)((i * 23U) % (uint32_t)(content_h - 18));
        if (label == NULL) continue;
        lv_obj_set_y(label, y);
        lv_obj_set_style_text_color(label, demo_color(i + 5U), 0);
        if (demo_profile_no_text()) lv_obj_set_style_text_opa(label, LV_OPA_TRANSP, 0);
        demo_start_anim(label, anim_prof ? demo_anim_prof_label_x : (lv_anim_exec_xcb_t)lv_obj_set_x,
                        -36, width + 2, 390U + (i % 6U) * 95U,
                        (i % 4U) * 31U, lv_anim_path_linear);
        {
            /* 局部变量：`label_opa_cb`：当前不透明度相关值；LVGL 语义通常为 0=透明、255=不透明。 */
            lv_anim_exec_xcb_t label_opa_cb = demo_profile_no_text() ? demo_anim_noop_invalidate : demo_anim_opa;
            if (anim_prof && !demo_profile_no_text()) label_opa_cb = demo_anim_prof_label_opa;
            demo_start_anim(label, label_opa_cb, 70, 255,
                            240U + (i % 5U) * 60U, (i % 3U) * 29U,
                            lv_anim_path_ease_in_out);
        }
    }
}

/**
 * @brief 在所有控件指针仍有效时，逐个解除某个子树所拥有的动画。
 * @details 当演示无法证明自己独占全局动画列表时走这个保守回退。函数只删除动画，不删除控件；
 *          只有确认演示动画全部脱离后才允许执行 `lv_obj_clean()`。这样动画 node 的内存分配器空闲
 *          不会与对象/children-array 的递归销毁交错，避免再次触发 R2 已修复的内存分配器空闲-列表周期重建风险。
 * @param obj 目标 LVGL 对象；函数只借用对象指针，不接管释放权。
 */
static uint8_t demo_delete_tree_animations(lv_obj_t *obj, uint32_t depth)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;
    /* 局部变量：`child_count`：当前对象在递归删除动画前拥有的直接子对象数量；倒序递归以避免删除过程中下标移动。 */
    uint32_t child_count;

    if (obj == NULL) return 1U;
    if (depth > LVGL_DEMO_MAX_TREE_DEPTH) return 0U;

    child_count = lv_obj_get_child_count(obj);
    for (i = 0U; i < child_count; ++i) {
        /* 局部变量：`child`：当前 LVGL 对象/描述符/任务的借用指针；有效期由 LVGL 管理，本函数不取得释放权。 */
        lv_obj_t *child = lv_obj_get_child(obj, (int32_t)i);
        if (child != NULL && !demo_delete_tree_animations(child, depth + 1U)) return 0U;
    }
    (void)lv_anim_delete(obj, NULL);
    return 1U;
}

/**
 * @brief 只读验证旧对象树上是否还残留任何以对象地址为 `var` 的 LVGL 动画。
 * @details 使用 LVGL 9.5 公开 `lv_anim_get(var, NULL)`。该检查只在场景切换时执行，不进入每帧热路径；
 *          它把“已经调用 delete”升级为可验证的后置条件，避免旧对象释放后仍被动画 callback 引用。
 * @param obj 仍然存活的旧对象树节点；必须在 `lv_obj_clean()` 之前调用。
 * @return 1=至少发现一个残留动画；0=当前子树没有动画引用。
 */
static uint8_t demo_tree_has_live_animations(lv_obj_t *obj, uint32_t depth, uint8_t *depth_ok)
{
    uint32_t i;
    uint32_t child_count;

    if (obj == NULL) return 0U;
    if (depth > LVGL_DEMO_MAX_TREE_DEPTH) {
        if (depth_ok != NULL) *depth_ok = 0U;
        return 1U;
    }
    if (lv_anim_get(obj, NULL) != NULL) return 1U;

    child_count = lv_obj_get_child_count(obj);
    for (i = 0U; i < child_count; ++i) {
        lv_obj_t *child = lv_obj_get_child(obj, (int32_t)i);
        if (child != NULL && demo_tree_has_live_animations(child, depth + 1U, depth_ok)) return 1U;
    }
    return 0U;
}

/**
 * @brief 在递归销毁控件之前，先解除当前普通演示场景的全部动画。
 * @return 如果旧树上已确认可以安全进入对象 cleanup 则返回 1；防御性后置条件无法证明时返回 0，
 *         调用者必须保留旧对象树并停止本次切换，绝不能继续 `lv_obj_clean()`。
 *
 * 快速分支只有在 `lv_anim_count_running()` 恰好等于本演示成功创建的无限循环动画数量时才安全，
 * 这等价于证明演示独占当前全局动画列表，于是可用一次公开 `lv_anim_delete_all()` 批量移除。
 * 如果未来其它子系统也持有 LVGL 动画，则自动回退为对象树仍完整时逐控件调 `lv_anim_delete(obj,NULL)`，
 * 只删除演示自己的动画，绝不碰无关所有者。
 * @param next_scene 对象树销毁完成后将切换到的目标场景编号，用于生命周期诊断。
 */
static uint8_t demo_teardown_scene_animations(uint8_t next_scene)
{
    /* 局部变量：`expected`：当前场景按合同应存在的动画数量；用于 teardown 前后核对是否完整解除生命周期关联。 */
    uint32_t expected;
    /* 局部变量：`running_before`：开始解绑场景动画前统计到的实际运行动画数量。 */
    uint32_t running_before;
    /* 局部变量：`running_after`：完成动画脱离后仍残留的运行动画数量；生产环境正常路径应为 0。 */
    uint32_t running_after;
    /* 局部变量：`depth_ok`：对象树递归遍历是否始终处于固定深度上限内；越界即拒绝 cleanup。 */
    uint8_t depth_ok = 1U;
    /* 局部变量：`bulk_detached`：是否已经通过全局动画数量所有权证明完成批量解绑；成功后仍需遍历旧树验证引用/深度。 */
    uint8_t bulk_detached = 0U;

    if (s_root == NULL) return 1U;

    expected = (uint32_t)s_stats.animation_count;
    running_before = lv_anim_count_running();
    s_stats.scene_teardown_last_expected_anims = (uint16_t)((expected > 0xFFFFU) ? 0xFFFFU : expected);
    s_stats.scene_teardown_last_running_anims = (uint16_t)((running_before > 0xFFFFU) ? 0xFFFFU : running_before);
    s_stats.scene_teardown_last_from = s_scene;
    s_stats.scene_teardown_last_to = next_scene;

    if (expected != 0U && running_before == expected) {
        lv_anim_delete_all();
        running_after = lv_anim_count_running();
        s_stats.scene_teardown_last_remaining_anims =
            (uint16_t)((running_after > 0xFFFFU) ? 0xFFFFU : running_after);
        if (running_after == 0U) {
            ++s_stats.scene_teardown_bulk_anim_deletes;
            bulk_detached = 1U;
        } else {
            /* 如果 bulk 删除后置条件失败，说明 LVGL 生命周期出现了未预期变化；此时绝不能继续假设自己独占动画所有权。 */
            ++s_stats.scene_teardown_fallbacks;
            return 0U;
        }
    }

    /* 只要不是“确认独占全局动画列表”的 bulk 快速分支，都按对象树所有权做一次保守解绑。
     * 即使统计值 expected 因未来构建失败变成 0，只要旧树实际还挂着动画，也不能因为统计漂移跳过 teardown。 */
    if (!bulk_detached && (expected != 0U || running_before != 0U)) {
        if (!demo_delete_tree_animations(s_root, 0U)) {
            ++s_stats.scene_teardown_tree_depth_failures;
            ++s_stats.scene_teardown_verify_failures;
            ++s_stats.scene_teardown_fallbacks;
            return 0U;
        }
        ++s_stats.scene_teardown_tree_anim_deletes;
        ++s_stats.scene_teardown_fallbacks;
    }

    if (demo_tree_has_live_animations(s_root, 0U, &depth_ok)) {
        if (!depth_ok) ++s_stats.scene_teardown_tree_depth_failures;
        ++s_stats.scene_teardown_verify_failures;
        ++s_stats.scene_teardown_fallbacks;
        return 0U;
    }

    running_after = lv_anim_count_running();
    s_stats.scene_teardown_last_remaining_anims =
        (uint16_t)((running_after > 0xFFFFU) ? 0xFFFFU : running_after);
    /* `running_after` 只有在其它无关子系统确实仍拥有动画时才允许非零；演示自身动画必须已经全部解除。 */
    return 1U;
}

/**
 * @brief 按场景编号销毁旧场景状态并构建新的演示对象树。
 * @param scene 目标演示场景编号。
 */
static uint8_t demo_build_scene(uint8_t scene)
{
    /* 局部变量：`fast_disp`：压力场景构建期间临时取得的默认 LVGL 显示，用于在批量对象/动画建立阶段控制刷新与无效区域更新策略。 */
    lv_display_t *fast_disp = NULL;
    /* 局部变量：`fast_invalidation_batch`：本次场景构建是否满足并启用动画无效区域更新批处理的布尔标志。 */
    uint8_t fast_invalidation_batch = 0U;
    /* 局部变量：`fast_phase_started`：构建压力场景快速-周期重建阶段前的 DWT CYCCNT 快照，用于单独统计该阶段创建成本。 */
    uint32_t fast_phase_started = 0U;
    /* 局部变量：`fast_phase_cycles`：DWT 周期计数相关中间值；按无符号差值处理 CYCCNT 自然回绕。 */
    uint32_t fast_phase_cycles;
    /* 局部变量：`animations_detached`：旧对象树的动画生命周期是否已通过快速合同或安全 teardown 证明完全解除。 */
    uint8_t animations_detached = 0U;
    /* 局部变量：`old_scene`：本次切换前仍存活的旧场景编号；R9-LVHEAP-DIAG1 用它编码 CTX0。 */
    uint8_t old_scene;

    if (s_root == NULL || scene >= LVGL_DEMO_SCENE_COUNT) return 0U;
    old_scene = s_scene;

    /* 在碰旧树 owner/animation 之前先证明入口 heap 仍完整。若这里已经 FAIL，说明前一场景运行期已经造成损坏。 */
    demo_heap_diag_check(old_scene, scene, LVGL_DEMO_HEAP_PHASE_ENTRY);

    /* 普通 Production 场景先停止压力专属 owner/Ultra，再处理旧树动画；benchmark 不能关闭测试策略，
     * 但同样绝不能跳过旧对象树的 animation teardown。此前 benchmark/profile 重建在这里绕过 teardown，
     * 可能让 `lv_obj_clean()` 释放仍被动画 var 引用的对象，是长期 allocator 破坏的一条确定性生命周期漏洞。 */
    if (!s_benchmark_mode) {
        demo_release_stress_disable();
        LVGL_Port_SetUltraAnimationEngine(0U, 0U);
    }

    demo_heap_diag_mark(old_scene, scene, LVGL_DEMO_HEAP_PHASE_ANIM_TEARDOWN);

    if (s_fast_churn_rebuild_active) {
        s_fast_churn_scanless_start_safe = 0U;
        /* 阶段-18 快速周期重建的适用范围刻意很窄：只有已经验证的完整压力->压力重建才允许批量删除全局动画列表。
         * 合同不匹配或 bulk 后置条件失败时必须回到安全的逐树 teardown；不能只记 fallback 后仍继续 clean。 */
        if (s_benchmark_mode && s_scene == LVGL_DEMO_SCENE_STRESS_MIXER &&
            scene == LVGL_DEMO_SCENE_STRESS_MIXER &&
            s_stats.animation_count == LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS &&
            lv_anim_count_running() == LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS &&
            LVGL_Port_IsUltraAnimationContractValid()) {
            fast_phase_started = DWT->CYCCNT;
            lv_anim_delete_all();
            fast_phase_cycles = DWT->CYCCNT - fast_phase_started;
            s_fast_churn_stats.bulk_delete_cycles_total += (uint64_t)fast_phase_cycles;
            if (fast_phase_cycles > s_fast_churn_stats.bulk_delete_cycles_max)
                s_fast_churn_stats.bulk_delete_cycles_max = fast_phase_cycles;
            if (lv_anim_count_running() == 0U) {
                s_fast_churn_scanless_start_safe = 1U;
                animations_detached = 1U;
                ++s_fast_churn_stats.bulk_anim_delete_calls;
            } else {
                ++s_fast_churn_stats.fallbacks;
            }
        } else {
            ++s_fast_churn_stats.fallbacks;
        }
    }

    /* 所有非快速路径，以及快速合同失败后的 fallback，都必须在对象仍存活时解除并验证动画引用。
     * 一旦后置条件不能证明安全，宁可冻结旧树并停止自动轮播，也绝不释放可能仍被 callback 引用的对象。 */
    if (!animations_detached) {
        if (!demo_teardown_scene_animations(scene)) {
            ++s_stats.scene_teardown_blocked_cleanups;
            s_auto_scene_enabled = 0U;
            s_stats.auto_scene = 0U;
            return 0U;
        }
        animations_detached = 1U;
    }

    /* teardown 后立即深检；若这里第一次失败，根因集中在 animation delete/verify 生命周期阶段。 */
    demo_heap_diag_check(old_scene, scene, LVGL_DEMO_HEAP_PHASE_ANIM_TEARDOWN);

    if (s_fast_churn_rebuild_active) {
        fast_disp = lv_obj_get_display(s_root);
        if (fast_disp != NULL &&
            lv_display_get_render_mode(fast_disp) == LV_DISPLAY_RENDER_MODE_FULL &&
            lv_display_is_invalidation_enabled(fast_disp)) {
            lv_display_enable_invalidation(fast_disp, false);
            fast_invalidation_batch = 1U;
            ++s_fast_churn_stats.invalidation_batches;
        } else {
            ++s_fast_churn_stats.fallbacks;
        }
    }

    demo_heap_diag_mark(old_scene, scene, LVGL_DEMO_HEAP_PHASE_OBJ_CLEAN);
    if (s_fast_churn_rebuild_active) fast_phase_started = DWT->CYCCNT;
    lv_obj_clean(s_root);
    if (s_fast_churn_rebuild_active) {
        fast_phase_cycles = DWT->CYCCNT - fast_phase_started;
        s_fast_churn_stats.obj_clean_cycles_total += (uint64_t)fast_phase_cycles;
        if (fast_phase_cycles > s_fast_churn_stats.obj_clean_cycles_max)
            s_fast_churn_stats.obj_clean_cycles_max = fast_phase_cycles;
    }
    /* clean 返回后的第一件事就是深检，避免随后 memset/scene 状态更新掩盖第一个破坏阶段。 */
    demo_heap_diag_check(old_scene, scene, LVGL_DEMO_HEAP_PHASE_OBJ_CLEAN);
    memset(s_batch_tile_state, 0, sizeof(s_batch_tile_state));
    s_batch_last_compose_ok = 0U;
    s_stats.object_count = 0U;
    s_stats.animation_count = 0U;
    s_scene = scene;
    s_stats.scene = scene;

    /* 必须等上一棵对象树完全销毁后再准备新的压力表示。虽然这个同步函数内部不会运行 LVGL 定时器处理函数，
     * 但这样的顺序能从直接/Ultra 设置合同中彻底排除 stale-tree 所有权，让场景切换的生命周期可以被静态证明。 */
    if (!s_benchmark_mode && !demo_release_stress_prepare(scene)) {
        demo_release_stress_disable();
    }

    demo_heap_diag_mark(old_scene, scene, LVGL_DEMO_HEAP_PHASE_SCENE_BUILD);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0x07111FUL), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);

    if (s_fast_churn_rebuild_active) fast_phase_started = DWT->CYCCNT;
    switch ((LVGL_DemoScene)scene) {
        case LVGL_DEMO_SCENE_PARTICLES:   demo_scene_particles(); break;
        case LVGL_DEMO_SCENE_EQUALIZER:   demo_scene_equalizer(); break;
        case LVGL_DEMO_SCENE_CARDS:       demo_scene_cards(); break;
        case LVGL_DEMO_SCENE_TEXT_STREAM: demo_scene_text_stream(); break;
        case LVGL_DEMO_SCENE_BUBBLES:     demo_scene_bubbles(); break;
        case LVGL_DEMO_SCENE_SCANLINES:   demo_scene_scanlines(); break;
        case LVGL_DEMO_SCENE_COMET_RAIN:   demo_scene_comet_rain(); break;
        case LVGL_DEMO_SCENE_PARALLAX:     demo_scene_parallax(); break;
        case LVGL_DEMO_SCENE_STRESS_MIXER: demo_scene_stress(); break;
        default: break;
    }
    if (s_fast_churn_rebuild_active) {
        fast_phase_cycles = DWT->CYCCNT - fast_phase_started;
        s_fast_churn_stats.scene_build_cycles_total += (uint64_t)fast_phase_cycles;
        if (fast_phase_cycles > s_fast_churn_stats.scene_build_cycles_max)
            s_fast_churn_stats.scene_build_cycles_max = fast_phase_cycles;
    }

    /* scene 对象/style/event/animation 全部建立后深检；成功后才允许进入后续 Ultra/刷新发布逻辑。 */
    demo_heap_diag_check(old_scene, scene, LVGL_DEMO_HEAP_PHASE_SCENE_BUILD);
    if (demo_heap_diag_enabled()) FaultDiag_ClearBreadcrumb();

    s_fast_churn_scanless_start_safe = 0U;

    /* Ultra 在产品路径中只对“精确匹配已验证 363-动画压力合同”的场景启用。
     * 其它场景始终保留原生 LVGL 动画语义，但仍自动享受移植层层所有通用生产环境优化。 */
    if (!s_benchmark_mode && s_release_stats.enabled &&
        scene == LVGL_DEMO_SCENE_STRESS_MIXER && s_release_stats.stress_optimized) {
        if (s_stats.object_count == LVGL_DEMO_STRESS_EXPECTED_OBJECTS &&
            s_stats.animation_count == LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS) {
            LVGL_Port_SetUltraAnimationEngine(1U, LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS);
        } else {
            LVGL_Port_SetUltraAnimationEngine(0U, 0U);
            ++s_release_stats.fallbacks;
            /* 如果未来内存分配器/资源回归导致精确 146-对象/363-动画产品合同无法成立，仍要让已经部分构建的场景可见可用。
             * 此时独立精灵图对象是已经验证过的阶段-10 安全回退，不允许因为专用快速路径失败而留下隐藏/空白界面。 */
            demo_release_stress_disable();
        }
    } else if (!s_benchmark_mode) {
        LVGL_Port_SetUltraAnimationEngine(0U, 0U);
    }

    ++s_stats.scene_switches;
    s_scene_started_ms = HAL_GetTick();
    if (fast_invalidation_batch) {
        lv_display_enable_invalidation(fast_disp, true);
    }
    /* 完整重建结束后只做一次最终整屏无效区域更新，即可保持与 FULL-渲染原生路径完全一致的可见结果。 */
    lv_obj_invalidate(s_root);
    return 1U;
}

/**
 * @brief 演示对外接口：执行 `Init` 对应的场景/状态管理操作。
 * @return 1 表示演示已在生产环境-就绪移植层上成功建立首个场景并可接受页面切换；0 表示初始化条件不足。
 */
uint8_t LVGL_Demo_Init(void)
{
    /* 局部变量：`screen`：当前 LVGL 活动屏幕指针；对象生命周期仍由 LVGL 管理。 */
    lv_obj_t *screen;

    if (s_initialized) return 1U;
    /* 演示是生产环境移植层的消费者。若移植层只建立了核心/显示、但通用生产环境健康状态失败，这属于“半初始化”内部状态；
     * 演示必须拒绝启动，不能让它静默表现成一个看似可用、实际性能/正确性合同未成立的界面。 */
    if (!LVGL_Port_IsProductionReady()) return 0U;

    memset(&s_stats, 0, sizeof(s_stats));
    screen = lv_screen_active();
    if (screen == NULL) return 0U;

    lv_obj_set_style_bg_color(screen, lv_color_hex(0x07111FUL), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(screen, 0, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    s_root = lv_obj_create(screen);
    if (s_root == NULL) return 0U;
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, (int32_t)LCD_GetWidth(), (int32_t)LCD_GetHeight());
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);

    /* 先建立全部内部状态和持久 event observer，最后才发布 initialized。
     * 旧实现过早把 s_initialized 置 1；若 event descriptor 分配失败，会留下“返回失败但后续 Init 直接成功”的半初始化状态。 */
    s_scene = LVGL_DEMO_SCENE_PARTICLES;
    s_scene_before_benchmark = s_scene;
    s_auto_scene_enabled = 1U;
    s_stats.auto_scene = 1U;
    s_profile_variant = LVGL_DEMO_PROFILE_FULL;
    s_draw_probe_enabled = 0U;
    s_benchmark_tile_sprite = 0U;
    s_benchmark_fast_churn = 0U;
    s_fast_churn_rebuild_active = 0U;
    s_fast_churn_scanless_start_safe = 0U;
    memset(&s_fast_churn_stats, 0, sizeof(s_fast_churn_stats));
    memset(&s_release_stats, 0, sizeof(s_release_stats));
    s_cold_fallback_recorded = 0U;
    /* 生产环境是普通演示的默认策略。场景 8 会在合同成立时自动提升到已验证的 128-精灵图直接 + exact-363 Ultra 路径；
     * 其余场景继续在通用生产环境移植层栈上使用原生 LVGL 绘制/动画语义。 */
    s_release_stats.enabled = 1U;
    s_benchmark_batch_compositor = 0U;
    s_benchmark_direct_compositor = 0U;
    s_batch_draw_event_installed = 0U;
    s_batch_last_compose_ok = 0U;
    memset(&s_draw_profile, 0, sizeof(s_draw_profile));
    if (!demo_add_event_checked(s_root, demo_draw_task_event, LV_EVENT_DRAW_TASK_ADDED, NULL)) {
        lv_obj_delete(s_root);
        s_root = NULL;
        return 0U;
    }
    /* 与上面的 draw-task probe 一样只安装一次。回调在非合成场景首行即返回；
     * 保持 event descriptor/array 稳定，避免自动轮播每经过 Stress 场景就对持久 root 做一次 add/remove + realloc。 */
    if (!demo_add_event_checked(s_root, demo_batch_draw_event, LV_EVENT_DRAW_MAIN, NULL)) {
        lv_obj_delete(s_root);
        s_root = NULL;
        return 0U;
    }
    s_batch_draw_event_installed = 1U;
    if (!demo_build_scene(s_scene)) {
        /* 首场景建立失败发生在公开 initialized 之前。此时 root 仍只由本函数拥有；
         * demo_build_scene() 的失败出口位于新场景对象建立前，因此可以安全回收，避免下次 Init 重试泄漏旧 root/event list。 */
        lv_obj_delete(s_root);
        s_root = NULL;
        s_batch_draw_event_installed = 0U;
        return 0U;
    }
    s_initialized = 1U;
    s_stats.initialized = 1U;
    return 1U;
}

uint8_t LVGL_Demo_PrepareColdAssets(void)
{
    BoardAssets_Stats assets;

    if (!s_initialized) return 0U;
    if (s_rot_cache_ready && s_tile_sprite_cache_ready) {
        s_release_stats.cold_assets_prepared = 1U;
        return 1U;
    }

    BoardAssets_GetStats(&assets);
    if (assets.factory_support) {
        BoardAssets_Status provision_status;

        /* 已有 HAS2 包时先做真实 payload CRC 读取；结构有效但某一 atlas 损坏时，factory 构建会直接重建整包。 */
        if (assets.package_ready && demo_rot_cache_load_w25q64() && demo_tile_sprite_cache_load_w25q64()) {
            s_release_stats.cold_assets_prepared = 1U;
            return 1U;
        }

        if (!s_rot_cache_ready && !demo_rot_cache_generate(LVGL_DEMO_COLD_SOURCE_FACTORY)) {
            demo_cold_asset_note_fallback();
            return 0U;
        }
        if (!s_tile_sprite_cache_ready && !demo_tile_sprite_cache_generate(LVGL_DEMO_COLD_SOURCE_FACTORY)) {
            demo_cold_asset_note_fallback();
            return 0U;
        }

        {
            /* Factory 只声明“资源 ID -> 当前 owner 已生成的像素源”，绝不指定 W25Q64 offset。
             * BoardAssets 根据唯一 catalog 自动完成 256B 对齐布局、整包擦除、写入、readback CRC 和 manifest 提交。 */
            const BoardAssets_FactorySource sources[] = {
                BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(LVGL_ROT_ATLAS, s_rot_cache_pixels),
                BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(LVGL_TILE_ATLAS, s_tile_sprite_cache_pixels),
                BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(LVGL_FONT_UI_14, AppFonts_GetFactoryAssetData(BOARD_ASSET_LVGL_FONT_UI_14)),
                BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(LVGL_FONT_UI_18, AppFonts_GetFactoryAssetData(BOARD_ASSET_LVGL_FONT_UI_18)),
                BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(LVGL_FONT_UI_24, AppFonts_GetFactoryAssetData(BOARD_ASSET_LVGL_FONT_UI_24))
            };
            provision_status = BoardAssets_FactoryProvision(sources,
                                                            (uint32_t)(sizeof(sources) / sizeof(sources[0])));
        }
        if (provision_status == BOARD_ASSETS_OK) {
            /* 本次启动像素由当前固件生成并已经被 readback CRC 验证；下次正式构建会直接从 W25Q64 读取。 */
            s_release_stats.rot_cache_source = LVGL_DEMO_COLD_SOURCE_FACTORY;
            s_release_stats.tile_cache_source = LVGL_DEMO_COLD_SOURCE_FACTORY;
            s_release_stats.cold_assets_prepared = 1U;
            return 1U;
        }

        /* 首刷失败不让显示黑屏：已经生成好的 SDRAM atlas 仍可继续运行，但生产门禁必须看到 fallback。 */
        if (s_release_stats.rot_cache_source == LVGL_DEMO_COLD_SOURCE_FACTORY)
            s_release_stats.rot_cache_source = LVGL_DEMO_COLD_SOURCE_GENERATED;
        if (s_release_stats.tile_cache_source == LVGL_DEMO_COLD_SOURCE_FACTORY)
            s_release_stats.tile_cache_source = LVGL_DEMO_COLD_SOURCE_GENERATED;
        demo_cold_asset_note_fallback();
        s_release_stats.cold_assets_prepared = (uint8_t)(s_rot_cache_ready && s_tile_sprite_cache_ready);
        return s_release_stats.cold_assets_prepared;
    }

    /* 正式固件优先冷启动读取 W25Q64；无完整 HAS2 包时仍保留旧 Stage-4/10 本地生成作为安全可见回退。 */
    if (!demo_rot_cache_ensure() || !demo_tile_sprite_cache_ensure()) {
        demo_cold_asset_note_fallback();
        return 0U;
    }
    s_release_stats.cold_assets_prepared = 1U;
    return 1U;
}

/**
 * @brief 演示对外接口：执行 `Service` 对应的场景/状态管理操作。
 */
void LVGL_Demo_Service(void)
{
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now;

    if (!s_initialized || !LVGL_Port_IsActive() || s_benchmark_mode) return;

    /* 产品压力场景的 Direct + Ultra 是一个整体专用合同。任何一侧在 callback/draw-dispatch 内发现运行时漂移，
     * 都只在那里锁存证据；真正移除 draw event、恢复隐藏 tile、停用 Ultra 必须回到这个普通主循环安全点。
     * 这样下一帧自动走标准 LVGL 对象路径，同时 Production gate 仍保留 sticky fallback/error 证据。 */
    if (s_release_stats.stress_optimized &&
        (s_release_fallback_pending || !LVGL_Port_IsDirectRgb565BatchEnabled() ||
         !LVGL_Port_IsUltraAnimationEngineEnabled())) {
        ++s_release_stats.fallbacks;
        LVGL_Port_SetUltraAnimationEngine(0U, 0U);
        demo_release_stress_disable();
    }

    if (!s_auto_scene_enabled) return;
    now = HAL_GetTick();
    if ((now - s_scene_started_ms) >= LVGL_DEMO_AUTO_SCENE_MS) {
        /* 局部变量：`next`：状态机/链表/队列下一位置或下一对象临时值。 */
        uint8_t next = (uint8_t)(((uint32_t)s_scene + 1U) % (uint32_t)LVGL_DEMO_SCENE_COUNT);
        demo_build_scene(next);
    }
}

/**
 * @brief 演示对外接口：执行 `SelectScene` 对应的场景/状态管理操作。
 * @param scene 目标演示场景编号。
 * @return 1 表示目标场景编号有效且切换/重建成功；0 表示参数无效或演示/移植层当前不可用。
 */
uint8_t LVGL_Demo_SelectScene(uint8_t scene)
{
    if (!s_initialized || scene >= LVGL_DEMO_SCENE_COUNT || s_benchmark_mode) return 0U;
    s_auto_scene_enabled = 0U;
    s_stats.auto_scene = 0U;
    return demo_build_scene(scene);
}

/**
 * @brief 演示对外接口：执行 `SetAutoScene` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LVGL_Demo_SetAutoScene(uint8_t enabled)
{
    if (!s_initialized || s_benchmark_mode) return;
    s_auto_scene_enabled = enabled ? 1U : 0U;
    s_stats.auto_scene = s_auto_scene_enabled;
    if (s_auto_scene_enabled) s_scene_started_ms = HAL_GetTick();
}


/**
 * @brief 演示对外接口：执行 `SetBenchmarkMode` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 */
void LVGL_Demo_SetBenchmarkMode(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (!s_initialized || s_benchmark_mode == on) return;
    if (on) {
        s_scene_before_benchmark = s_scene;
        s_benchmark_mode = 1U;
        s_benchmark_tile_sprite = 0U;
        s_benchmark_fast_churn = 0U;
        s_fast_churn_rebuild_active = 0U;
        s_fast_churn_scanless_start_safe = 0U;
        memset(&s_fast_churn_stats, 0, sizeof(s_fast_churn_stats));
        s_benchmark_batch_compositor = 0U;
        s_benchmark_direct_compositor = 0U;
        (void)LVGL_Port_SetDirectRgb565Batch(0U, NULL, NULL, 0U);
        demo_batch_bind(0U);
        /* 进入这里之前基准测试已经自行保存并应用移植层策略。因此这里只移除普通演示的压力合成器标记，
         * 绝不能覆盖基准测试当前的 Ultra/定时器设置，否则 A/B 测试会被产品默认策略污染。 */
        s_release_stats.stress_optimized = 0U;
        s_release_stats.direct_ready = 0U;
        s_stats.benchmark_mode = 1U;
        s_profile_variant = LVGL_DEMO_PROFILE_FULL;
        s_draw_probe_enabled = 0U;
        memset(&s_draw_profile, 0, sizeof(s_draw_profile));
        lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
        demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    } else {
        s_benchmark_mode = 0U;
        s_benchmark_tile_sprite = 0U;
        s_benchmark_fast_churn = 0U;
        s_fast_churn_rebuild_active = 0U;
        s_fast_churn_scanless_start_safe = 0U;
        memset(&s_fast_churn_stats, 0, sizeof(s_fast_churn_stats));
        s_benchmark_batch_compositor = 0U;
        s_benchmark_direct_compositor = 0U;
        (void)LVGL_Port_SetDirectRgb565Batch(0U, NULL, NULL, 0U);
        demo_batch_bind(0U);
        s_stats.benchmark_mode = 0U;
        s_profile_variant = LVGL_DEMO_PROFILE_FULL;
        s_draw_probe_enabled = 0U;
        memset(&s_draw_profile, 0, sizeof(s_draw_profile));
        lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
        if (s_scene_before_benchmark >= LVGL_DEMO_SCENE_COUNT)
            s_scene_before_benchmark = LVGL_DEMO_SCENE_PARTICLES;
        demo_build_scene(s_scene_before_benchmark);
        /* 精灵图-rot 缓存是静态 WB SDRAM 常驻只读资源；退出基准测试/性能分析不释放也不重建。 */
    }
}

/**
 * @brief 演示对外接口：执行 `RebuildStress` 对应的场景/状态管理操作。
 */
void LVGL_Demo_RebuildStress(void)
{
    if (!s_initialized || !s_benchmark_mode) return;
    ++s_stats.stress_rebuilds;
    if (s_benchmark_fast_churn) {
        s_fast_churn_rebuild_active = 1U;
        ++s_fast_churn_stats.rebuild_calls;
    }
    demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    s_fast_churn_rebuild_active = 0U;
    s_fast_churn_scanless_start_safe = 0U;
}

/**
 * @brief 演示对外接口：执行 `SetReleaseOptimization` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @return 1 表示发布优化请求已应用并保持场景合同有效；0 表示请求无法安全应用。
 */
uint8_t LVGL_Demo_SetReleaseOptimization(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (!s_initialized) return 0U;
    if (s_release_stats.enabled == on) return 1U;

    s_release_stats.enabled = on;
    if (!on) {
        if (!s_benchmark_mode) {
            demo_release_stress_disable();
            LVGL_Port_SetUltraAnimationEngine(0U, 0U);
        }
        return 1U;
    }

    /* 如果用户正停留在压力 Mixer 时才启用生产环境模式，则只重建一次当前场景，
     * 让屏幕立即切换到已经验证的精灵图/直接产品表示；不能重复重建形成无意义周期重建。 */
    if (!s_benchmark_mode && s_scene == LVGL_DEMO_SCENE_STRESS_MIXER)
        demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    return 1U;
}



/**
 * @brief 演示对外接口：执行 `GetProductionStatus` 对应的场景/状态管理操作。
 * @param out_status 调用者提供的输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Demo_GetProductionStatus(LVGL_DemoProductionStatus *out_status)
{
    if (out_status == NULL) return;
    *out_status = s_release_stats;
    out_status->direct_ready = (uint8_t)(demo_release_direct_active() &&
                                         s_batch_draw_event_installed &&
                                         LVGL_Port_IsDirectRgb565BatchEnabled());
    out_status->tile_cache_ready = (uint8_t)(s_rot_cache_ready && s_tile_sprite_cache_ready);
    out_status->ultra_ready = (uint8_t)(!s_benchmark_mode &&
                                         s_scene == LVGL_DEMO_SCENE_STRESS_MIXER &&
                                         LVGL_Port_IsUltraAnimationEngineEnabled());
}

/**
 * @brief 演示对外接口：执行 `IsProductionReady` 对应的场景/状态管理操作。
 * @return 1 表示演示已初始化、移植层生产环境-就绪且发布策略处于可供业务使用的健康状态；否则返回 0。
 */
uint8_t LVGL_Demo_IsProductionReady(void)
{
    /* 局部变量：`status`：当前 HAL/CMSIS/模块调用返回状态快照。 */
    LVGL_DemoProductionStatus status;

    if (!s_initialized) return 0U;
    LVGL_Demo_GetProductionStatus(&status);
    if (!status.enabled || status.fallbacks != 0U || !status.cold_assets_prepared) return 0U;
    if (s_scene != LVGL_DEMO_SCENE_STRESS_MIXER) return 1U;
    return (uint8_t)(status.stress_optimized && status.direct_ready &&
                     status.tile_cache_ready && status.ultra_ready);
}

/**
 * @brief 演示对外接口：执行 `GetReleaseStats` 对应的场景/状态管理操作。
 * @param out_stats 调用者提供的统计输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Demo_GetReleaseStats(LVGL_DemoReleaseStats *out_stats)
{
    LVGL_Demo_GetProductionStatus(out_stats);
}

/**
 * @brief 演示对外接口：执行 `SetBenchmarkFastChurn` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @return 1 表示基准测试快速-周期重建请求已应用；0 表示当前状态不允许切换。
 */
uint8_t LVGL_Demo_SetBenchmarkFastChurn(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (!s_initialized || !s_benchmark_mode || s_scene != LVGL_DEMO_SCENE_STRESS_MIXER) return 0U;
    s_benchmark_fast_churn = on;
    s_fast_churn_rebuild_active = 0U;
    s_fast_churn_scanless_start_safe = 0U;
    memset(&s_fast_churn_stats, 0, sizeof(s_fast_churn_stats));
    s_fast_churn_stats.enabled = on;
    return 1U;
}

/**
 * @brief 演示对外接口：执行 `IsBenchmarkFastChurnEnabled` 对应的场景/状态管理操作。
 * @return 1 表示基准测试快速-周期重建当前启用；否则返回 0。
 */
uint8_t LVGL_Demo_IsBenchmarkFastChurnEnabled(void)
{
    return s_benchmark_fast_churn;
}

/**
 * @brief 演示对外接口：执行 `GetFastChurnStats` 对应的场景/状态管理操作。
 * @param out_stats 调用者提供的统计输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Demo_GetFastChurnStats(LVGL_DemoFastChurnStats *out_stats)
{
    if (out_stats == NULL) return;
    *out_stats = s_fast_churn_stats;
    out_stats->enabled = s_benchmark_fast_churn;
}

/**
 * @brief 演示对外接口：执行 `SetBenchmarkTileSprite` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @return 1 表示基准测试图块-精灵图请求已安全应用；0 表示缓存或状态前提不满足。
 */
uint8_t LVGL_Demo_SetBenchmarkTileSprite(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (!s_initialized || !s_benchmark_mode) return 0U;
    if (on && !demo_tile_sprite_cache_ensure()) return 0U;
    if (s_benchmark_tile_sprite == on) return 1U;
    s_benchmark_tile_sprite = on;
    demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    return 1U;
}

/**
 * @brief 演示对外接口：执行 `IsBenchmarkTileSpriteEnabled` 对应的场景/状态管理操作。
 * @return 1 表示基准测试图块-精灵图当前启用；否则返回 0。
 */
uint8_t LVGL_Demo_IsBenchmarkTileSpriteEnabled(void)
{
    return s_benchmark_tile_sprite;
}

/**
 * @brief 演示对外接口：执行 `IsTileSpriteCacheReady` 对应的场景/状态管理操作。
 * @return 1 表示图块精灵图缓存已完整生成并可供 DMA2D 使用；否则返回 0。
 */
uint8_t LVGL_Demo_IsTileSpriteCacheReady(void)
{
    return s_tile_sprite_cache_ready;
}

/**
 * @brief 演示对外接口：执行 `SetBenchmarkBatchCompositor` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @return 1 表示基准测试批处理合成器请求已安全应用；0 表示中间层/状态合同不满足。
 */
uint8_t LVGL_Demo_SetBenchmarkBatchCompositor(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (!s_initialized || !s_benchmark_mode) return 0U;
    if (on) {
        if (!s_benchmark_tile_sprite || !demo_rot_cache_ensure() || !demo_tile_sprite_cache_ensure() ||
            !demo_batch_layer_ensure()) return 0U;
        if (s_benchmark_direct_compositor) return 0U;
    }
    if (s_benchmark_batch_compositor == on) return 1U;

    s_benchmark_batch_compositor = on;
    demo_batch_bind(on);
    demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    return (uint8_t)(!on || s_batch_draw_event_installed);
}

/**
 * @brief 演示对外接口：执行 `IsBenchmarkBatchCompositorEnabled` 对应的场景/状态管理操作。
 * @return 1 表示基准测试批处理合成器当前启用；否则返回 0。
 */
uint8_t LVGL_Demo_IsBenchmarkBatchCompositorEnabled(void)
{
    return s_benchmark_batch_compositor;
}

/**
 * @brief 演示对外接口：执行 `IsBatchCompositorReady` 对应的场景/状态管理操作。
 * @return 1 表示批合成图层、事件绑定和相关移植层能力均已就绪；否则返回 0。
 */
uint8_t LVGL_Demo_IsBatchCompositorReady(void)
{
    return (uint8_t)(s_batch_layer_ready && s_batch_draw_event_installed);
}

/**
 * @brief 演示对外接口：执行 `SetBenchmarkDirectCompositor` 对应的场景/状态管理操作。
 * @param enabled 1=启用目标策略；0=关闭并恢复对应安全/默认路径。
 * @return 1 表示基准测试直接合成器请求已安全应用；0 表示标记/精灵图/移植层合同不满足。
 */
uint8_t LVGL_Demo_SetBenchmarkDirectCompositor(uint8_t enabled)
{
    /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
    uint8_t on = enabled ? 1U : 0U;

    if (!s_initialized || !s_benchmark_mode) return 0U;
    if (on) {
        if (s_benchmark_batch_compositor || !s_benchmark_tile_sprite || !demo_rot_cache_ensure() ||
            !demo_tile_sprite_cache_ensure() || !demo_batch_layer_ensure()) return 0U;
        if (!LVGL_Port_SetDirectRgb565Batch(1U, &s_batch_layer_dsc, s_batch_commands,
                                            LVGL_DEMO_BATCH_TILE_COUNT)) return 0U;
    } else {
        (void)LVGL_Port_SetDirectRgb565Batch(0U, NULL, NULL, 0U);
    }
    if (s_benchmark_direct_compositor == on) return 1U;

    s_benchmark_direct_compositor = on;
    demo_batch_bind(on);
    demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    return (uint8_t)(!on || (s_batch_draw_event_installed && LVGL_Port_IsDirectRgb565BatchEnabled()));
}

/**
 * @brief 演示对外接口：执行 `IsBenchmarkDirectCompositorEnabled` 对应的场景/状态管理操作。
 * @return 1 表示基准测试直接合成器当前启用；否则返回 0。
 */
uint8_t LVGL_Demo_IsBenchmarkDirectCompositorEnabled(void)
{
    return s_benchmark_direct_compositor;
}

/**
 * @brief 演示对外接口：执行 `IsDirectCompositorReady` 对应的场景/状态管理操作。
 * @return 1 表示直接合成器所需标记、精灵图命令与移植层直接-RGB565 路径全部就绪；否则返回 0。
 */
uint8_t LVGL_Demo_IsDirectCompositorReady(void)
{
    return (uint8_t)(s_batch_layer_ready && s_batch_draw_event_installed &&
                     LVGL_Port_IsDirectRgb565BatchEnabled());
}

/**
 * @brief 演示对外接口：执行 `SetBenchmarkProfileVariant` 对应的场景/状态管理操作。
 * @param variant 压力/性能分析变体编号；只允许使用本模块公开枚举定义的有效取值。
 * @param enable_draw_probe 非 0 时安装绘制任务探针并累计诊断计数；0 时保持普通生产环境页面路径。
 * @return 1 表示性能分析变体与绘制探针配置已应用；0 表示变体编号非法或当前不能切换。
 */
uint8_t LVGL_Demo_SetBenchmarkProfileVariant(uint8_t variant, uint8_t enable_draw_probe)
{
    if (!s_initialized || !s_benchmark_mode || variant >= LVGL_DEMO_PROFILE_COUNT) return 0U;
    if (variant == LVGL_DEMO_PROFILE_SPRITE_ROTATION && !demo_rot_cache_ensure()) return 0U;

    s_profile_variant = variant;
    s_draw_probe_enabled = enable_draw_probe ? 1U : 0U;
    memset(&s_draw_profile, 0, sizeof(s_draw_profile));
    if (s_draw_probe_enabled) lv_obj_add_flag(s_root, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    else lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS);
    demo_build_scene(LVGL_DEMO_SCENE_STRESS_MIXER);
    return 1U;
}

/**
 * @brief 演示对外接口：执行 `ResetDrawProfile` 对应的场景/状态管理操作。
 */
void LVGL_Demo_ResetDrawProfile(void)
{
    memset(&s_draw_profile, 0, sizeof(s_draw_profile));
}

/**
 * @brief 演示对外接口：执行 `GetDrawProfile` 对应的场景/状态管理操作。
 * @param out_profile 调用者提供的输出对象；函数只写入结果，不保存其地址。
 */
void LVGL_Demo_GetDrawProfile(LVGL_DemoDrawProfile *out_profile)
{
    if (out_profile == NULL) return;
    *out_profile = s_draw_profile;
}

/**
 * @brief 演示对外接口：执行 `ResetAnimProfile` 对应的场景/状态管理操作。
 */
void LVGL_Demo_ResetAnimProfile(void)
{
    memset(&s_anim_profile, 0, sizeof(s_anim_profile));
}

/**
 * @brief 演示对外接口：执行 `GetAnimProfile` 对应的场景/状态管理操作。
 * @param out_profile 调用者提供的输出对象；函数只写入结果，不保存其地址。
 */
void LVGL_Demo_GetAnimProfile(LVGL_DemoAnimProfile *out_profile)
{
    if (out_profile == NULL) return;
    *out_profile = s_anim_profile;
}

/**
 * @brief 返回指定演示性能分析变体的只读名称，供串口基准测试/状态输出。
 * @param variant `LVGL_DemoProfileVariant` 数值；越界时返回安全占位名称。
 * @return 指向静态只读字符串的指针。
 */
const char *LVGL_Demo_GetProfileVariantName(uint8_t variant)
{
    if (variant >= LVGL_DEMO_PROFILE_COUNT) return "invalid";
    return s_profile_variant_names[variant];
}

/**
 * @brief 演示对外接口：执行 `IsInitialized` 对应的场景/状态管理操作。
 * @return 1 表示演示已成功完成自身初始化；否则返回 0。
 */
uint8_t LVGL_Demo_IsInitialized(void)
{
    return s_initialized;
}

/**
 * @brief 演示对外接口：执行 `GetScene` 对应的场景/状态管理操作。
 * @return 当前演示场景编号；未初始化时返回模块定义的安全默认值，具体编号范围见场景枚举/名称接口。
 */
uint8_t LVGL_Demo_GetScene(void)
{
    return s_scene;
}

/**
 * @brief 返回演示场景编号对应的只读场景名称。
 * @param scene 目标场景编号；越界时返回安全占位名称。
 * @return 指向静态只读字符串的指针。
 */
const char *LVGL_Demo_GetSceneName(uint8_t scene)
{
    if (scene >= LVGL_DEMO_SCENE_COUNT) return "invalid";
    return s_scene_names[scene];
}

/**
 * @brief 演示对外接口：执行 `GetStats` 对应的场景/状态管理操作。
 * @param out_stats 调用者提供的统计输出结构指针；函数只写快照，不保存该指针。
 */
void LVGL_Demo_GetStats(LVGL_DemoStats *out_stats)
{
    if (out_stats == NULL) return;
    *out_stats = s_stats;
    out_stats->auto_scene = s_auto_scene_enabled;
}
