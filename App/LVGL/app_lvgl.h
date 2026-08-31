#ifndef APP_LVGL_H
#define APP_LVGL_H

/**
 * @file app_lvgl.h
 * @brief 普通业务页面使用的 LVGL 薄 SDK：自动继承 Production Port 性能，并统一管理页面生命周期。
 *
 * @details
 * 这个接口不是第二套 LVGL，也不替代 `lvgl_port.c`。普通页面继续只使用标准 LVGL widget/style API；
 * 本层只解决最容易被人类工程师遗漏的“页面 owner”问题：
 * - 页面 root 统一创建/销毁；
 * - page-owned timer 使用 generation-safe SDK handle；关闭页面时统一删除，业务层不需要持有 `lv_timer_t *`；
 * - 通过本层启动的动画强制把 `var` 绑定到本页面对象树，并隔离危险 lifecycle callback；teardown 前逐对象解除并验证；
 * - 如果关闭请求发生在 `lv_timer_handler()`/事件 callback 内，只锁存请求，等主循环安全点再真正释放对象树；
 * - 不提供 SPI/DMA2D/cache/framebuffer 开关。普通页面自动继承 `LVGL_Port_Init()` 已验证的 FULL 双缓冲、
 *   WT SDRAM、原生 DMA2D、invalidation batching、deadline gate、15ms timer、wire pipeline 与 SPI5 DMA。
 *
 * @par 最小页面模板
 * @code
 * static uint8_t Settings_Build(AppLVGL_PageHandle page, lv_obj_t *root, void *user)
 * {
 *     lv_obj_t *label = lv_label_create(root);
 *     lv_label_set_text(label, "Settings");
 *     return 1U;
 * }
 *
 * AppLVGL_PageHandle page = AppLVGL_PageCreate("settings", NULL, Settings_Build, NULL);
 * // 按钮/事件/主循环中都可直接请求关闭；真正对象释放统一发生在 App_Run() 固定安全点。
 * @endcode
 *
 * @warning 页面代码不要直接调用 `lv_timer_handler()`、raw `lv_timer_create/delete()`、raw `lv_anim_start()`、SPI/DMA2D/cache API，也不要复制 Scene 8 Direct/Ultra 私有路径。
 */

#include "lvgl.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef APP_LVGL_MAX_PAGES
#define APP_LVGL_MAX_PAGES              4U
#endif

#ifndef APP_LVGL_MAX_TIMERS_PER_PAGE
#define APP_LVGL_MAX_TIMERS_PER_PAGE    16U
#endif

#ifndef APP_LVGL_MAX_TREE_DEPTH
#define APP_LVGL_MAX_TREE_DEPTH         32U
#endif

#ifndef APP_LVGL_PAGE_NAME_BYTES
#define APP_LVGL_PAGE_NAME_BYTES        24U
#endif

#if (APP_LVGL_MAX_PAGES < 1U)
#error "APP_LVGL_MAX_PAGES must be >= 1"
#endif
#if (APP_LVGL_MAX_PAGES > 15U)
#error "APP_LVGL_MAX_PAGES must be <= 15 for generation-safe 32-bit handles"
#endif
#if (APP_LVGL_MAX_TIMERS_PER_PAGE < 1U)
#error "APP_LVGL_MAX_TIMERS_PER_PAGE must be >= 1"
#endif
#if (APP_LVGL_MAX_TIMERS_PER_PAGE > 31U)
#error "APP_LVGL_MAX_TIMERS_PER_PAGE must be <= 31 for generation-safe 32-bit timer handles"
#endif
#if (APP_LVGL_MAX_TREE_DEPTH < 1U)
#error "APP_LVGL_MAX_TREE_DEPTH must be >= 1"
#endif
#if (APP_LVGL_PAGE_NAME_BYTES < 2U)
#error "APP_LVGL_PAGE_NAME_BYTES must be >= 2"
#endif

/**
 * @brief 带 generation 的 32-bit 页面句柄。
 * @details 低 4 bit 编码固定 pool 槽位，高 28 bit 编码 generation；页面关闭后旧句柄即使槽位被复用也不会重新变有效。
 */
