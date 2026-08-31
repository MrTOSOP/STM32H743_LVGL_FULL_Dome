#ifndef LVGL_DEMO_H
#define LVGL_DEMO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file lvgl_demo.h
 * @brief 项目自带 LVGL 动画展示集合；与显示移植层、基准测试状态机分离。
 */

/**
 * @def LVGL_DEMO_INTERNAL_DIAGNOSTICS
 * @brief 仅供演示实现、应用层状态页和基准测试使用。普通业务页面不要定义。
 *
 * 未定义时，本头文件只暴露正常场景控制与生产环境状态；性能分析/周期重建/批处理/直接等
 * 历史基准测试 API 会被隐藏，避免后续业务开发误把诊断开关当成产品初始化步骤。
 */

/* 压力 Mixer 完整构建时的最低完整性目标；基准测试用它发现周期重建后的静默分配退化。 */
#define LVGL_DEMO_STRESS_EXPECTED_OBJECTS     146U
#define LVGL_DEMO_STRESS_EXPECTED_ANIMATIONS  363U

typedef enum {
    LVGL_DEMO_SCENE_PARTICLES = 0U,
    LVGL_DEMO_SCENE_EQUALIZER,
    LVGL_DEMO_SCENE_CARDS,
    LVGL_DEMO_SCENE_TEXT_STREAM,
    LVGL_DEMO_SCENE_BUBBLES,
    LVGL_DEMO_SCENE_SCANLINES,
    LVGL_DEMO_SCENE_COMET_RAIN,
    LVGL_DEMO_SCENE_PARALLAX,
    LVGL_DEMO_SCENE_STRESS_MIXER,
    LVGL_DEMO_SCENE_COUNT
} LVGL_DemoScene;

#if defined(LVGL_DEMO_INTERNAL_DIAGNOSTICS)
#define LVGL_DEMO_PROFILE_VARIANT_COUNT         7U

typedef enum {
    LVGL_DEMO_PROFILE_FULL = 0U,
    LVGL_DEMO_PROFILE_NO_SHADOW,
    LVGL_DEMO_PROFILE_NO_ROUND,
    LVGL_DEMO_PROFILE_NO_TEXT,
    LVGL_DEMO_PROFILE_NO_ROTATION,
    LVGL_DEMO_PROFILE_SPRITE_ROTATION,
    LVGL_DEMO_PROFILE_DMA2D_FLAT,
    LVGL_DEMO_PROFILE_COUNT
} LVGL_DemoProfileVariant;

/**
 * @brief `LV_EVENT_DRAW_TASK_ADDED` 轻量计数结果。
 * @details 只在 `lvgl bench profile` 中打开，不影响普通演示/基准测试。
 *          `dma2d_fill_eligible` 按 LVGL 9.5 DMA2D evaluate_cb 的填充规则预测：
 *          radius=0、无 gradient、目标层 RGB565。它用于解释“为什么某场景没有被 DMA2D 接走”，
 *          不是 DMA2D 传输次数；真实原生 DMA2D 是否执行仍由移植层的硬件 TC 统计证明。
 */
typedef struct {
    uint32_t total; /**< 字段 `total` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t fill; /**< 字段 `fill` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t border; /**< 字段 `border` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t box_shadow; /**< 字段 `box_shadow` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t letter; /**< 字段 `letter` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t label; /**< 字段 `label` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t image; /**< 字段 `image` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t layer; /**< 字段 `layer` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t line_arc_triangle; /**< 字段 `line_arc_triangle` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t other; /**< 字段 `other` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
    uint32_t dma2d_fill_eligible; /**< 字段 `dma2d_fill_eligible` 的运行时值；其单位和生命周期由本结构体所属模块负责维护，仅用于状态/诊断输出。 */
} LVGL_DemoDrawProfile;
#endif /* LVGL_DEMO_INTERNAL_DIAGNOSTICS：演示内部诊断接口结束。 */

