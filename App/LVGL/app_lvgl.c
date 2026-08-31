/**
 * @file app_lvgl.c
 * @brief 普通业务页面的 LVGL 生命周期薄 SDK；只封装 owner，不改变 Production Port 性能路径。
 */
#include "app_lvgl_internal.h"
#include "lvgl_port.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct AppLVGL_PageContext AppLVGL_PageContext;

typedef struct {
    lv_timer_t *timer;
    AppLVGL_TimerCallback callback;
    void *user_data;
    AppLVGL_PageHandle page_handle;
    uint32_t generation;
    uint8_t delete_pending;
} AppLVGL_TimerSlot;

struct AppLVGL_PageContext {
    lv_obj_t *root;
    void *user_data;
    AppLVGL_TimerSlot timers[APP_LVGL_MAX_TIMERS_PER_PAGE];
    char name[APP_LVGL_PAGE_NAME_BYTES];
    uint8_t allocated;
    uint8_t active;
    uint8_t building;
    uint8_t built;
    uint8_t close_pending;
    uint8_t teardown_blocked;
    uint8_t sdk_delete_in_progress;
    uint8_t callback_guard_depth;
    uint32_t generation;
};

#define APP_LVGL_HANDLE_SLOT_BITS       4U
#define APP_LVGL_HANDLE_SLOT_MASK       ((1UL << APP_LVGL_HANDLE_SLOT_BITS) - 1UL)
#define APP_LVGL_HANDLE_GEN_MASK        0x0FFFFFFFUL
#define APP_LVGL_TIMER_SLOT_BITS        5U
#define APP_LVGL_TIMER_SLOT_MASK        ((1UL << APP_LVGL_TIMER_SLOT_BITS) - 1UL)
#define APP_LVGL_TIMER_GEN_MASK         0x07FFFFFFUL

static AppLVGL_PageContext s_pages[APP_LVGL_MAX_PAGES];
static AppLVGL_Stats s_stats;
static uint8_t s_initialized;
static uint32_t s_generation_counter;
static uint32_t s_timer_generation_counter;

static void app_lvgl_note_error(AppLVGL_Status status)
{
    if (status != APP_LVGL_OK && status != APP_LVGL_DEFERRED) s_stats.last_error = status;
}

/**
 * @brief 追加并验证一个对象 event descriptor 已真实发布到 LVGL event array。
 * @return 1=event count 增加 1 且新尾项等于返回 descriptor；0=任一步失败。
 * @details LVGL 9.5 `lv_event_add()` 不传播底层 `lv_array_push_back()` 的失败，仅检查
 *          `lv_obj_add_event_cb()!=NULL` 在极低内存场景下可能误判“observer 已安装”。
 *          Page root 的 DELETE observer 是 owner 正确性的必要条件，因此必须做发布后置验证。
 */
static uint8_t app_lvgl_add_event_checked(lv_obj_t *obj, lv_event_cb_t cb, lv_event_code_t filter, void *user_data)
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

static uint8_t app_lvgl_context_valid(const AppLVGL_PageContext *page)
{
    uintptr_t p;
    uintptr_t first = (uintptr_t)&s_pages[0];
    uintptr_t end = (uintptr_t)&s_pages[APP_LVGL_MAX_PAGES];

    if (page == NULL) return 0U;
    p = (uintptr_t)page;
    if (p < first || p >= end) return 0U;
    if (((p - first) % sizeof(s_pages[0])) != 0U) return 0U;
    return page->allocated;
}

static AppLVGL_PageHandle app_lvgl_make_handle(const AppLVGL_PageContext *page)
{
    uint32_t slot;
    if (!app_lvgl_context_valid(page) || page->generation == 0U) return APP_LVGL_PAGE_INVALID;
    slot = (uint32_t)(page - &s_pages[0]);
    return (AppLVGL_PageHandle)((page->generation << APP_LVGL_HANDLE_SLOT_BITS) | (slot + 1U));
}

static AppLVGL_PageContext *app_lvgl_get_context(AppLVGL_PageHandle handle)
{
    uint32_t slot_code;
    uint32_t generation;
    AppLVGL_PageContext *page;

    if (handle == APP_LVGL_PAGE_INVALID) return NULL;
    slot_code = handle & APP_LVGL_HANDLE_SLOT_MASK;
    generation = (handle >> APP_LVGL_HANDLE_SLOT_BITS) & APP_LVGL_HANDLE_GEN_MASK;
    if (slot_code == 0U || slot_code > APP_LVGL_MAX_PAGES || generation == 0U) return NULL;
    page = &s_pages[slot_code - 1U];
    if (!page->allocated || page->generation != generation) return NULL;
    return page;
}

