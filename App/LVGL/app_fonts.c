/**
 * @file app_fonts.c
 * @brief W25Q64/HAS2 AFN1 font loader and LVGL adapter.
 */
#include "app_fonts.h"

#include "bsp_memory.h"
#include <limits.h>
#include <stddef.h>
#include <string.h>

APP_ASSET_CACHE_DEFINE(s_font_ui14_cache, LVGL_FONT_UI_14);
APP_ASSET_CACHE_DEFINE(s_font_ui18_cache, LVGL_FONT_UI_18);
APP_ASSET_CACHE_DEFINE(s_font_ui24_cache, LVGL_FONT_UI_24);

typedef struct {
    AppFontId id;
    BoardAsset_Id asset_id;
    AppAssetCache *cache;
    AppAssetView view;
    lv_font_t font;
    const uint8_t *asset;
    uint32_t asset_size;
    uint32_t records_offset;
    uint32_t bitmap_offset;
    uint16_t glyph_count;
    uint16_t expected_px;
    uint8_t ready;
} AppFontRuntime;

static AppFontRuntime s_fonts[APP_FONT_COUNT];
static AppFonts_Stats s_stats;
static uint8_t s_runtime_bound;

static uint16_t app_font_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8U));
}

static int16_t app_font_lei16(const uint8_t *p)
{
    return (int16_t)app_font_le16(p);
}

static uint32_t app_font_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8U) |
           ((uint32_t)p[2] << 16U) |
           ((uint32_t)p[3] << 24U);
}

static uint8_t app_font_u32_add_ok(uint32_t a, uint32_t b, uint32_t *out)
{
    if (out == NULL || a > (UINT32_MAX - b)) return 0U;
    *out = a + b;
    return 1U;
}

static uint8_t app_font_u32_mul_ok(uint32_t a, uint32_t b, uint32_t *out)
{
    if (out == NULL || (a != 0U && b > (UINT32_MAX / a))) return 0U;
    *out = a * b;
    return 1U;
}

#define APP_FONT_AFN1_GLYPH_COUNT 97U

/** @brief AFN1 V1 固定字符集：ASCII 0x20..0x7E、U+00B0、U+2022。 */
static uint8_t app_font_expected_codepoint(uint32_t index, uint32_t *out_codepoint)
{
    if (out_codepoint == NULL || index >= APP_FONT_AFN1_GLYPH_COUNT) return 0U;
    if (index < 95U) *out_codepoint = 0x20UL + index;
    else if (index == 95U) *out_codepoint = 0x00B0UL;
    else *out_codepoint = 0x2022UL;
    return 1U;
}

static const uint8_t *app_font_record(const AppFontRuntime *rt, uint32_t index)
{
    uint32_t rel;
    uint32_t off;
    if (rt == NULL || index >= rt->glyph_count) return NULL;
    if (!app_font_u32_mul_ok(index, APP_FONT_AFN1_RECORD_BYTES, &rel) ||
        !app_font_u32_add_ok(rt->records_offset, rel, &off) ||
        off > rt->asset_size || APP_FONT_AFN1_RECORD_BYTES > (rt->asset_size - off))
        return NULL;
    return rt->asset + off;
}

static int32_t app_font_find_glyph(const AppFontRuntime *rt, uint32_t codepoint)
{
    uint32_t lo = 0U;
    uint32_t hi;
    if (rt == NULL || rt->glyph_count == 0U) return -1;
    hi = rt->glyph_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1U);
        const uint8_t *r = app_font_record(rt, mid);
        uint32_t cp;
        if (r == NULL) return -1;
        cp = app_font_le32(r + 0U);
        if (cp < codepoint) lo = mid + 1U;
        else hi = mid;
    }
    if (lo >= rt->glyph_count) return -1;
    {
        const uint8_t *r = app_font_record(rt, lo);
        if (r == NULL || app_font_le32(r + 0U) != codepoint) return -1;
    }
    return (int32_t)lo;
}

static uint8_t app_font_runtime_current(const AppFontRuntime *rt)
{
    if (rt == NULL || !rt->ready || rt->asset == NULL || rt->asset_size == 0U) return 0U;
    return AppAssets_IsViewCurrent(&rt->view);
}