typedef struct {
    uint8_t initialized; /**< 1=内部核心对象/硬件状态已经建立；公开可用性仍应结合生产环境健康状态判断。 */
    uint8_t scene; /**< 当前演示场景编号。 */
    uint8_t benchmark_mode; /**< 1=演示正由基准测试接管场景/策略；0=普通演示模式。 */
    uint8_t auto_scene; /**< 1=允许演示按固定周期自动切换场景；0=保持当前场景。 */
    uint16_t object_count; /**< 当前演示场景的 LVGL 对象数量快照。 */
    uint16_t animation_count; /**< 当前演示场景的真实 `lv_anim_t` 数量快照。 */
    uint32_t scene_switches; /**< 自启动以来成功完成的演示场景切换次数。 */
    uint32_t stress_rebuilds; /**< 压力对象树完整重建次数。 */
    /* 普通演示场景的销毁遥测。删除控件之前，先在对象树仍完整时解除其动画；
     * 这样动画 node 的内存分配器空闲不会与控件/children-array 的递归销毁交错，
     * 可避免已在 R2 真机定位过的 TLSF 生命周期碎片/破坏路径。 */
    uint32_t scene_teardown_bulk_anim_deletes; /**< 场景销毁时通过批量脱离路径删除动画的累计数量。 */
    uint32_t scene_teardown_tree_anim_deletes; /**< 批量脱离后仍发现并由对象树清理路径删除的动画数量；正常应为 0。 */
    uint32_t scene_teardown_fallbacks; /**< 场景销毁未满足批量生命周期合同而进入安全回退的次数；发布场景正常应为 0。 */
    uint32_t scene_teardown_blocked_cleanups; /**< 动画 teardown 后置条件无法证明时，主动阻止 `lv_obj_clean()` 的次数；任何非零值都要求人工调查。 */
    uint32_t scene_teardown_verify_failures; /**< 对旧对象树逐节点执行 `lv_anim_get(var,NULL)` 后仍发现动画引用或无法安全完成验证的次数；非零时本次 cleanup 会被阻止。 */
    uint32_t scene_teardown_tree_depth_failures; /**< teardown/验证遍历超过固定对象树深度上限的次数；用于让异常深树/损坏树 fail closed，任何非零值都要求调查。 */
    uint16_t scene_teardown_last_expected_anims; /**< 最近一次销毁前按场景合同预期存在的动画数量。 */
    uint16_t scene_teardown_last_running_anims; /**< 最近一次销毁前实际遍历到的运行中动画数量。 */
    uint16_t scene_teardown_last_remaining_anims; /**< 最近一次批量脱离后仍残留的动画数量；正常应为 0。 */
    uint8_t scene_teardown_last_from; /**< 最近一次场景销毁的来源场景编号。 */
    uint8_t scene_teardown_last_to; /**< 最近一次场景销毁后准备切换到的目标场景编号。 */
} LVGL_DemoStats;

#if defined(LVGL_DEMO_INTERNAL_DIAGNOSTICS)
/**
 * @brief 阶段-8 压力 Mixer 动画回调/路径性能剖析结果。
 * @details 只有阶段-7/8 残余开销性能分析正处于真实 LVGL 动画定时器内时才累计这些计数；
 *          构建/周期重建阶段 `early_apply` 触发的回调被刻意排除，避免把建树成本误记为动画帧成本。
 *          `cycles` 字段保存原始 DWT 周期数，最终由基准测试按 CPU 频率换算成微秒。
 */