static AppLVGL_PageContext *app_lvgl_alloc_context(AppLVGL_Status *out_status)
{
    uint32_t i;
    AppLVGL_PageContext *free_page = NULL;

    if (out_status != NULL) *out_status = APP_LVGL_OK;
    for (i = 0U; i < APP_LVGL_MAX_PAGES; ++i) {
        if (!s_pages[i].allocated) {
            free_page = &s_pages[i];
            break;
        }
    }
    if (free_page == NULL) {
        if (out_status != NULL) *out_status = APP_LVGL_ERROR_NO_CONTEXT;
        return NULL;
    }

    /* generation 永不回绕。理论上耗尽 28-bit 代数后宁可拒绝创建，也不能让历史 handle ABA 复活。 */
    if (s_generation_counter >= APP_LVGL_HANDLE_GEN_MASK) {
        ++s_stats.generation_exhaustions;
        if (out_status != NULL) *out_status = APP_LVGL_ERROR_GENERATION_EXHAUSTED;
        return NULL;
    }

    memset(free_page, 0, sizeof(*free_page));
    ++s_generation_counter;
    free_page->generation = s_generation_counter;
    free_page->allocated = 1U;
    ++s_stats.pages_active;
    return free_page;
}

static void app_lvgl_release_context(AppLVGL_PageContext *page)
{
    if (page == NULL || !page->allocated) return;
    memset(page, 0, sizeof(*page));
    if (s_stats.pages_active != 0U) --s_stats.pages_active;
}

static AppLVGL_TimerHandle app_lvgl_make_timer_handle(const AppLVGL_PageContext *page, uint32_t slot_index)
{
    const AppLVGL_TimerSlot *slot;
    if (!app_lvgl_context_valid(page) || slot_index >= APP_LVGL_MAX_TIMERS_PER_PAGE) return APP_LVGL_TIMER_INVALID;
    slot = &page->timers[slot_index];
    if (slot->timer == NULL || slot->generation == 0U || slot->page_handle != app_lvgl_make_handle(page))
        return APP_LVGL_TIMER_INVALID;
    return (AppLVGL_TimerHandle)((slot->generation << APP_LVGL_TIMER_SLOT_BITS) | (slot_index + 1U));
}

static AppLVGL_TimerSlot *app_lvgl_get_timer_slot(AppLVGL_PageContext *page, AppLVGL_TimerHandle handle)
{
    uint32_t slot_code;
    uint32_t generation;
    AppLVGL_TimerSlot *slot;

    if (!app_lvgl_context_valid(page) || handle == APP_LVGL_TIMER_INVALID) return NULL;
    slot_code = handle & APP_LVGL_TIMER_SLOT_MASK;
    generation = (handle >> APP_LVGL_TIMER_SLOT_BITS) & APP_LVGL_TIMER_GEN_MASK;
    if (slot_code == 0U || slot_code > APP_LVGL_MAX_TIMERS_PER_PAGE || generation == 0U) return NULL;
    slot = &page->timers[slot_code - 1U];
    if (slot->timer == NULL || slot->generation != generation || slot->page_handle != app_lvgl_make_handle(page)) return NULL;
    return slot;
}


static AppLVGL_PageContext *app_lvgl_find_timer_slot_owner(const AppLVGL_TimerSlot *slot, uint32_t *out_index)
{
    uintptr_t p;
    uint32_t i;
    if (out_index != NULL) *out_index = 0U;
    if (slot == NULL) return NULL;
    p = (uintptr_t)slot;
    for (i = 0U; i < APP_LVGL_MAX_PAGES; ++i) {
        uintptr_t first = (uintptr_t)&s_pages[i].timers[0];
        uintptr_t end = (uintptr_t)&s_pages[i].timers[APP_LVGL_MAX_TIMERS_PER_PAGE];
        if (p >= first && p < end && ((p - first) % sizeof(AppLVGL_TimerSlot)) == 0U) {
            if (out_index != NULL) *out_index = (uint32_t)((p - first) / sizeof(AppLVGL_TimerSlot));
            return &s_pages[i];
        }
    }
    return NULL;
}

static void app_lvgl_delete_timer_slot(AppLVGL_TimerSlot *slot)
{
    lv_timer_t *timer;
    if (slot == NULL || slot->timer == NULL) return;
    timer = slot->timer;
    slot->timer = NULL;
    slot->callback = NULL;
    slot->user_data = NULL;
    slot->page_handle = APP_LVGL_PAGE_INVALID;
    slot->generation = 0U;
    slot->delete_pending = 0U;
    lv_timer_delete(timer);
    ++s_stats.timers_deleted;
}

static void app_lvgl_delete_all_timers(AppLVGL_PageContext *page)
{
    uint32_t i;
    if (page == NULL) return;
    for (i = 0U; i < APP_LVGL_MAX_TIMERS_PER_PAGE; ++i) app_lvgl_delete_timer_slot(&page->timers[i]);
}