static bool app_font_get_glyph_dsc_cb(const lv_font_t *font, lv_font_glyph_dsc_t *out,
                                      uint32_t letter, uint32_t letter_next)
{
    const AppFontRuntime *rt;
    const uint8_t *r;
    int32_t index;
    (void)letter_next;
    if (font == NULL || out == NULL) return false;
    rt = (const AppFontRuntime *)font->dsc;
    if (!app_font_runtime_current(rt)) return false;
    index = app_font_find_glyph(rt, letter);
    if (index < 0) return false;
    r = app_font_record(rt, (uint32_t)index);
    if (r == NULL) return false;

    out->adv_w = app_font_le16(r + 8U);
    out->box_w = app_font_le16(r + 10U);
    out->box_h = app_font_le16(r + 12U);
    out->ofs_x = app_font_lei16(r + 14U);
    out->ofs_y = app_font_lei16(r + 16U);
    out->stride = app_font_le16(r + 18U);
    out->format = LV_FONT_GLYPH_FORMAT_A8;
    out->is_placeholder = 0U;
    out->req_raw_bitmap = 0U;
    out->gid.index = (uint32_t)index;
    return true;
}

static const void *app_font_get_bitmap_cb(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    const AppFontRuntime *rt;
    const uint8_t *r;
    uint32_t rel;
    uint32_t off;
    uint32_t bytes;
    (void)draw_buf;
    if (g_dsc == NULL || g_dsc->resolved_font == NULL) return NULL;
    rt = (const AppFontRuntime *)g_dsc->resolved_font->dsc;
    if (!app_font_runtime_current(rt) || g_dsc->gid.index >= rt->glyph_count) return NULL;
    r = app_font_record(rt, g_dsc->gid.index);
    if (r == NULL) return NULL;
    rel = app_font_le32(r + 4U);
    if (!app_font_u32_mul_ok((uint32_t)app_font_le16(r + 18U),
                             (uint32_t)app_font_le16(r + 12U), &bytes) ||
        !app_font_u32_add_ok(rt->bitmap_offset, rel, &off) ||
        off > rt->asset_size || bytes > (rt->asset_size - off))
        return NULL;
    return rt->asset + off;
}

static uint8_t app_font_validate_and_publish(AppFontRuntime *rt, const AppAssetView *view)
{
    const uint8_t *p;
    uint32_t records_bytes;
    uint32_t records_end;
    uint32_t total_bytes;
    uint32_t canonical_bitmap_offset;
    uint32_t bitmap_cursor = 0U;
    uint32_t i;
    uint16_t glyph_count;
    uint16_t pixel_size;
    uint16_t line_height;
    int16_t base_line;

    if (rt == NULL || view == NULL || view->data == NULL || view->size < APP_FONT_AFN1_HEADER_BYTES)
        return 0U;
    p = (const uint8_t *)view->data;
    if (app_font_le32(p + 0U) != APP_FONT_AFN1_MAGIC ||
        app_font_le16(p + 4U) != APP_FONT_AFN1_VERSION ||
        app_font_le16(p + 6U) != APP_FONT_AFN1_HEADER_BYTES ||
        app_font_le16(p + 8U) != APP_FONT_AFN1_RECORD_BYTES ||
        p[18U] != APP_FONT_AFN1_BPP || p[19U] != 0U)
        return 0U;

    glyph_count = app_font_le16(p + 10U);
    pixel_size = app_font_le16(p + 12U);
    line_height = app_font_le16(p + 14U);
    base_line = app_font_lei16(p + 16U);
    rt->records_offset = app_font_le32(p + 20U);
    rt->bitmap_offset = app_font_le32(p + 24U);
    total_bytes = app_font_le32(p + 28U);
    if (glyph_count != APP_FONT_AFN1_GLYPH_COUNT || pixel_size != rt->expected_px ||
        line_height == 0U || line_height > (uint16_t)INT16_MAX ||
        base_line < 0 || base_line >= (int16_t)line_height ||
        total_bytes != view->size || rt->records_offset != APP_FONT_AFN1_HEADER_BYTES ||
        !app_font_u32_mul_ok((uint32_t)glyph_count, APP_FONT_AFN1_RECORD_BYTES, &records_bytes) ||
        !app_font_u32_add_ok(rt->records_offset, records_bytes, &records_end) ||
        !app_font_u32_add_ok(records_end, 3U, &canonical_bitmap_offset))
        return 0U;
    canonical_bitmap_offset &= ~3UL;
    if (rt->bitmap_offset != canonical_bitmap_offset || rt->bitmap_offset > total_bytes)
        return 0U;

    rt->asset = p;
    rt->asset_size = view->size;
    rt->glyph_count = glyph_count;
    for (i = 0U; i < glyph_count; ++i) {
        const uint8_t *r = app_font_record(rt, i);
        uint32_t cp;
        uint32_t expected_cp;
        uint32_t bitmap_rel;
        uint32_t bitmap_bytes;
        uint32_t bitmap_abs;
        uint16_t adv;
        uint16_t w;
        uint16_t h;
        uint16_t stride;
        if (r == NULL) return 0U;
        cp = app_font_le32(r + 0U);
        bitmap_rel = app_font_le32(r + 4U);
        adv = app_font_le16(r + 8U);
        w = app_font_le16(r + 10U);
        h = app_font_le16(r + 12U);
        stride = app_font_le16(r + 18U);
        if (!app_font_expected_codepoint(i, &expected_cp) || cp != expected_cp || adv == 0U ||
            ((w == 0U || h == 0U) ? (w != 0U || h != 0U || stride != 0U) : (stride < w)) ||
            !app_font_u32_mul_ok((uint32_t)stride, (uint32_t)h, &bitmap_bytes) ||
            bitmap_rel != bitmap_cursor ||
            !app_font_u32_add_ok(rt->bitmap_offset, bitmap_rel, &bitmap_abs) ||
            bitmap_abs > total_bytes || bitmap_bytes > (total_bytes - bitmap_abs) ||
            !app_font_u32_add_ok(bitmap_cursor, bitmap_bytes, &bitmap_cursor))
            return 0U;
    }
    if (bitmap_cursor != (total_bytes - rt->bitmap_offset)) return 0U;

    rt->view = *view;
    rt->font.line_height = (int32_t)line_height;
    rt->font.base_line = (int32_t)base_line;
    rt->ready = 1U;
    return 1U;
}