typedef struct {
    uint32_t tile_size_live_calls; /**< 实时图块尺寸动画执行回调调用次数。 */
    uint64_t tile_size_live_cycles; /**< 实时图块尺寸回调累计 DWT 周期。 */
    uint32_t tile_size_sprite_calls; /**< 精灵图图块尺寸回调调用次数。 */
    uint64_t tile_size_sprite_cycles; /**< 精灵图图块尺寸回调累计 DWT 周期。 */
    uint32_t tile_opa_live_calls; /**< 实时图块不透明度回调调用次数。 */
    uint64_t tile_opa_live_cycles; /**< 实时图块不透明度回调累计 DWT 周期。 */
    uint32_t tile_opa_sprite_calls; /**< 精灵图图块不透明度回调调用次数。 */
    uint64_t tile_opa_sprite_cycles; /**< 精灵图图块不透明度回调累计 DWT 周期。 */
    uint32_t tile_x_calls; /**< 图块 X 坐标动画回调调用次数。 */
    uint64_t tile_x_cycles; /**< 图块 X 坐标动画回调累计 DWT 周期。 */
    uint32_t sprite_rotation_calls; /**< 精灵图旋转动画回调调用次数。 */
    uint64_t sprite_rotation_cycles; /**< 精灵图旋转动画回调累计 DWT 周期。 */
    uint32_t label_x_calls; /**< 标签 X 坐标动画回调调用次数。 */
    uint64_t label_x_cycles; /**< 标签 X 坐标动画回调累计 DWT 周期。 */
    uint32_t label_opa_calls; /**< 标签不透明度动画回调调用次数。 */
    uint64_t label_opa_cycles; /**< 标签不透明度动画回调累计 DWT 周期。 */
    uint32_t path_ease_calls; /**< ease 路径回调调用次数。 */
    uint64_t path_ease_cycles; /**< ease 路径回调累计 DWT 周期。 */
    uint32_t path_bounce_calls; /**< bounce 路径回调调用次数。 */
    uint64_t path_bounce_cycles; /**< bounce 路径回调累计 DWT 周期。 */
    uint32_t path_linear_calls; /**< linear 路径回调调用次数。 */
    uint64_t path_linear_cycles; /**< linear 路径回调累计 DWT 周期。 */
} LVGL_DemoAnimProfile;


/**
 * @brief 阶段-18 仅供基准测试使用的整树周期重建优化遥测。
 * @details 快速路径仍严格保持每 2 s 重建同样的 146 个对象 / 363 条真实动画，
 *          只去除已经由压力固定合同证明为冗余的动画-列表冲突扫描与 FULL-模式无效区域更新记账。
 *          每次启用该模式时都会把本结构中的累计计数清零，保证一次基准测试窗口独立计量。
 */
typedef struct {
    uint8_t enabled; /**< 1=对应功能/优化当前启用；0=关闭。 */
    uint8_t reserved[3]; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
    uint32_t rebuild_calls; /**< 压力场景完整重建调用次数。 */
    uint32_t bulk_anim_delete_calls; /**< 快速周期重建中批量脱离动画的调用次数。 */
    uint32_t scanless_anim_starts; /**< 构建新压力场景时无需扫描旧动画列表的启动次数。 */
    uint32_t invalidation_batches; /**< 快速周期重建中合并无效区域更新的次数。 */
    uint32_t fallbacks; /**< 专项快速路径因合同不满足而回退到安全原生路径的累计次数。 */
    uint64_t bulk_delete_cycles_total; /**< 批量脱离动画累计 DWT 周期。 */
    uint64_t obj_clean_cycles_total; /**< `lv_obj_clean()` 累计 DWT 周期。 */
    uint64_t scene_build_cycles_total; /**< 重新构建压力对象树累计 DWT 周期。 */
    uint32_t bulk_delete_cycles_max; /**< 单次批量脱离动画最大 DWT 周期。 */
    uint32_t obj_clean_cycles_max; /**< 单次 `lv_obj_clean()` 最大 DWT 周期。 */
    uint32_t scene_build_cycles_max; /**< 单次重建压力对象树最大 DWT 周期。 */
} LVGL_DemoFastChurnStats;

#endif /* LVGL_DEMO_INTERNAL_DIAGNOSTICS：演示内部诊断接口结束。 */

/**
 * @brief 生产环境产品路径状态。
 * @details 发布/生产环境模式故意与基准测试模式分离：普通场景始终走通用 LVGL 生产环境策略；
 *          只有在非基准测试状态显示场景 8 时，才提升到已经真机验证过的压力-Mixer 精灵图/直接合成器专用路径。
 *          精灵图像素的冷副本放 W25Q64，启动时一次性加载到既有 WB SDRAM hot cache；直接合成器仍严格遵守既有 DMA2D 分时所有权合同。
 */
typedef enum {
    LVGL_DEMO_COLD_SOURCE_NONE = 0U,
    LVGL_DEMO_COLD_SOURCE_W25Q64 = 1U,
    LVGL_DEMO_COLD_SOURCE_GENERATED = 2U,
    LVGL_DEMO_COLD_SOURCE_FACTORY = 3U
} LVGL_DemoColdAssetSource;