static void app_lvgl_timer_trampoline(lv_timer_t *timer)
{
    AppLVGL_TimerSlot *slot;
    AppLVGL_PageContext *page;
    AppLVGL_TimerCallback callback;
    AppLVGL_PageHandle page_handle;
    AppLVGL_TimerHandle timer_handle;
    void *user_data;
    uint32_t slot_index;

    if (timer == NULL) return;
    slot = (AppLVGL_TimerSlot *)lv_timer_get_user_data(timer);
    page = app_lvgl_find_timer_slot_owner(slot, &slot_index);
    if (page == NULL || !page->allocated) return;
    if (slot->timer != timer || slot->generation == 0U || slot->callback == NULL) return;
    page_handle = slot->page_handle;
    if (app_lvgl_get_context(page_handle) != page) return;
    timer_handle = app_lvgl_make_timer_handle(page, slot_index);
    if (timer_handle == APP_LVGL_TIMER_INVALID || slot->delete_pending || page->close_pending || page->teardown_blocked) return;

    /* callback 可能请求 PageClose/TimerDelete；因此所有 SDK 内部字段都在调用前快照，callback 返回后不再解引用 slot。 */
    callback = slot->callback;
    user_data = slot->user_data;
    callback(page_handle, timer_handle, user_data);
}

static uint8_t app_lvgl_obj_belongs_to_page(const AppLVGL_PageContext *page, lv_obj_t *obj)
{
    lv_obj_t *it = obj;
    uint32_t hops = 0U;

    if (page == NULL || page->root == NULL || obj == NULL) return 0U;
    while (it != NULL) {
        if (it == page->root) return 1U;
        /* 与 teardown 的树深合同保持一致。正常 LVGL parent 链必然有界；若对象树异常、未来扩展
         * 超出 SDK 上限，或内存破坏形成 parent cycle，则必须 fail closed，不能在 owner 判定里永久循环。 */
        if (hops >= APP_LVGL_MAX_TREE_DEPTH) return 0U;
        it = lv_obj_get_parent(it);
        ++hops;
    }
    return 0U;
}

/**
 * @brief 子树动画解绑；深度超限立即拒绝继续向更深层递归，调用方也绝不会释放对象树。
 */
static uint8_t app_lvgl_detach_tree_animations(lv_obj_t *obj, uint32_t depth)
{
    uint32_t i;
    uint32_t child_count;

    if (obj == NULL) return 1U;
    if (depth > APP_LVGL_MAX_TREE_DEPTH) return 0U;

    child_count = lv_obj_get_child_count(obj);
    for (i = 0U; i < child_count; ++i) {
        lv_obj_t *child = lv_obj_get_child(obj, (int32_t)i);
        if (child != NULL && !app_lvgl_detach_tree_animations(child, depth + 1U)) return 0U;
    }
    if (lv_anim_delete(obj, NULL)) ++s_stats.teardown_anim_deletes;
    return 1U;
}

/** @brief teardown 后置条件：本页面整棵对象树不允许再存在以 widget 地址为 var 的 live animation。 */
static uint8_t app_lvgl_tree_has_live_animation(lv_obj_t *obj, uint32_t depth, uint8_t *depth_ok)
{
    uint32_t i;
    uint32_t child_count;

    if (obj == NULL) return 0U;
    if (depth > APP_LVGL_MAX_TREE_DEPTH) {
        if (depth_ok != NULL) *depth_ok = 0U;
        return 1U;
    }
    if (lv_anim_get(obj, NULL) != NULL) return 1U;

    child_count = lv_obj_get_child_count(obj);
    for (i = 0U; i < child_count; ++i) {
        lv_obj_t *child = lv_obj_get_child(obj, (int32_t)i);
        if (child != NULL && app_lvgl_tree_has_live_animation(child, depth + 1U, depth_ok)) return 1U;
    }
    return 0U;
}

static void app_lvgl_root_delete_event(lv_event_t *event)
{
    AppLVGL_PageContext *page = (AppLVGL_PageContext *)lv_event_get_user_data(event);
    lv_obj_t *target = lv_event_get_target_obj(event);

    if (!app_lvgl_context_valid(page) || target == NULL || target != page->root) return;
    /* SDK 自己的安全点删除仍会正常派发 LV_EVENT_DELETE。用 owner 状态区分它，而不是在删除前
     * 动态 remove event callback；这样 page root 的 event-list 从创建到销毁都不再发生无必要的缩容/realloc。 */
    if (page->sdk_delete_in_progress) return;
    /* 外部直接删除 root 时 LVGL 自己会递归删除 widget；这里只把指针失效并等待安全点清 timer/context，
     * 不在 DELETE event 内再递归释放任何 LVGL owner。 */
    page->root = NULL;
    page->active = 0U;
    page->close_pending = 1U;
    ++s_stats.external_root_deletes;
    /* raw root/父树删除绕过了 SDK 在安全点执行的 animation detach + post-verify，
     * DELETE event 已经无法取消本次 LVGL 删除，因此必须把它记录为 lifecycle violation。
     * 后续安全点仍负责回收 timer/context；App 长稳 guard 会停止喂狗并保留故障证据。 */
    ++s_stats.lifecycle_failures;
    app_lvgl_note_error(APP_LVGL_ERROR_LIFECYCLE);
}