typedef uint32_t AppLVGL_PageHandle;
#define APP_LVGL_PAGE_INVALID 0UL

/** @brief generation-safe page-owned timer handle；业务层不直接持有 LVGL timer 裸指针。 */
typedef uint32_t AppLVGL_TimerHandle;
#define APP_LVGL_TIMER_INVALID 0UL

typedef enum {
    APP_LVGL_OK = 0U,
    APP_LVGL_DEFERRED,
    APP_LVGL_ERROR_NOT_INITIALIZED,
    APP_LVGL_ERROR_PORT_NOT_READY,
    APP_LVGL_ERROR_ARGUMENT,
    APP_LVGL_ERROR_NO_CONTEXT,
    APP_LVGL_ERROR_GENERATION_EXHAUSTED,
    APP_LVGL_ERROR_ROOT_CREATE,
    APP_LVGL_ERROR_BUILD,
    APP_LVGL_ERROR_TIMER_CAPACITY,
    APP_LVGL_ERROR_OBJECT_OUTSIDE_PAGE,
    APP_LVGL_ERROR_TREE_DEPTH,
    APP_LVGL_ERROR_LIFECYCLE,
    APP_LVGL_ERROR_TIMER_HANDLE,
    APP_LVGL_ERROR_TIMER_CREATE,
    APP_LVGL_ERROR_ANIMATION_START
} AppLVGL_Status;

/**
 * @brief 页面构建回调。
 * @param page 当前 generation-safe page handle；可直接传给 `AppLVGL_TimerCreate()` / `AppLVGL_AnimStartObject()`。
 * @param root 本页面独占 root；普通 widget 都应创建在该 root 子树内。
 * @param user_data `AppLVGL_PageCreate()` 传入的业务指针。
 * @return 1=构建成功；0=构建失败，本层会安全回收已创建对象/owner。
 */
typedef uint8_t (*AppLVGL_PageBuildCallback)(AppLVGL_PageHandle page, lv_obj_t *root, void *user_data);

/** @brief page-owned timer 回调；只暴露稳定 SDK handle，不暴露 `lv_timer_t *`。 */
typedef void (*AppLVGL_TimerCallback)(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer, void *user_data);

typedef struct {
    AppLVGL_Status last_error;             /**< 最近一次 SDK 错误；成功调用不会抹掉历史错误。 */
    uint32_t pages_opened;                 /**< 成功创建并构建完成的页面次数。 */
    uint32_t pages_closed;                 /**< 已在安全点完成 teardown 的页面次数。 */
    uint32_t pages_active;                 /**< 当前占用 PageContext pool 的页面数。 */
    uint32_t close_deferred;               /**< 首次锁存页面关闭请求并交给主循环安全点处理的次数。 */
    uint32_t build_failures;               /**< 页面 build callback 返回失败的次数。 */
    uint32_t root_create_failures;         /**< LVGL root 分配失败次数。 */
    uint32_t external_root_deletes;        /**< 页面 root/其父树被外部删除的次数；属于 lifecycle violation，SDK 仍会在安全点回收 timer/context。 */
    uint32_t timers_created;               /**< 通过本层成功创建的 page-owned timer 数。 */
    uint32_t timers_deleted;               /**< SDK 主动删除的 page-owned timer 数。 */
    uint32_t timer_capacity_rejects;       /**< 单页 timer 槽耗尽而拒绝创建的次数。 */
    uint32_t timer_delete_deferred;        /**< timer callback/handler 内提出删除，延迟到安全点执行的次数。 */
    uint32_t animations_started;           /**< 通过本层成功启动的对象动画次数。 */
    uint32_t animation_owner_rejects;      /**< 动画对象不属于页面 root 子树而拒绝启动的次数。 */
    uint32_t teardown_anim_deletes;        /**< teardown 中逐对象执行 `lv_anim_delete(obj,NULL)` 的累计命中数。 */
    uint32_t teardown_verify_failures;     /**< teardown 后仍发现 live animation 引用的次数。非零属于长稳致命证据。 */
    uint32_t tree_depth_failures;          /**< 页面对象树深度超过安全上限而拒绝释放的次数。 */
    uint32_t lifecycle_failures;           /**< 无法证明安全 teardown 的累计次数；App 长稳门禁会停止喂狗。 */
    uint32_t generation_exhaustions;        /**< page/timer generation 达到编码上限后拒绝继续复用槽位的次数；宁可拒绝也不允许 ABA。 */
} AppLVGL_Stats;