typedef struct {
    uint8_t enabled; /**< 1=对应功能/优化当前启用；0=关闭。 */
    uint8_t stress_optimized; /**< 1=当前压力场景已进入发布级专项优化配置。 */
    uint8_t direct_ready; /**< 1=直接-RGB565 合成器所需对象/缓存/合同均已验证。 */
    uint8_t tile_cache_ready; /**< 1=两套预渲染 sprite atlas 的 WB-SDRAM hot cache 均已就绪。 */
    uint8_t ultra_ready; /**< 1=363-动画 Ultra 工作器的严格对象合同已经验证。 */
    uint8_t rot_cache_source; /**< `LVGL_DemoColdAssetSource`：旋转 atlas 本次启动来自 W25Q64/本地生成/factory。 */
    uint8_t tile_cache_source; /**< `LVGL_DemoColdAssetSource`：tile atlas 本次启动来源。 */
    uint8_t cold_assets_prepared; /**< 1=启动阶段已经完成两套 atlas 的 load/generate，并避免运行期首次进入 scene8 再阻塞。 */
    uint32_t stress_activations; /**< 生产环境压力专项路径成功激活次数。 */
    uint32_t fallbacks; /**< 专项快速路径或冷资源生产合同不满足而回退的累计次数。 */
} LVGL_DemoProductionStatus;

#if defined(LVGL_DEMO_INTERNAL_DIAGNOSTICS)
/** 仅为历史基准测试/源码兼容保留的旧名称；新产品代码统一使用 `LVGL_DemoProductionStatus`。 */
typedef LVGL_DemoProductionStatus LVGL_DemoReleaseStats;
#endif


/**
 * @brief 在 LVGL 移植层成功初始化后创建演示根对象和第一个场景。
 * @details 生产环境压力专项优化默认开启；只有场景 8 命中精确 146/363 合同时才启用
 *          直接/Ultra，其余场景保持原生 LVGL 动画/绘制语义。无需应用层再手工打开发布标志。
 * @return 1=演示根对象和初始场景建立成功；随后由 App_Init() 调用 LVGL_Demo_PrepareColdAssets() 完成生产冷资源预加载。
 */
uint8_t LVGL_Demo_Init(void);

/**
 * @brief 在 IWDG 启动前预加载/生成两套 LVGL 冷资源，并在 factory 构建中按需写入 W25Q64。
 * @details 正式 HAS2 包有效时从 W25Q64 一次性读取到既有 WB-SDRAM hot cache；资源缺失时保留旧运行时生成
 *          作为可见安全回退，但会累计 production fallback。Factory 构建缺包时使用相同渲染代码生成像素、
 *          调用 BoardAssets 自动布局写入 W25Q64，再继续使用当前 SDRAM cache。
 * @return 1=两套 hot cache 可用；0=连安全回退也无法建立。
 */
uint8_t LVGL_Demo_PrepareColdAssets(void);

/**
 * @brief 主循环服务：仅在 auto-场景打开时按固定周期切换动画场景；实际动画步进仍由 `lv_timer_handler()` 完成。
 */
void LVGL_Demo_Service(void);

/**
 * @brief 手工选择指定动画场景并锁定该场景。
 * @param scene 目标场景编号，必须小于 `LVGL_DEMO_SCENE_COUNT`。
 * @return 1=场景编号合法且对象树重建成功；0=演示/生产环境未就绪或参数越界。
 * @details UART `lvgl scene N` 走此 API；成功后关闭 6 s 自动轮播，避免手工选中的压力场景在检查前被覆盖。
 */
uint8_t LVGL_Demo_SelectScene(uint8_t scene);

/**
 * @brief 打开/关闭演示 6 s 自动场景轮播；基准测试模式始终锁定自己的测试场景。
 * @param enabled 非 0=允许自动轮播；0=保持当前场景不自动切换。
 */
void LVGL_Demo_SetAutoScene(uint8_t enabled);

/**
 * @brief 读取正常演示的生产环境专项状态；不会修改场景或优化策略。
 * @param out_status 输出状态结构；为 NULL 时安全返回。
 */
void LVGL_Demo_GetProductionStatus(LVGL_DemoProductionStatus *out_status);

/**
 * @return 1=演示生产环境开关有效、无回退；当前若为压力场景，则精灵图/直接/Ultra 专项全部就绪。
 */