static AppLVGL_Status app_lvgl_close_at_safe_point(AppLVGL_PageContext *page)
{
    uint8_t depth_ok = 1U;

    if (!app_lvgl_context_valid(page)) return APP_LVGL_ERROR_ARGUMENT;
    if (page->teardown_blocked) return APP_LVGL_ERROR_LIFECYCLE;
    if (page->building || page->callback_guard_depth != 0U) {
        page->close_pending = 1U;
        ++s_stats.close_deferred;
        return APP_LVGL_DEFERRED;
    }
    if (LVGL_Port_IsTimerHandlerActive()) {
        page->close_pending = 1U;
        ++s_stats.close_deferred;
        return APP_LVGL_DEFERRED;
    }

    page->close_pending = 0U;
    app_lvgl_delete_all_timers(page);

    if (page->root != NULL) {
        if (!app_lvgl_detach_tree_animations(page->root, 0U)) {
            page->teardown_blocked = 1U;
            ++s_stats.tree_depth_failures;
            ++s_stats.lifecycle_failures;
            app_lvgl_note_error(APP_LVGL_ERROR_TREE_DEPTH);
            return APP_LVGL_ERROR_TREE_DEPTH;
        }
        if (app_lvgl_tree_has_live_animation(page->root, 0U, &depth_ok)) {
            page->teardown_blocked = 1U;
            if (!depth_ok) ++s_stats.tree_depth_failures;
            ++s_stats.teardown_verify_failures;
            ++s_stats.lifecycle_failures;
            app_lvgl_note_error(depth_ok ? APP_LVGL_ERROR_LIFECYCLE : APP_LVGL_ERROR_TREE_DEPTH);
            return depth_ok ? APP_LVGL_ERROR_LIFECYCLE : APP_LVGL_ERROR_TREE_DEPTH;
        }

        /* 不在删除前修改 event array。observer 常驻到对象销毁；sdk_delete_in_progress 让 DELETE callback
         * 能区分正常 SDK teardown 与业务绕过 owner 的 external delete。 */
        page->sdk_delete_in_progress = 1U;
        lv_obj_delete(page->root);
        page->root = NULL;
        page->sdk_delete_in_progress = 0U;
    }

    if (page->built) ++s_stats.pages_closed;
    app_lvgl_release_context(page);
    return APP_LVGL_OK;
}

void AppLVGL_Init(void)
{
    /* App_Init() 正常只调用一次；重复调用必须保持幂等，绝不能 memset 掉仍在使用的 PageContext，
     * 否则会把 live LVGL root/timer 变成无人拥有的泄漏对象。 */
    if (s_initialized) return;
    memset(s_pages, 0, sizeof(s_pages));
    memset(&s_stats, 0, sizeof(s_stats));
    s_initialized = 1U;
}