/** @brief 初始化页面 SDK 固定 pool；由 `App_Init()` 在 `LVGL_Port_Init()` 后调用。 */
void AppLVGL_Init(void);

/** @brief 最常见的“全屏+无 user_data”页面一行创建入口；widget/style 仍全部使用标准 LVGL API。 */
#define APP_LVGL_PAGE_CREATE(name, build) AppLVGL_PageCreate((name), NULL, (build), NULL)

/**
 * @brief 创建一个全尺寸普通 LVGL 页面并执行 build callback。
 * @param name 页面短名，会复制到 PageContext 内部固定数组，可传临时字符串。
 * @param parent 页面父对象；NULL 时使用 `lv_screen_active()`。父对象必须活到 `AppLVGL_PageClose*()` 完成；切屏/删除父树前先关闭页面。
 * @param build 页面构建回调；不能为空。
 * @param user_data 业务自定义指针，本层只借用不释放。
 * @return 成功返回非零 generation-safe handle；失败返回 `APP_LVGL_PAGE_INVALID`。
 * @note 内部 PageContext 来自固定静态 pool，不使用 malloc；关闭后自动归还。旧 handle 在槽位复用后仍保持无效。
 */
AppLVGL_PageHandle AppLVGL_PageCreate(const char *name, lv_obj_t *parent,
                                      AppLVGL_PageBuildCallback build, void *user_data);

/**
 * @brief 请求关闭页面；公开入口始终只锁存请求，不在调用者栈上直接释放 LVGL 对象。
 * @details 始终返回 `APP_LVGL_DEFERRED`（有效页面），由 `App_Run()` 内部安全点服务完成。
 *          因此按钮/event/timer/同步 `lv_obj_send_event()` 或普通业务代码都可使用同一入口，不需要判断 callback 上下文。
 */
AppLVGL_Status AppLVGL_PageClose(AppLVGL_PageHandle page);

/** @return 1=handle 当前仍对应一个可继续创建 owner/widget 的活动页面；0=stale/关闭中/冻结/外部已删 root。 */
uint8_t AppLVGL_PageIsValid(AppLVGL_PageHandle page);

/**
 * @brief 更适合业务成员变量的关闭入口：关闭请求一旦被接受，就立即把调用者 handle 置 `APP_LVGL_PAGE_INVALID`。
 * @details `*page==INVALID` 时幂等返回 OK。真正 teardown 仍在后续 `App_Run()` 内部安全点执行；若届时生命周期门禁失败，
 *          页面会被 SDK 冻结并由全局 stats/IWDG guard 取证，业务层不应继续持有或重试操作该页面。
 */
AppLVGL_Status AppLVGL_PageCloseRef(AppLVGL_PageHandle *page);

/**
 * @brief 返回页面 root；页面已关闭/外部删除时返回 NULL。
 * @warning root 由 PageContext 拥有。业务可以在其子树创建/修改标准 LVGL widget，但不要直接 `lv_obj_delete(root)`，也不要先删除仍拥有该页面的 parent/screen；关闭页面统一调用 `AppLVGL_PageClose*()`。
 */
lv_obj_t *AppLVGL_PageGetRoot(AppLVGL_PageHandle page);

/** @brief 返回 `PageCreate()` 传入的 user_data；无效 page 返回 NULL。 */
void *AppLVGL_PageGetUserData(AppLVGL_PageHandle page);

/** @brief 返回页面稳定短名；无效 page 返回空字符串。 */
const char *AppLVGL_PageGetName(AppLVGL_PageHandle page);