static void app_fonts_bind_runtime(void)
{
    uint32_t i;
    if (!s_runtime_bound) {
        memset(s_fonts, 0, sizeof(s_fonts));
        s_fonts[APP_FONT_UI_14].id = APP_FONT_UI_14;
        s_fonts[APP_FONT_UI_14].asset_id = BOARD_ASSET_LVGL_FONT_UI_14;
        s_fonts[APP_FONT_UI_14].cache = &s_font_ui14_cache;
        s_fonts[APP_FONT_UI_14].expected_px = 14U;
        s_fonts[APP_FONT_UI_18].id = APP_FONT_UI_18;
        s_fonts[APP_FONT_UI_18].asset_id = BOARD_ASSET_LVGL_FONT_UI_18;
        s_fonts[APP_FONT_UI_18].cache = &s_font_ui18_cache;
        s_fonts[APP_FONT_UI_18].expected_px = 18U;
        s_fonts[APP_FONT_UI_24].id = APP_FONT_UI_24;
        s_fonts[APP_FONT_UI_24].asset_id = BOARD_ASSET_LVGL_FONT_UI_24;
        s_fonts[APP_FONT_UI_24].cache = &s_font_ui24_cache;
        s_fonts[APP_FONT_UI_24].expected_px = 24U;
        for (i = 0U; i < APP_FONT_COUNT; ++i) {
            s_fonts[i].font.get_glyph_dsc = app_font_get_glyph_dsc_cb;
            s_fonts[i].font.get_glyph_bitmap = app_font_get_bitmap_cb;
            s_fonts[i].font.release_glyph = NULL;
            s_fonts[i].font.subpx = LV_FONT_SUBPX_NONE;
            s_fonts[i].font.kerning = LV_FONT_KERNING_NONE;
            s_fonts[i].font.static_bitmap = 1U;
            s_fonts[i].font.underline_position = -2;
            s_fonts[i].font.underline_thickness = 1;
            s_fonts[i].font.dsc = &s_fonts[i];
            s_fonts[i].font.fallback = lv_font_get_default();
            s_fonts[i].font.user_data = NULL;
        }
        s_runtime_bound = 1U;
    }

    /* 只撤销 payload publication，不清空 lv_font_t callback skeleton。这样若运行期 Reload 后
     * 新字体加载失败，已经持有本 font 指针的 LVGL 对象也只会走 fallback，而不会跳 NULL callback。 */
    for (i = 0U; i < APP_FONT_COUNT; ++i) {
        memset(&s_fonts[i].view, 0, sizeof(s_fonts[i].view));
        s_fonts[i].asset = NULL;
        s_fonts[i].asset_size = 0U;
        s_fonts[i].records_offset = 0U;
        s_fonts[i].bitmap_offset = 0U;
        s_fonts[i].glyph_count = 0U;
        s_fonts[i].ready = 0U;
    }
}