AppLVGL_PageHandle AppLVGL_PageCreate(const char *name, lv_obj_t *parent,
                                      AppLVGL_PageBuildCallback build, void *user_data)
{
    AppLVGL_PageContext *page;
    AppLVGL_PageHandle handle;
    AppLVGL_Status alloc_status = APP_LVGL_OK;
    lv_obj_t *root;
    int32_t width;
    int32_t height;

    if (!s_initialized) {
        app_lvgl_note_error(APP_LVGL_ERROR_NOT_INITIALIZED);
        return APP_LVGL_PAGE_INVALID;
    }
    if (!LVGL_Port_IsProductionReady()) {
        /* 普通页面 SDK 的承诺是“自动继承 Production Port 已验证收益”；Port 仅初始化但生产合同未就绪时
         * 宁可拒绝新页面，也不让开发者误以为当前运行在已验证的性能/ownership 环境。 */
        app_lvgl_note_error(APP_LVGL_ERROR_PORT_NOT_READY);
        return APP_LVGL_PAGE_INVALID;
    }
    if (build == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_PAGE_INVALID;
    }
    if (parent == NULL) parent = lv_screen_active();
    if (parent == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_PAGE_INVALID;
    }

    page = app_lvgl_alloc_context(&alloc_status);
    if (page == NULL) {
        app_lvgl_note_error((alloc_status != APP_LVGL_OK) ? alloc_status : APP_LVGL_ERROR_NO_CONTEXT);
        return APP_LVGL_PAGE_INVALID;
    }

    handle = app_lvgl_make_handle(page);
    if (handle == APP_LVGL_PAGE_INVALID) {
        app_lvgl_note_error(APP_LVGL_ERROR_NO_CONTEXT);
        app_lvgl_release_context(page);
        return APP_LVGL_PAGE_INVALID;
    }

    page->user_data = user_data;
    if (name != NULL) {
        strncpy(page->name, name, APP_LVGL_PAGE_NAME_BYTES - 1U);
        page->name[APP_LVGL_PAGE_NAME_BYTES - 1U] = '\0';
    }

    root = lv_obj_create(parent);
    if (root == NULL) {
        ++s_stats.root_create_failures;
        app_lvgl_note_error(APP_LVGL_ERROR_ROOT_CREATE);
        app_lvgl_release_context(page);
        return APP_LVGL_PAGE_INVALID;
    }
    page->root = root;
    page->active = 1U;
    if (!app_lvgl_add_event_checked(root, app_lvgl_root_delete_event, LV_EVENT_DELETE, page)) {
        /* 没有 DELETE observer 就无法证明 page owner 生命周期；把它视为“root 无法安全建立”而不是
         * 继续暴露一个看似成功、实际上可以被外部删除后留下 stale context/timer 的页面。 */
        ++s_stats.root_create_failures;
        app_lvgl_note_error(APP_LVGL_ERROR_ROOT_CREATE);
        page->root = NULL;
        page->active = 0U;
        lv_obj_delete(root);
        app_lvgl_release_context(page);
        return APP_LVGL_PAGE_INVALID;
    }

    /* 页面 root 默认铺满父对象内容区，但不替业务设置背景/布局；开发者仍可完全使用标准 LVGL style/layout API。 */
    lv_obj_update_layout(parent);
    width = lv_obj_get_content_width(parent);
    height = lv_obj_get_content_height(parent);
    if (width <= 0) width = lv_obj_get_width(parent);
    if (height <= 0) height = lv_obj_get_height(parent);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_size(root, width, height);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_radius(root, 0, 0);

    page->building = 1U;
    if (!build(handle, root, user_data)) {
        page->building = 0U;
        ++s_stats.build_failures;
        app_lvgl_note_error(APP_LVGL_ERROR_BUILD);
        page->close_pending = 1U;
        /* 不在 PageCreate 调用栈里直接 free：PageCreate 本身也可能来自同步 LVGL event callback。 */
        return APP_LVGL_PAGE_INVALID;
    }
    page->building = 0U;
    page->built = 1U;
    ++s_stats.pages_opened;

    /* build callback 里允许提出“创建后立即关闭”；即使当前 handler 不活跃，也统一等 App 固定安全点释放。 */
    if (page->close_pending || page->root == NULL || !page->active) return APP_LVGL_PAGE_INVALID;

    return handle;
}

AppLVGL_Status AppLVGL_PageClose(AppLVGL_PageHandle handle)
{
    AppLVGL_PageContext *page;
    if (!s_initialized) {
        app_lvgl_note_error(APP_LVGL_ERROR_NOT_INITIALIZED);
        return APP_LVGL_ERROR_NOT_INITIALIZED;
    }
    page = app_lvgl_get_context(handle);
    if (page == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_ERROR_ARGUMENT;
    }

    /*
     * 公开关闭入口永远只锁存，不在调用者栈上直接 lv_obj_delete()。
     * 原因不仅是 lv_timer_handler()：业务也可能通过 lv_obj_send_event() 在 handler 外同步进入 event callback，
     * 单靠“handler active”无法可靠识别所有 LVGL callback 上下文。统一交给 App_Run() 固定安全点释放，
     * 页面开发者就不需要判断自己来自按钮、timer、同步 event 还是普通主循环代码。
     */
    if (!page->close_pending) ++s_stats.close_deferred;
    page->close_pending = 1U;
    return APP_LVGL_DEFERRED;
}

uint8_t AppLVGL_PageIsValid(AppLVGL_PageHandle handle)
{
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);
    if (page == NULL || !page->active || page->root == NULL || page->close_pending || page->teardown_blocked) return 0U;
    return 1U;
}

AppLVGL_Status AppLVGL_PageCloseRef(AppLVGL_PageHandle *handle)
{
    AppLVGL_Status status;
    if (handle == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_ERROR_ARGUMENT;
    }
    if (*handle == APP_LVGL_PAGE_INVALID) return APP_LVGL_OK;
    status = AppLVGL_PageClose(*handle);
    if (status == APP_LVGL_OK || status == APP_LVGL_DEFERRED) *handle = APP_LVGL_PAGE_INVALID;
    return status;
}

lv_obj_t *AppLVGL_PageGetRoot(AppLVGL_PageHandle handle)
{
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);
    if (page == NULL || page->close_pending || page->teardown_blocked) return NULL;
    return page->root;
}

void *AppLVGL_PageGetUserData(AppLVGL_PageHandle handle)
{
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);
    return (page != NULL) ? page->user_data : NULL;
}

const char *AppLVGL_PageGetName(AppLVGL_PageHandle handle)
{
    static const char empty[] = "";
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);
    return (page != NULL) ? page->name : empty;
}