uint8_t LVGL_Demo_IsProductionReady(void);

#if defined(LVGL_DEMO_INTERNAL_DIAGNOSTICS)

/** 仅供基准测试/诊断使用的内部 API；普通业务界面禁止调用这些实验开关。 */
/**
 * @brief 进入/退出基准测试模式；进入时锁定最高压力场景，退出时恢复原场景。
 * @param enabled 非 0=进入内部基准测试所有权；0=退出并恢复普通演示状态。
 */
void LVGL_Demo_SetBenchmarkMode(uint8_t enabled);

/** @brief 基准测试周期性调用，主动销毁/重建压力对象树以加入内存分配器/对象周期重建压力。 */
void LVGL_Demo_RebuildStress(void);

/**
 * @brief 启用阶段-18 仅基准测试使用的整树周期重建快速路径。
 * @param enabled 非 0=请求启用周期重建快速路径；0=关闭并恢复通用生命周期路径。
 * @return 1=请求被接受；0=当前场景/模式不满足内部合同。
 * @details 本开关绝不改变 2 s 周期重建周期、对象数量、动画数量或可见画面；
 *          只有基准测试已锁定在压力 Mixer 时合同才成立，普通业务场景不得使用。
 */
uint8_t LVGL_Demo_SetBenchmarkFastChurn(uint8_t enabled);
/** @return 1=快速周期重建路径当前已启用；0=关闭。 */
uint8_t LVGL_Demo_IsBenchmarkFastChurnEnabled(void);
/** @param out_stats 输出快速周期重建统计快照；为 NULL 时安全返回。 */
void LVGL_Demo_GetFastChurnStats(LVGL_DemoFastChurnStats *out_stats);

/**
 * @brief 为普通演示启用/关闭已经验证的生产环境压力专项路径。
 * @param enabled 非 0=启用真机验证过的压力场景专项路径；0=恢复普通 LVGL 表示。
 * @return 1=切换成功；0=演示未就绪或专项资源准备失败。
 * @details `LVGL_Demo_Init()` 默认打开该开关。15 ms 定时器、FULL 无效区域更新批处理、定时器门、线序流水线、
 *          SPI EOT 链式衔接等通用策略完全由 `LVGL_Port_Init()` 持有，本开关不重复配置这些能力。
 *          它只决定场景 8 是否使用已验证的 96 个样式精灵图 + 32 个旋转精灵图 + 直接 RGB565 标记合成器。
 *          基准测试模式仍与生产环境隔离，因此所有历史 A/B 基线仍可原样复现。
 */
uint8_t LVGL_Demo_SetReleaseOptimization(uint8_t enabled);
/** @param out_stats 输出发布专项统计快照；为 NULL 时安全返回。 */
void LVGL_Demo_GetReleaseStats(LVGL_DemoReleaseStats *out_stats);

/**
 * @brief 阶段-10：仅基准测试使用的 96 个非旋转压力图块样式精灵图开关。
 * @param enabled 非 0=启用 96 个非旋转图块的预渲染精灵图；0=恢复普通对象绘制。
 * @return 1=请求成功；0=资源/模式合同不成立。
 * @details 启用后先一次性构建约 2 MiB、不可变的 WB-SDRAM 图集；随后仍重建相同的
 *          146 个对象/363 条动画压力对象树，只把这 96 个图块的绘制表示替换为图像对象。
 */
uint8_t LVGL_Demo_SetBenchmarkTileSprite(uint8_t enabled);
/** @return 1=阶段-10 图块精灵图基准测试请求已启用；0=关闭。 */
uint8_t LVGL_Demo_IsBenchmarkTileSpriteEnabled(void);
/** @return 1=阶段-10 图块精灵图缓存已成功构建并可供只读使用；0=尚未准备好或构建失败。 */
uint8_t LVGL_Demo_IsTileSpriteCacheReady(void);

/**
 * @brief 阶段-11：仅基准测试使用的批处理合成器。
 * @param enabled 非 0=启用 ARGB8888 批处理合成器；0=关闭。
 * @return 1=请求成功；0=模式或资源合同不成立。
 * @details 128 个图块对象及其动画全部保持真实存在，只隐藏它们各自的绘制任务；
 *          每次动画更新后，用 DMA2D 把当前精灵图状态合成为一张 WT ARGB8888 图层，
 *          再由现有根对象只产生一个 LVGL 图像绘制任务，从而减少绘制任务数量。
 */
