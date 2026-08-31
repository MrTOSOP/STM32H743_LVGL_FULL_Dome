#ifndef APP_FONTS_H
#define APP_FONTS_H

/**
 * @file app_fonts.h
 * @brief W25Q64/HAS2 backed LVGL UI font SDK.
 *
 * @details
 * Font payloads are stored in W25Q64 as portable AFN1 resources. `AppFonts_Init()`
 * loads them once through AppAssets into WB SDRAM, validates the on-wire layout plus
 * the fixed pixel-size/codepoint ABI, and publishes normal `lv_font_t` objects.
 * LVGL glyph hot paths never touch QSPI.
 *
 * Ordinary pages should only use `AppFonts_Get()` and standard LVGL style APIs;
 * they must not know HAS2 offsets, W25Q64 geometry, or the AFN1 binary layout.
 */

#include "app_assets.h"
#include "lvgl.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_FONT_AFN1_MAGIC        0x314E4641UL /* little-endian bytes: AFN1 */
#define APP_FONT_AFN1_VERSION      1U
#define APP_FONT_AFN1_HEADER_BYTES 32U
#define APP_FONT_AFN1_RECORD_BYTES 20U
#define APP_FONT_AFN1_BPP          8U

typedef enum {
    APP_FONT_UI_14 = 0U,
    APP_FONT_UI_18,
    APP_FONT_UI_24,
    APP_FONT_COUNT
} AppFontId;

typedef enum {
    APP_FONTS_OK = 0U,
    APP_FONTS_ERROR_ARGUMENT,
    APP_FONTS_ERROR_PACKAGE,
    APP_FONTS_ERROR_ASSET,
    APP_FONTS_ERROR_FORMAT,
    APP_FONTS_ERROR_STALE
} AppFonts_Status;

typedef struct {
    AppFonts_Status last_error;
    uint32_t init_calls;
    uint32_t publishes; /**< 成功把已验证 AFN1 view 发布为 lv_font_t 的次数；不等于 QSPI 物理读取次数。 */
    uint32_t load_failures;
    uint32_t format_failures;
    uint32_t stale_rejects;
    uint8_t ready_count;
    uint8_t all_ready;
    uint8_t reserved[2];
} AppFonts_Stats;

/**
 * @brief Prepare all currently defined UI fonts from W25Q64/HAS2 into SDRAM.
 * @return 1 when every required AppFont is ready, 0 otherwise.
 * @note Safe to call repeatedly. Current AppAssets caches are reused O(1); after a
 *       BoardAssets generation change stale font caches are reloaded automatically.
 */
uint8_t AppFonts_Init(void);

/** @brief Return a ready LVGL font, or NULL when the asset is unavailable/stale. */
const lv_font_t *AppFonts_Get(AppFontId id);

/** @brief Test whether a font still belongs to the current HAS2 generation. */
uint8_t AppFonts_IsReady(AppFontId id);

/** @brief Stable short name for diagnostics. */
const char *AppFonts_GetName(AppFontId id);

/** @brief Snapshot font SDK diagnostics. */
void AppFonts_GetStats(AppFonts_Stats *out_stats);

/**
 * @brief Factory-only payload source hook used by the package owner.
 * @details Production builds return NULL and do not contain the generated bitmap
 *          arrays in internal MCU Flash. Factory builds compile the arrays only long
 *          enough to provision W25Q64, after which the macro is removed again.
 */
const void *AppFonts_GetFactoryAssetData(BoardAsset_Id id);

#ifdef __cplusplus
}
#endif

#endif