AppLVGL_TimerHandle AppLVGL_TimerCreate(AppLVGL_PageHandle handle, AppLVGL_TimerCallback callback,
                                         uint32_t period_ms, void *user_data)
{
    uint32_t i;
    AppLVGL_TimerSlot *slot;
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);

    if (page == NULL || !page->active || callback == NULL || period_ms == 0U) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_TIMER_INVALID;
    }
    if (page->close_pending || page->teardown_blocked) {
        app_lvgl_note_error(APP_LVGL_ERROR_LIFECYCLE);
        return APP_LVGL_TIMER_INVALID;
    }

    for (i = 0U; i < APP_LVGL_MAX_TIMERS_PER_PAGE; ++i) {
        if (page->timers[i].timer == NULL) break;
    }
    if (i >= APP_LVGL_MAX_TIMERS_PER_PAGE) {
        ++s_stats.timer_capacity_rejects;
        app_lvgl_note_error(APP_LVGL_ERROR_TIMER_CAPACITY);
        return APP_LVGL_TIMER_INVALID;
    }

    slot = &page->timers[i];
    /* timer handle 同样不允许 generation 回绕后复活历史句柄。27-bit 用尽时安全拒绝新 timer。 */
    if (s_timer_generation_counter >= APP_LVGL_TIMER_GEN_MASK) {
        ++s_stats.generation_exhaustions;
        app_lvgl_note_error(APP_LVGL_ERROR_GENERATION_EXHAUSTED);
        return APP_LVGL_TIMER_INVALID;
    }
    memset(slot, 0, sizeof(*slot));
    ++s_timer_generation_counter;
    slot->generation = s_timer_generation_counter;
    slot->page_handle = handle;
    slot->callback = callback;
    slot->user_data = user_data;
    slot->timer = lv_timer_create(app_lvgl_timer_trampoline, period_ms, slot);
    if (slot->timer == NULL) {
        memset(slot, 0, sizeof(*slot));
        app_lvgl_note_error(APP_LVGL_ERROR_TIMER_CREATE);
        return APP_LVGL_TIMER_INVALID;
    }

    /* finite repeat count 归零时只 pause，不由 LVGL 自动 free；所有权始终由 PageContext 持有。 */
    lv_timer_set_auto_delete(slot->timer, false);
    ++s_stats.timers_created;
    return app_lvgl_make_timer_handle(page, i);
}

AppLVGL_Status AppLVGL_TimerDelete(AppLVGL_PageHandle handle, AppLVGL_TimerHandle timer_handle)
{
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);
    AppLVGL_TimerSlot *slot;
    if (page == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_ERROR_ARGUMENT;
    }
    slot = app_lvgl_get_timer_slot(page, timer_handle);
    if (slot == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_TIMER_HANDLE);
        return APP_LVGL_ERROR_TIMER_HANDLE;
    }
    if (LVGL_Port_IsTimerHandlerActive()) {
        if (!slot->delete_pending) ++s_stats.timer_delete_deferred;
        slot->delete_pending = 1U;
        lv_timer_pause(slot->timer);
        return APP_LVGL_DEFERRED;
    }
    app_lvgl_delete_timer_slot(slot);
    return APP_LVGL_OK;
}

static AppLVGL_TimerSlot *app_lvgl_require_timer(AppLVGL_PageHandle handle, AppLVGL_TimerHandle timer_handle,
                                                  AppLVGL_PageContext **out_page)
{
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);
    AppLVGL_TimerSlot *slot;
    if (out_page != NULL) *out_page = NULL;
    if (page == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return NULL;
    }
    slot = app_lvgl_get_timer_slot(page, timer_handle);
    if (slot == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_TIMER_HANDLE);
        return NULL;
    }
    if (page->close_pending || page->teardown_blocked || slot->delete_pending) {
        app_lvgl_note_error(APP_LVGL_ERROR_LIFECYCLE);
        return NULL;
    }
    if (out_page != NULL) *out_page = page;
    return slot;
}

AppLVGL_Status AppLVGL_TimerSetPeriod(AppLVGL_PageHandle page_handle, AppLVGL_TimerHandle timer_handle, uint32_t period_ms)
{
    AppLVGL_TimerSlot *slot;
    if (period_ms == 0U) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_ERROR_ARGUMENT;
    }
    slot = app_lvgl_require_timer(page_handle, timer_handle, NULL);
    if (slot == NULL) return s_stats.last_error;
    lv_timer_set_period(slot->timer, period_ms);
    return APP_LVGL_OK;
}

AppLVGL_Status AppLVGL_TimerSetRepeatCount(AppLVGL_PageHandle page_handle, AppLVGL_TimerHandle timer_handle, int32_t repeat_count)
{
    AppLVGL_TimerSlot *slot = app_lvgl_require_timer(page_handle, timer_handle, NULL);
    if (slot == NULL) return s_stats.last_error;
    lv_timer_set_repeat_count(slot->timer, repeat_count);
    return APP_LVGL_OK;
}