/**
 * @brief 创建 page-owned LVGL timer。
 * @details SDK 内部创建 `lv_timer_t` 并设置 `auto_delete=false`；业务层只持有 generation-safe handle。
 *          finite repeat count 结束后 timer 只 pause，页面 teardown 时统一释放，因此不会把 allocator 裸指针泄漏给页面。
 */
AppLVGL_TimerHandle AppLVGL_TimerCreate(AppLVGL_PageHandle page, AppLVGL_TimerCallback callback,
                                         uint32_t period_ms, void *user_data);

/** @brief 提前删除 page-owned timer；旧 handle 在槽位复用后仍保持无效。 */
AppLVGL_Status AppLVGL_TimerDelete(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer);

/** @brief 修改 page-owned timer 周期；period_ms 必须非零。 */
AppLVGL_Status AppLVGL_TimerSetPeriod(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer, uint32_t period_ms);

/** @brief 设置剩余执行次数；语义与 LVGL 9.5 `lv_timer_set_repeat_count()` 相同。 */
AppLVGL_Status AppLVGL_TimerSetRepeatCount(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer, int32_t repeat_count);

/** @brief 暂停/恢复/立即 ready 一个 page-owned timer。 */
AppLVGL_Status AppLVGL_TimerPause(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer);
AppLVGL_Status AppLVGL_TimerResume(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer);
AppLVGL_Status AppLVGL_TimerReady(AppLVGL_PageHandle page, AppLVGL_TimerHandle timer);

/**
 * @brief 以 page-owned 方式启动安全对象动画。
 * @param page 页面 owner。
 * @param obj 必须属于 `page` 的 root 子树；否则拒绝启动。
 * @param anim_template 调用者提供的动画模板；SDK 会复制模板，不修改调用者对象。
 * @param exec_cb 标准 `lv_anim_exec_xcb_t` 对象动画回调。
 * @return `APP_LVGL_OK` 表示成功；不会向业务层返回可能自然失效的 `lv_anim_t *`。
 * @details 为保证 teardown 可证明，SDK 不会浅拷贝调用者的 `lv_anim_t` 内部运行状态，而是从 `lv_anim_init()`
 *          重新构造并保留 values/duration/delay/path/reverse/repeat/early-apply/user_data 等普通配置；
 *          `custom_exec_cb`、`start/get_value/completed/deleted` 以及可选 ext-data/free callback 都不会继承。
 *          对象 owner 判定沿 parent 链最多检查 `APP_LVGL_MAX_TREE_DEPTH` 层；异常过深/循环 parent 链 fail closed，避免损坏对象树把 owner 检查拖入死循环。
 *          `anim_template` 必须是初始化后尚未 `lv_anim_start()` 且 duration 必须大于0的模板。需要这些高级生命周期回调的代码不属于
 *          “自动 owner”安全合同，应单独设计页面级状态机，而不是把 raw lifecycle callback 挂到 SDK page 对象。
 */
AppLVGL_Status AppLVGL_AnimStartObject(AppLVGL_PageHandle page, lv_obj_t *obj,
                                        const lv_anim_t *anim_template, lv_anim_exec_xcb_t exec_cb);

/** @brief 常见线性对象动画便捷入口；自动继承相同的 page-owned 生命周期合同。 */
AppLVGL_Status AppLVGL_AnimStartSimple(AppLVGL_PageHandle page, lv_obj_t *obj,
                                        lv_anim_exec_xcb_t exec_cb, int32_t start_value, int32_t end_value,
                                        uint32_t duration_ms, uint32_t repeat_count);

/**
 * @note 页面关闭和延迟 timer 删除由 App 主循环在固定安全点自动推进；普通页面没有也不需要公开 Service API。
 *       这是刻意的接口收敛：同步 LVGL event callback 内不能通过误调用 Service 把 teardown 拉回当前 callback 栈。
 */

/** @brief 取得 SDK 诊断快照。 */
void AppLVGL_GetStats(AppLVGL_Stats *out_stats);

/** @brief 状态码稳定英文短名，便于 UART 日志。 */
const char *AppLVGL_GetStatusName(AppLVGL_Status status);

#ifdef __cplusplus
}
#endif

#endif