uint8_t LVGL_Demo_SetBenchmarkBatchCompositor(uint8_t enabled);
/** @return 1=阶段-11 批处理合成器基准测试请求已启用；0=关闭。 */
uint8_t LVGL_Demo_IsBenchmarkBatchCompositorEnabled(void);
/** @return 1=阶段-11 批处理合成器所需资源/合同已就绪；0=尚未满足。 */
uint8_t LVGL_Demo_IsBatchCompositorReady(void);

/**
 * @brief 阶段-12：仅基准测试使用的直接 RGB565 合成器。
 * @param enabled 非 0=启用直接写 RGB565 绘制缓冲的专项合成器；0=关闭。
 * @return 1=请求成功；0=模式或资源合同不成立。
 * @details 仍保留同样的 128 个隐藏精灵图对象/动画和一个根对象合成图像任务，但在 DMA2D 绘制单元中拦截该任务，
 *          把所有精灵图直接混合到当前 RGB565 LVGL 绘制缓冲，不再建立中间的整屏 ARGB8888 图层。
 */
uint8_t LVGL_Demo_SetBenchmarkDirectCompositor(uint8_t enabled);
/** @return 1=阶段-12 直接 RGB565 合成器基准测试请求已启用；0=关闭。 */
uint8_t LVGL_Demo_IsBenchmarkDirectCompositorEnabled(void);
/** @return 1=阶段-12 直接合成器的对象/图集/移植层合同均已满足；0=尚未就绪。 */
uint8_t LVGL_Demo_IsDirectCompositorReady(void);

/**
 * @brief 在基准测试锁定压力 Mixer 时切换性能剖析变体并立即重建同规模对象树。
 * @param variant `LVGL_DemoProfileVariant`。
 * @param enable_draw_probe 1=给新建对象挂 DRAW_TASK_ADDED 计数；0=关闭。
 * @return 1=成功；0=未处于基准测试模式或参数非法。
 */
uint8_t LVGL_Demo_SetBenchmarkProfileVariant(uint8_t variant, uint8_t enable_draw_probe);

/** @brief 清零当前性能分析绘制-任务计数，不重建对象树。 */
void LVGL_Demo_ResetDrawProfile(void);

/** @brief 读取性能分析绘制任务计数。 @param out_profile 输出统计结构；为 NULL 时安全返回。 */
void LVGL_Demo_GetDrawProfile(LVGL_DemoDrawProfile *out_profile);

/** @brief 清零阶段-8 动画执行/路径的 DWT 周期计数器。 */
void LVGL_Demo_ResetAnimProfile(void);
/** @brief 读取阶段-8 动画执行/路径的 DWT 周期计数器。 @param out_profile 输出统计结构；为 NULL 时安全返回。 */
void LVGL_Demo_GetAnimProfile(LVGL_DemoAnimProfile *out_profile);

/**
 * @brief 返回性能分析变体短名称，供 UART 报告使用。
 * @param variant `LVGL_DemoProfileVariant` 枚举值。
 * @return 指向静态只读名称的指针；参数越界时返回安全占位名称。
 */
const char *LVGL_Demo_GetProfileVariantName(uint8_t variant);


#endif /* LVGL_DEMO_INTERNAL_DIAGNOSTICS：演示内部诊断接口结束。 */

/** @return 1=演示对象树已经成功建立；0=尚未初始化或初始化失败。 */
uint8_t LVGL_Demo_IsInitialized(void);
/** @return 当前演示场景编号；只有初始化成功后该值才具有页面语义。 */
uint8_t LVGL_Demo_GetScene(void);
/** @param scene 场景编号。 @return 对应静态只读场景名称；越界时返回安全占位名称。 */
const char *LVGL_Demo_GetSceneName(uint8_t scene);
/** @param out_stats 输出演示运行统计快照；为 NULL 时安全返回。 */
void LVGL_Demo_GetStats(LVGL_DemoStats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* LVGL_DEMO_H：LVGL 演示公开头文件保护结束。 */