AppLVGL_Status AppLVGL_TimerPause(AppLVGL_PageHandle page_handle, AppLVGL_TimerHandle timer_handle)
{
    AppLVGL_TimerSlot *slot = app_lvgl_require_timer(page_handle, timer_handle, NULL);
    if (slot == NULL) return s_stats.last_error;
    lv_timer_pause(slot->timer);
    return APP_LVGL_OK;
}

AppLVGL_Status AppLVGL_TimerResume(AppLVGL_PageHandle page_handle, AppLVGL_TimerHandle timer_handle)
{
    AppLVGL_TimerSlot *slot = app_lvgl_require_timer(page_handle, timer_handle, NULL);
    if (slot == NULL) return s_stats.last_error;
    lv_timer_resume(slot->timer);
    return APP_LVGL_OK;
}

AppLVGL_Status AppLVGL_TimerReady(AppLVGL_PageHandle page_handle, AppLVGL_TimerHandle timer_handle)
{
    AppLVGL_TimerSlot *slot = app_lvgl_require_timer(page_handle, timer_handle, NULL);
    if (slot == NULL) return s_stats.last_error;
    lv_timer_ready(slot->timer);
    return APP_LVGL_OK;
}

AppLVGL_Status AppLVGL_AnimStartObject(AppLVGL_PageHandle handle, lv_obj_t *obj,
                                        const lv_anim_t *anim_template, lv_anim_exec_xcb_t exec_cb)
{
    lv_anim_t safe_anim;
    lv_anim_t *running;
    uint32_t delay_ms = 0U;
    AppLVGL_PageContext *page = app_lvgl_get_context(handle);

    if (page == NULL || !page->active || obj == NULL || anim_template == NULL || exec_cb == NULL ||
        anim_template->path_cb == NULL || anim_template->duration <= 0 || anim_template->act_time > 0) {
        /* `anim_template` 必须是 lv_anim_init() 后尚未 start 的模板。运行中的 lv_anim_t 带有
         * act_time/run_round 等内部状态，绝不能浅拷贝进 page-owned 安全动画。 */
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_ERROR_ARGUMENT;
    }
    if (page->close_pending || page->teardown_blocked) {
        app_lvgl_note_error(APP_LVGL_ERROR_LIFECYCLE);
        return APP_LVGL_ERROR_LIFECYCLE;
    }
    if (!app_lvgl_obj_belongs_to_page(page, obj)) {
        ++s_stats.animation_owner_rejects;
        app_lvgl_note_error(APP_LVGL_ERROR_OBJECT_OUTSIDE_PAGE);
        return APP_LVGL_ERROR_OBJECT_OUTSIDE_PAGE;
    }

    /* 不修改调用者模板，也不浅拷贝整个 lv_anim_t。LVGL 9.5 的结构里包含 custom_exec_cb、
     * lifecycle callback 以及 run_round/is_paused/start_cb_called 等内部状态；其中 custom_exec_cb
     * 会和 exec_cb 在同一 tick 同时执行。这里从干净 lv_anim_init() 重新构造，仅复制普通页面
     * 被允许表达的“数值/时间/path/reverse/repeat/early_apply/user_data”配置。这样调用者即使复用过
     * 一个带 custom/lifecycle callback 的模板，也不能绕过 SDK owner 合同。LV_USE_EXT_DATA 的外部
     * free callback 同样不会继承；需要这类高级生命周期语义时应设计独立页面状态机。 */
    if (anim_template->act_time < 0) {
        delay_ms = (uint32_t)(-(int64_t)anim_template->act_time);
    }
    lv_anim_init(&safe_anim);
    lv_anim_set_var(&safe_anim, obj);
    lv_anim_set_exec_cb(&safe_anim, exec_cb);
    lv_anim_set_custom_exec_cb(&safe_anim, NULL);
    lv_anim_set_values(&safe_anim, anim_template->start_value, anim_template->end_value);
    lv_anim_set_duration(&safe_anim, (uint32_t)anim_template->duration);
    lv_anim_set_delay(&safe_anim, delay_ms);
    lv_anim_set_path_cb(&safe_anim, anim_template->path_cb);
    safe_anim.parameter = anim_template->parameter;
    lv_anim_set_reverse_delay(&safe_anim, anim_template->reverse_delay);
    lv_anim_set_reverse_duration(&safe_anim, anim_template->reverse_duration);
    lv_anim_set_repeat_delay(&safe_anim, anim_template->repeat_delay);
    lv_anim_set_repeat_count(&safe_anim, anim_template->repeat_cnt);
    lv_anim_set_early_apply(&safe_anim, anim_template->early_apply != 0U);
    lv_anim_set_user_data(&safe_anim, anim_template->user_data);
    lv_anim_set_start_cb(&safe_anim, NULL);
    lv_anim_set_get_value_cb(&safe_anim, NULL);
    lv_anim_set_completed_cb(&safe_anim, NULL);
    lv_anim_set_deleted_cb(&safe_anim, NULL);

    /* early_apply 可能让 exec_cb 在 lv_anim_start() 内同步执行。期间 PageClose 必须只锁存，不能 free 本 context。 */
    if (page->callback_guard_depth == UINT8_MAX) {
        app_lvgl_note_error(APP_LVGL_ERROR_LIFECYCLE);
        return APP_LVGL_ERROR_LIFECYCLE;
    }
    ++page->callback_guard_depth;
    running = lv_anim_start(&safe_anim);
    --page->callback_guard_depth;

    if (running == NULL) {
        app_lvgl_note_error(APP_LVGL_ERROR_ANIMATION_START);
        return APP_LVGL_ERROR_ANIMATION_START;
    }
    ++s_stats.animations_started;

    if (page->close_pending || page->root == NULL || !page->active) {
        /* exec_cb 已返回不代表外层同步 event callback 已返回；仍只锁存，交给 App 固定安全点。 */
        return APP_LVGL_DEFERRED;
    }
    return APP_LVGL_OK;
}