uint8_t AppFonts_Init(void)
{
    uint32_t i;
    uint8_t ready_count = 0U;
    ++s_stats.init_calls;
    app_fonts_bind_runtime();
    if (!BoardAssets_IsPackageReady()) {
        s_stats.last_error = APP_FONTS_ERROR_PACKAGE;
        s_stats.ready_count = 0U;
        s_stats.all_ready = 0U;
        return 0U;
    }

    for (i = 0U; i < APP_FONT_COUNT; ++i) {
        AppAssetView view;
        BoardAssets_Status st = AppAssets_EnsureView(s_fonts[i].cache, &view);
        if (st != BOARD_ASSETS_OK) {
            ++s_stats.load_failures;
            s_stats.last_error = APP_FONTS_ERROR_ASSET;
            continue;
        }
        if (!app_font_validate_and_publish(&s_fonts[i], &view)) {
            ++s_stats.format_failures;
            s_stats.last_error = APP_FONTS_ERROR_FORMAT;
            AppAssets_InvalidateCache(s_fonts[i].cache);
            continue;
        }
        ++s_stats.publishes;
        ++ready_count;
    }
    s_stats.ready_count = ready_count;
    s_stats.all_ready = (uint8_t)(ready_count == APP_FONT_COUNT);
    if (s_stats.all_ready) s_stats.last_error = APP_FONTS_OK;
    return s_stats.all_ready;
}

uint8_t AppFonts_IsReady(AppFontId id)
{
    AppFontRuntime *rt;
    if ((uint32_t)id >= APP_FONT_COUNT) return 0U;
    rt = &s_fonts[id];
    if (!app_font_runtime_current(rt)) {
        if (rt->ready) {
            rt->ready = 0U;
            ++s_stats.stale_rejects;
            s_stats.last_error = APP_FONTS_ERROR_STALE;
        }
        return 0U;
    }
    return 1U;
}

const lv_font_t *AppFonts_Get(AppFontId id)
{
    if (!AppFonts_IsReady(id)) return NULL;
    return &s_fonts[id].font;
}

const char *AppFonts_GetName(AppFontId id)
{
    switch (id) {
    case APP_FONT_UI_14: return "UI14";
    case APP_FONT_UI_18: return "UI18";
    case APP_FONT_UI_24: return "UI24";
    default: return "UNKNOWN";
    }
}

void AppFonts_GetStats(AppFonts_Stats *out_stats)
{
    uint32_t i;
    uint8_t ready_count = 0U;
    if (out_stats == NULL) return;

    /* 统计快照必须反映当前 HAS2 generation/cache epoch，不能只复用上一次 Init 的 ready_count。
     * 这里仅做 O(1) identity 检查，不读 QSPI，也不改变 stale_rejects 诊断计数。 */
    for (i = 0U; i < APP_FONT_COUNT; ++i) {
        if (app_font_runtime_current(&s_fonts[i])) ++ready_count;
    }
    s_stats.ready_count = ready_count;
    s_stats.all_ready = (uint8_t)(ready_count == APP_FONT_COUNT);
    *out_stats = s_stats;
}

#if BOARD_ASSETS_FACTORY_ENABLED
#include "generated/app_fonts_factory_data.inc"
_Static_assert(APP_FONT_UI_14_FACTORY_BYTES == BOARD_ASSETS_LVGL_FONT_UI14_BYTES, "UI14 factory size/catalog mismatch");
_Static_assert(APP_FONT_UI_18_FACTORY_BYTES == BOARD_ASSETS_LVGL_FONT_UI18_BYTES, "UI18 factory size/catalog mismatch");
_Static_assert(APP_FONT_UI_24_FACTORY_BYTES == BOARD_ASSETS_LVGL_FONT_UI24_BYTES, "UI24 factory size/catalog mismatch");
#endif

const void *AppFonts_GetFactoryAssetData(BoardAsset_Id id)
{
#if BOARD_ASSETS_FACTORY_ENABLED
    switch (id) {
    case BOARD_ASSET_LVGL_FONT_UI_14: return s_app_font_ui_14_factory;
    case BOARD_ASSET_LVGL_FONT_UI_18: return s_app_font_ui_18_factory;
    case BOARD_ASSET_LVGL_FONT_UI_24: return s_app_font_ui_24_factory;
    default: return NULL;
    }
#else
    (void)id;
    return NULL;
#endif
}