AppLVGL_Status AppLVGL_AnimStartSimple(AppLVGL_PageHandle page, lv_obj_t *obj,
                                        lv_anim_exec_xcb_t exec_cb, int32_t start_value, int32_t end_value,
                                        uint32_t duration_ms, uint32_t repeat_count)
{
    lv_anim_t anim;
    if (duration_ms == 0U) {
        app_lvgl_note_error(APP_LVGL_ERROR_ARGUMENT);
        return APP_LVGL_ERROR_ARGUMENT;
    }
    lv_anim_init(&anim);
    lv_anim_set_values(&anim, start_value, end_value);
    lv_anim_set_duration(&anim, duration_ms);
    lv_anim_set_repeat_count(&anim, repeat_count);
    return AppLVGL_AnimStartObject(page, obj, &anim, exec_cb);
}

void AppLVGL_InternalServiceAtSafePoint(void)
{
    uint32_t i;
    if (!s_initialized || LVGL_Port_IsTimerHandlerActive()) return;

    for (i = 0U; i < APP_LVGL_MAX_PAGES; ++i) {
        uint32_t t;
        AppLVGL_PageContext *page = &s_pages[i];
        if (!page->allocated) continue;
        if (page->close_pending && !page->teardown_blocked) {
            AppLVGL_Status status = app_lvgl_close_at_safe_point(page);
            if (status != APP_LVGL_OK && status != APP_LVGL_DEFERRED) app_lvgl_note_error(status);
            continue;
        }
        for (t = 0U; t < APP_LVGL_MAX_TIMERS_PER_PAGE; ++t) {
            if (page->timers[t].timer != NULL && page->timers[t].delete_pending)
                app_lvgl_delete_timer_slot(&page->timers[t]);
        }
    }
}

void AppLVGL_GetStats(AppLVGL_Stats *out_stats)
{
    if (out_stats == NULL) return;
    *out_stats = s_stats;
}

const char *AppLVGL_GetStatusName(AppLVGL_Status status)
{
    switch (status) {
    case APP_LVGL_OK:                        return "OK";
    case APP_LVGL_DEFERRED:                  return "DEFERRED";
    case APP_LVGL_ERROR_NOT_INITIALIZED:     return "NOT_INITIALIZED";
    case APP_LVGL_ERROR_PORT_NOT_READY:      return "PORT_NOT_READY";
    case APP_LVGL_ERROR_ARGUMENT:            return "ARGUMENT";
    case APP_LVGL_ERROR_NO_CONTEXT:          return "NO_CONTEXT";
    case APP_LVGL_ERROR_GENERATION_EXHAUSTED: return "GENERATION_EXHAUSTED";
    case APP_LVGL_ERROR_ROOT_CREATE:         return "ROOT_CREATE";
    case APP_LVGL_ERROR_BUILD:               return "BUILD";
    case APP_LVGL_ERROR_TIMER_CAPACITY:      return "TIMER_CAPACITY";
    case APP_LVGL_ERROR_OBJECT_OUTSIDE_PAGE: return "OBJECT_OUTSIDE_PAGE";
    case APP_LVGL_ERROR_TREE_DEPTH:          return "TREE_DEPTH";
    case APP_LVGL_ERROR_LIFECYCLE:           return "LIFECYCLE";
    case APP_LVGL_ERROR_TIMER_HANDLE:         return "TIMER_HANDLE";
    case APP_LVGL_ERROR_TIMER_CREATE:         return "TIMER_CREATE";
    case APP_LVGL_ERROR_ANIMATION_START:      return "ANIMATION_START";
    default:                                  return "UNKNOWN";
    }
}
