/**
 * @file board_assets.c
 * @brief W25Q64 HAS2 资源目录、自动 offset 布局、CRC 校验和工厂首刷实现。
 */
#include "board_assets.h"

#include <stddef.h>
#include <string.h>

#define BOARD_ASSETS_LEGACY_FONT_OFFSET 0x001000UL
#define BOARD_ASSETS_LEGACY_FLAG_FONT6X12 (1UL << 0)

/** @brief R9 初版 HAS1 头，仅用于平滑读取旧字体包；新工厂首刷永远写 HAS2。 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t header_bytes;
    uint32_t total_bytes;
    uint32_t font_offset;
    uint32_t font_bytes;
    uint32_t font_crc32;
    uint32_t flags;
} BoardAssets_LegacyHeader;

/** @brief 当前固件认可的冷资源 catalog；由 board_assets.h 的唯一 X-macro 声明自动展开。 */
static const BoardAssets_CatalogInfo s_catalog[] = {
#define BOARD_ASSETS_DECLARE_CATALOG(symbol, id, format, size, alignment, flags) \
    { BOARD_ASSET_##symbol, #symbol, (uint32_t)(format), (uint32_t)(size), (uint32_t)(alignment), (uint32_t)(flags) },
    BOARD_ASSETS_CATALOG(BOARD_ASSETS_DECLARE_CATALOG)
#undef BOARD_ASSETS_DECLARE_CATALOG
};

static uint8_t s_font_6x12_cache[BOARD_ASSETS_FONT6X12_GLYPHS][BOARD_ASSETS_FONT6X12_ROWS];
static BoardAssets_Entry s_entries[BOARD_ASSETS_MAX_ENTRIES];
static BoardAssets_Header s_header;
static BoardAssets_Stats s_stats;
/* 与 s_stats 分离，避免误重复 BoardAssets_Init() 的 memset 让旧 hot cache identity 倒退并假匹配。 */
static uint32_t s_generation;

/* 外部资源不可用时仍保证空格和问号可画。 */
static const uint8_t s_fallback_space[BOARD_ASSETS_FONT6X12_ROWS] =
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U};
static const uint8_t s_fallback_question[BOARD_ASSETS_FONT6X12_ROWS] =
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x08U,0x04U,0x04U,0x00U,0x04U,0x00U,0x00U};

_Static_assert(sizeof(BoardAssets_Header) == 32U, "BoardAssets_Header must remain 32 bytes");
_Static_assert(sizeof(BoardAssets_Entry) == 24U, "BoardAssets_Entry must remain 24 bytes");
_Static_assert(sizeof(BoardAssets_LegacyHeader) == 32U, "legacy header must remain 32 bytes");
_Static_assert(sizeof(s_font_6x12_cache) == BOARD_ASSETS_FONT6X12_BYTES, "font cache size mismatch");
_Static_assert((sizeof(s_catalog) / sizeof(s_catalog[0])) == BOARD_ASSETS_CATALOG_COUNT, "asset catalog count mismatch");
_Static_assert(BOARD_ASSETS_CATALOG_COUNT <= BOARD_ASSETS_MAX_ENTRIES, "asset catalog exceeds directory capacity");
_Static_assert((sizeof(BoardAssets_Header) + BOARD_ASSETS_MAX_ENTRIES * sizeof(BoardAssets_Entry)) <= BOARD_ASSETS_METADATA_BYTES,
               "asset directory must fit metadata sector");
_Static_assert(BOARD_ASSETS_DATA_START >= (BOARD_ASSETS_METADATA_OFFSET + BOARD_ASSETS_METADATA_BYTES),
               "asset data must start after metadata sector");
_Static_assert((BOARD_ASSETS_DATA_START & (BSP_W25Q64_SECTOR_SIZE - 1UL)) == 0UL,
               "asset data start must be sector aligned");
_Static_assert(BOARD_ASSETS_SELFTEST_SECTOR > BOARD_ASSETS_DATA_START,
               "self-test sector must stay above production asset region");
_Static_assert((BOARD_ASSETS_SELFTEST_SECTOR & (BSP_W25Q64_SECTOR_SIZE - 1UL)) == 0UL,
               "self-test sector must be sector aligned");
_Static_assert((BOARD_ASSETS_SELFTEST_SECTOR + BSP_W25Q64_SECTOR_SIZE) <= BSP_W25Q64_CAPACITY_BYTES,
               "self-test sector must fit W25Q64");

/** @brief IEEE CRC32 状态推进；传入/返回均为未取反的内部状态。 */
static uint32_t board_assets_crc32_update(uint32_t crc, const void *data, uint32_t length)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t i;
    uint32_t bit;
    for (i = 0U; i < length; ++i) {
        crc ^= p[i];
        for (bit = 0U; bit < 8U; ++bit) {
            crc = (crc >> 1U) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
        }
    }
    return crc;
}

static uint32_t board_assets_crc32(const void *data, uint32_t length)
{
    return ~board_assets_crc32_update(0xFFFFFFFFUL, data, length);
}

static uint8_t board_assets_alignment_valid(uint32_t alignment)
{
    return (uint8_t)(alignment >= BSP_W25Q64_PAGE_SIZE &&
                     (alignment & (alignment - 1UL)) == 0UL &&
                     (alignment & (BSP_W25Q64_PAGE_SIZE - 1UL)) == 0UL);
}

static uint8_t board_assets_align_up(uint32_t value, uint32_t alignment, uint32_t *out)
{
    uint32_t mask;
    if (out == NULL || !board_assets_alignment_valid(alignment)) return 0U;
    mask = alignment - 1UL;
    if (value > (0xFFFFFFFFUL - mask)) return 0U;
    *out = (value + mask) & ~mask;
    return 1U;
}

static const BoardAssets_CatalogInfo *board_assets_catalog_find(BoardAsset_Id id)
{
    uint32_t i;
    for (i = 0U; i < BOARD_ASSETS_CATALOG_COUNT; ++i) {
        if (s_catalog[i].id == id) return &s_catalog[i];
    }
    return NULL;
}

/** @brief 在任何 Flash 擦写之前验证人工 catalog 本身，尽早暴露重复 ID/非法大小/对齐/flags。 */
static BoardAssets_Status board_assets_validate_catalog(void)
{
    uint32_t i;
    uint32_t j;
    if (BOARD_ASSETS_CATALOG_COUNT == 0U || BOARD_ASSETS_CATALOG_COUNT > BOARD_ASSETS_MAX_ENTRIES)
        return BOARD_ASSETS_ERROR_CATALOG;
    for (i = 0U; i < BOARD_ASSETS_CATALOG_COUNT; ++i) {
        const BoardAssets_CatalogInfo *spec = &s_catalog[i];
        if (spec->id == BOARD_ASSET_NONE || spec->name == NULL || spec->name[0] == '\0' ||
            spec->format == BOARD_ASSET_FORMAT_NONE || spec->size == 0U ||
            !board_assets_alignment_valid(spec->alignment) ||
            (spec->flags & BOARD_ASSETS_ENTRY_FLAG_PRESENT) == 0U ||
            (spec->flags & ~BOARD_ASSETS_ENTRY_FLAG_KNOWN_MASK) != 0U)
            return BOARD_ASSETS_ERROR_CATALOG;
        for (j = i + 1U; j < BOARD_ASSETS_CATALOG_COUNT; ++j) {
            if (spec->id == s_catalog[j].id) return BOARD_ASSETS_ERROR_CATALOG;
        }
    }
    return BOARD_ASSETS_OK;
}

/**
 * @brief 仅根据 catalog 生成“全量资源”自动布局预览，不访问 W25Q64。
 * @details Factory 有可选资源缺源时可以跳过它们；当前六个生产资源均 REQUIRED，因此实际首刷与本预览一致。
 */
static BoardAssets_Status board_assets_plan_catalog(BoardAssets_Entry *entries, uint32_t entry_capacity,
                                                     uint32_t *out_count, uint32_t *out_end, uint32_t *out_erase_end)
{
    uint32_t i;
    uint32_t next_offset = BOARD_ASSETS_DATA_START;
    uint32_t erase_end;
    BoardAssets_Status status = board_assets_validate_catalog();
    if (status != BOARD_ASSETS_OK || entries == NULL || entry_capacity < BOARD_ASSETS_CATALOG_COUNT)
        return (status != BOARD_ASSETS_OK) ? status : BOARD_ASSETS_ERROR_CATALOG;

    memset(entries, 0, entry_capacity * sizeof(entries[0]));
    for (i = 0U; i < BOARD_ASSETS_CATALOG_COUNT; ++i) {
        uint32_t offset;
        const BoardAssets_CatalogInfo *spec = &s_catalog[i];
        if (!board_assets_align_up(next_offset, spec->alignment, &offset) ||
            offset < BOARD_ASSETS_DATA_START || offset >= BOARD_ASSETS_SELFTEST_SECTOR ||
            spec->size > (BOARD_ASSETS_SELFTEST_SECTOR - offset))
            return BOARD_ASSETS_ERROR_FACTORY_LAYOUT;
        entries[i].id = (uint32_t)spec->id;
        entries[i].format = spec->format;
        entries[i].offset = offset;
        entries[i].size = spec->size;
        entries[i].flags = spec->flags;
        next_offset = offset + spec->size;
    }
    if (!board_assets_align_up(next_offset, BSP_W25Q64_SECTOR_SIZE, &erase_end) ||
        erase_end > BOARD_ASSETS_SELFTEST_SECTOR)
        return BOARD_ASSETS_ERROR_FACTORY_LAYOUT;
    if (out_count != NULL) *out_count = BOARD_ASSETS_CATALOG_COUNT;
    if (out_end != NULL) *out_end = next_offset;
    if (out_erase_end != NULL) *out_erase_end = erase_end;
    return BOARD_ASSETS_OK;
}

/** @brief 更新无需访问 W25Q64 的 allocator 容量诊断；catalog 错误时保持 0 便于 status 识别。 */
static BoardAssets_Status board_assets_refresh_plan_stats(void)
{
    BoardAssets_Entry planned[BOARD_ASSETS_MAX_ENTRIES];
    uint32_t end = 0U;
    uint32_t erase_end = 0U;
    BoardAssets_Status status = board_assets_plan_catalog(planned, BOARD_ASSETS_MAX_ENTRIES, NULL, &end, &erase_end);
    s_stats.planned_package_bytes = 0U;
    s_stats.planned_erase_bytes = 0U;
    s_stats.free_bytes = 0U;
    if (status != BOARD_ASSETS_OK) return status;
    s_stats.planned_package_bytes = end;
    s_stats.planned_erase_bytes = erase_end;
    s_stats.free_bytes = BOARD_ASSETS_SELFTEST_SECTOR - end;
    return BOARD_ASSETS_OK;
}

static const BoardAssets_Entry *board_assets_find_entry(BoardAsset_Id id)
{
    uint32_t i;
    if (!s_stats.package_ready) return NULL;
    for (i = 0U; i < s_header.entry_count; ++i) {
        if (s_entries[i].id == (uint32_t)id) return &s_entries[i];
    }
    return NULL;
}

/** @brief manifest CRC 覆盖 header(其 crc 字段视为0) + 已发布 entries。 */
static uint32_t board_assets_manifest_crc(const BoardAssets_Header *header,
                                          const BoardAssets_Entry *entries)
{
    BoardAssets_Header tmp;
    uint32_t crc;
    if (header == NULL || entries == NULL) return 0U;
    tmp = *header;
    tmp.manifest_crc32 = 0U;
    crc = board_assets_crc32_update(0xFFFFFFFFUL, &tmp, sizeof(tmp));
    crc = board_assets_crc32_update(crc, entries, tmp.entry_count * sizeof(BoardAssets_Entry));
    return ~crc;
}

/** @brief 校验 HAS2 header/目录结构、已知资源 ABI、范围、对齐、互不重叠和 required catalog 完整性。 */
static BoardAssets_Status board_assets_validate_manifest(const BoardAssets_Header *h,
                                                         const BoardAssets_Entry *entries)
{
    uint32_t i;
    uint32_t j;

    if (h == NULL || entries == NULL) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (h->magic != BOARD_ASSETS_MAGIC || h->version != BOARD_ASSETS_VERSION) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (h->header_bytes != sizeof(BoardAssets_Header) || h->entry_bytes != sizeof(BoardAssets_Entry))
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (h->entry_count == 0U || h->entry_count > BOARD_ASSETS_MAX_ENTRIES)
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (h->flags != BOARD_ASSETS_MANIFEST_FLAG_COMPLETE) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (h->total_bytes <= BOARD_ASSETS_DATA_START || h->total_bytes > BOARD_ASSETS_SELFTEST_SECTOR)
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if ((h->header_bytes + h->entry_count * h->entry_bytes) > BOARD_ASSETS_METADATA_BYTES)
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (board_assets_manifest_crc(h, entries) != h->manifest_crc32) return BOARD_ASSETS_ERROR_MANIFEST_CRC;

    for (i = 0U; i < h->entry_count; ++i) {
        const BoardAssets_Entry *e = &entries[i];
        const BoardAssets_CatalogInfo *spec = board_assets_catalog_find((BoardAsset_Id)e->id);
        uint32_t end;
        uint32_t alignment = BOARD_ASSETS_DEFAULT_ALIGNMENT;

        if (e->id == BOARD_ASSET_NONE || e->size == 0U || e->format == BOARD_ASSET_FORMAT_NONE)
            return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        if ((e->flags & BOARD_ASSETS_ENTRY_FLAG_PRESENT) == 0U || (e->flags & ~BOARD_ASSETS_ENTRY_FLAG_KNOWN_MASK) != 0U)
            return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;

        if (spec != NULL) {
            if (e->format != spec->format || e->size != spec->size || e->flags != spec->flags)
                return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
            alignment = spec->alignment;
        } else if ((e->flags & BOARD_ASSETS_ENTRY_FLAG_REQUIRED) != 0U) {
            /* 新包若声明了本固件不认识的 required 资源，本固件不能假装满足该生产合同。 */
            return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        }

        if (!board_assets_alignment_valid(alignment) || e->offset < BOARD_ASSETS_DATA_START ||
            e->offset >= BOARD_ASSETS_SELFTEST_SECTOR || (e->offset & (alignment - 1UL)) != 0UL)
            return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        if (e->size > (BOARD_ASSETS_SELFTEST_SECTOR - e->offset)) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        end = e->offset + e->size;
        if (end > h->total_bytes || end > BOARD_ASSETS_SELFTEST_SECTOR) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    }

    /* 单项范围都已先证明不会溢出，再做 O(N^2) 的小目录重复/重叠检查。 */
    for (i = 0U; i < h->entry_count; ++i) {
        uint32_t end = entries[i].offset + entries[i].size;
        for (j = i + 1U; j < h->entry_count; ++j) {
            uint32_t other_end = entries[j].offset + entries[j].size;
            if (entries[i].id == entries[j].id) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
            if (!(end <= entries[j].offset || other_end <= entries[i].offset))
                return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        }
    }

    /* required 资源不靠手写 mask：直接按 catalog 扫描，未来 ID 超过31也不会引入位移 UB。 */
    for (i = 0U; i < BOARD_ASSETS_CATALOG_COUNT; ++i) {
        uint8_t found = 0U;
        if ((s_catalog[i].flags & BOARD_ASSETS_ENTRY_FLAG_REQUIRED) == 0U) continue;
        for (j = 0U; j < h->entry_count; ++j) {
            if (entries[j].id == (uint32_t)s_catalog[i].id) {
                found = 1U;
                break;
            }
        }
        if (!found) return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    }
    return BOARD_ASSETS_OK;
}

static void board_assets_clear_runtime_manifest(void)
{
    memset(&s_header, 0, sizeof(s_header));
    memset(s_entries, 0, sizeof(s_entries));
    s_stats.package_ready = 0U;
    s_stats.legacy_v1 = 0U;
    s_stats.asset_version = 0U;
    s_stats.manifest_crc32 = 0U;
    s_stats.package_bytes = 0U;
    s_stats.entry_count = 0U;
    s_stats.rot_atlas_present = 0U;
    s_stats.tile_atlas_present = 0U;
}

static BoardAssets_Status board_assets_load_manifest_v2(void)
{
    BoardAssets_Header h;
    BoardAssets_Entry entries[BOARD_ASSETS_MAX_ENTRIES];
    BoardAssets_Status status;

    memset(&h, 0, sizeof(h));
    memset(entries, 0, sizeof(entries));
    if (BSP_W25Q64_Read(BOARD_ASSETS_METADATA_OFFSET, &h, sizeof(h)) != BSP_W25Q64_OK)
        return BOARD_ASSETS_ERROR_MANIFEST_READ;
    if (h.magic != BOARD_ASSETS_MAGIC || h.version != BOARD_ASSETS_VERSION)
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (h.entry_count == 0U || h.entry_count > BOARD_ASSETS_MAX_ENTRIES ||
        h.header_bytes != sizeof(BoardAssets_Header) || h.entry_bytes != sizeof(BoardAssets_Entry))
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (BSP_W25Q64_Read(BOARD_ASSETS_METADATA_OFFSET + sizeof(BoardAssets_Header),
                        entries, h.entry_count * sizeof(BoardAssets_Entry)) != BSP_W25Q64_OK)
        return BOARD_ASSETS_ERROR_MANIFEST_READ;

    status = board_assets_validate_manifest(&h, entries);
    if (status != BOARD_ASSETS_OK) return status;

    s_header = h;
    memcpy(s_entries, entries, h.entry_count * sizeof(BoardAssets_Entry));
    s_stats.package_ready = 1U;
    s_stats.asset_version = h.version;
    s_stats.manifest_crc32 = h.manifest_crc32;
    s_stats.package_bytes = h.total_bytes;
    s_stats.entry_count = (uint16_t)h.entry_count;
    s_stats.rot_atlas_present = (uint8_t)(board_assets_find_entry(BOARD_ASSET_LVGL_ROT_ATLAS) != NULL);
    s_stats.tile_atlas_present = (uint8_t)(board_assets_find_entry(BOARD_ASSET_LVGL_TILE_ATLAS) != NULL);
    return BOARD_ASSETS_OK;
}

/** @brief 兼容读取 R9 初版 HAS1 字体-only 包；不会把它误标为完整生产资源包。 */
static BoardAssets_Status board_assets_load_legacy_font(void)
{
    BoardAssets_LegacyHeader h;
    uint32_t actual;
    memset(&h, 0, sizeof(h));
    if (BSP_W25Q64_Read(BOARD_ASSETS_METADATA_OFFSET, &h, sizeof(h)) != BSP_W25Q64_OK)
        return BOARD_ASSETS_ERROR_MANIFEST_READ;
    if (h.magic != BOARD_ASSETS_LEGACY_MAGIC || h.version != BOARD_ASSETS_LEGACY_VERSION ||
        h.header_bytes != sizeof(BoardAssets_LegacyHeader) ||
        (h.flags & BOARD_ASSETS_LEGACY_FLAG_FONT6X12) == 0U ||
        h.font_offset != BOARD_ASSETS_LEGACY_FONT_OFFSET || h.font_bytes != BOARD_ASSETS_FONT6X12_BYTES ||
        h.total_bytes < (h.font_offset + h.font_bytes) || h.total_bytes > BSP_W25Q64_CAPACITY_BYTES)
        return BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    if (BSP_W25Q64_Read(h.font_offset, s_font_6x12_cache, h.font_bytes) != BSP_W25Q64_OK)
        return BOARD_ASSETS_ERROR_ASSET_READ;
    ++s_stats.asset_reads;
    actual = board_assets_crc32(s_font_6x12_cache, h.font_bytes);
    s_stats.expected_font_crc32 = h.font_crc32;
    s_stats.actual_font_crc32 = actual;
    if (actual != h.font_crc32) {
        ++s_stats.asset_crc_failures;
        memset(s_font_6x12_cache, 0, sizeof(s_font_6x12_cache));
        return BOARD_ASSETS_ERROR_ASSET_CRC;
    }
    s_stats.legacy_v1 = 1U;
    s_stats.asset_version = h.version;
    s_stats.package_bytes = h.total_bytes;
    s_stats.font_ready = 1U;
    return BOARD_ASSETS_OK;
}

uint32_t BoardAssets_GetCatalogCount(void)
{
    return BOARD_ASSETS_CATALOG_COUNT;
}

uint8_t BoardAssets_GetCatalogInfo(uint32_t index, BoardAssets_CatalogInfo *out_info)
{
    if (out_info == NULL || index >= BOARD_ASSETS_CATALOG_COUNT) return 0U;
    *out_info = s_catalog[index];
    return 1U;
}

const char *BoardAssets_GetAssetName(BoardAsset_Id id)
{
    const BoardAssets_CatalogInfo *spec = board_assets_catalog_find(id);
    return (spec != NULL) ? spec->name : "unknown";
}

const char *BoardAssets_GetStatusName(BoardAssets_Status status)
{
    switch (status) {
    case BOARD_ASSETS_OK: return "OK";
    case BOARD_ASSETS_ERROR_QSPI: return "QSPI";
    case BOARD_ASSETS_ERROR_MANIFEST_READ: return "MANIFEST_READ";
    case BOARD_ASSETS_ERROR_MANIFEST_FORMAT: return "MANIFEST_FORMAT";
    case BOARD_ASSETS_ERROR_MANIFEST_CRC: return "MANIFEST_CRC";
    case BOARD_ASSETS_ERROR_ASSET_NOT_FOUND: return "ASSET_NOT_FOUND";
    case BOARD_ASSETS_ERROR_ASSET_SIZE: return "ASSET_SIZE";
    case BOARD_ASSETS_ERROR_ASSET_READ: return "ASSET_READ";
    case BOARD_ASSETS_ERROR_ASSET_CRC: return "ASSET_CRC";
    case BOARD_ASSETS_ERROR_FACTORY_DISABLED: return "FACTORY_DISABLED";
    case BOARD_ASSETS_ERROR_FACTORY_SOURCE: return "FACTORY_SOURCE";
    case BOARD_ASSETS_ERROR_FACTORY_LAYOUT: return "FACTORY_LAYOUT";
    case BOARD_ASSETS_ERROR_FACTORY_ERASE: return "FACTORY_ERASE";
    case BOARD_ASSETS_ERROR_FACTORY_WRITE: return "FACTORY_WRITE";
    case BOARD_ASSETS_ERROR_FACTORY_VERIFY: return "FACTORY_VERIFY";
    case BOARD_ASSETS_ERROR_CATALOG: return "CATALOG";
    case BOARD_ASSETS_ERROR_GENERATION: return "GENERATION";
    case BOARD_ASSETS_ERROR_ARGUMENT: return "ARGUMENT";
    default: return "UNKNOWN";
    }
}

uint8_t BoardAssets_GetEntry(BoardAsset_Id id, BoardAssets_Entry *out_entry)
{
    const BoardAssets_Entry *entry = board_assets_find_entry(id);
    if (entry == NULL || out_entry == NULL) return 0U;
    *out_entry = *entry;
    return 1U;
}

uint8_t BoardAssets_GetPlannedEntry(BoardAsset_Id id, BoardAssets_Entry *out_entry)
{
    BoardAssets_Entry planned[BOARD_ASSETS_MAX_ENTRIES];
    uint32_t count = 0U;
    uint32_t i;
    if (out_entry == NULL ||
        board_assets_plan_catalog(planned, BOARD_ASSETS_MAX_ENTRIES, &count, NULL, NULL) != BOARD_ASSETS_OK)
        return 0U;
    for (i = 0U; i < count; ++i) {
        if (planned[i].id == (uint32_t)id) {
            *out_entry = planned[i];
            out_entry->crc32 = 0U;
            return 1U;
        }
    }
    return 0U;
}

uint8_t BoardAssets_HasAsset(BoardAsset_Id id)
{
    return (uint8_t)(board_assets_find_entry(id) != NULL);
}

BoardAssets_Status BoardAssets_ReadAsset(BoardAsset_Id id, void *dst, uint32_t dst_bytes)
{
    const BoardAssets_Entry *entry;
    uint32_t actual;
    if (dst == NULL) {
        s_stats.last_error = BOARD_ASSETS_ERROR_ARGUMENT;
        return s_stats.last_error;
    }
    entry = board_assets_find_entry(id);
    if (entry == NULL) {
        s_stats.last_error = BOARD_ASSETS_ERROR_ASSET_NOT_FOUND;
        return s_stats.last_error;
    }
    if (dst_bytes < entry->size) {
        s_stats.last_error = BOARD_ASSETS_ERROR_ASSET_SIZE;
        return s_stats.last_error;
    }
    if (BSP_W25Q64_Read(entry->offset, dst, entry->size) != BSP_W25Q64_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_ASSET_READ;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }
    ++s_stats.asset_reads;
    actual = board_assets_crc32(dst, entry->size);
    if (actual != entry->crc32) {
        ++s_stats.asset_crc_failures;
        s_stats.last_error = BOARD_ASSETS_ERROR_ASSET_CRC;
        return s_stats.last_error;
    }
    if (id == BOARD_ASSET_FONT6X12) {
        s_stats.expected_font_crc32 = entry->crc32;
        s_stats.actual_font_crc32 = actual;
    }
    return BOARD_ASSETS_OK;
}

static BoardAssets_Status board_assets_load_font_v2(void)
{
    BoardAssets_Status status = BoardAssets_ReadAsset(BOARD_ASSET_FONT6X12,
                                                      s_font_6x12_cache,
                                                      sizeof(s_font_6x12_cache));
    if (status != BOARD_ASSETS_OK) {
        memset(s_font_6x12_cache, 0, sizeof(s_font_6x12_cache));
        s_stats.font_ready = 0U;
        return status;
    }
    s_stats.font_ready = 1U;
    return BOARD_ASSETS_OK;
}

#if BOARD_ASSETS_FACTORY_ENABLED
static const uint8_t s_factory_font_6x12[95][12] = {
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 空格字符 */
    {0x00U,0x00U,0x04U,0x04U,0x04U,0x04U,0x04U,0x04U,0x00U,0x04U,0x00U,0x00U}, /* 字符 ! */
    {0x00U,0x14U,0x0AU,0x0AU,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 字符 \" */
    {0x00U,0x00U,0x14U,0x14U,0x3FU,0x14U,0x0AU,0x3FU,0x0AU,0x0AU,0x00U,0x00U}, /* 字符 # */
    {0x00U,0x04U,0x1EU,0x15U,0x05U,0x06U,0x0CU,0x14U,0x15U,0x0FU,0x04U,0x00U}, /* 字符 $ */
    {0x00U,0x00U,0x12U,0x15U,0x0DU,0x0AU,0x14U,0x2CU,0x2AU,0x12U,0x00U,0x00U}, /* 字符 % */
    {0x00U,0x00U,0x04U,0x0AU,0x0AU,0x1EU,0x15U,0x15U,0x09U,0x36U,0x00U,0x00U}, /* 字符 & */
    {0x00U,0x02U,0x02U,0x01U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 字符 \' */
    {0x00U,0x20U,0x10U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x10U,0x20U,0x00U}, /* 字符 ( */
    {0x00U,0x02U,0x04U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x04U,0x02U,0x00U}, /* 字符 ) */
    {0x00U,0x00U,0x00U,0x04U,0x15U,0x0EU,0x0EU,0x15U,0x04U,0x00U,0x00U,0x00U}, /* * */
    {0x00U,0x00U,0x04U,0x04U,0x04U,0x1FU,0x04U,0x04U,0x04U,0x00U,0x00U,0x00U}, /* 字符 + */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x02U,0x02U,0x01U}, /* 字符 , */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1FU,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 字符 - */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x02U,0x00U,0x00U}, /* 字符 . */
    {0x00U,0x10U,0x08U,0x08U,0x08U,0x04U,0x04U,0x02U,0x02U,0x02U,0x01U,0x00U}, /* 字符 / */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x11U,0x11U,0x11U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 0 */
    {0x00U,0x00U,0x04U,0x06U,0x04U,0x04U,0x04U,0x04U,0x04U,0x0EU,0x00U,0x00U}, /* 字符 1 */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x08U,0x04U,0x02U,0x01U,0x1FU,0x00U,0x00U}, /* 字符 2 */
    {0x00U,0x00U,0x0EU,0x11U,0x10U,0x0CU,0x10U,0x10U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 3 */
    {0x00U,0x00U,0x08U,0x0CU,0x0AU,0x0AU,0x09U,0x1EU,0x08U,0x18U,0x00U,0x00U}, /* 字符 4 */
    {0x00U,0x00U,0x1FU,0x01U,0x01U,0x0FU,0x10U,0x10U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 5 */
    {0x00U,0x00U,0x0EU,0x09U,0x01U,0x0FU,0x11U,0x11U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 6 */
    {0x00U,0x00U,0x1FU,0x09U,0x08U,0x04U,0x04U,0x04U,0x04U,0x04U,0x00U,0x00U}, /* 字符 7 */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x0EU,0x11U,0x11U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 8 */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x11U,0x1EU,0x10U,0x12U,0x0EU,0x00U,0x00U}, /* 字符 9 */
    {0x00U,0x00U,0x00U,0x00U,0x04U,0x00U,0x00U,0x00U,0x00U,0x04U,0x00U,0x00U}, /* 字符 : */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x04U,0x00U,0x00U,0x00U,0x04U,0x04U,0x00U}, /* 字符 ; */
    {0x00U,0x20U,0x10U,0x08U,0x04U,0x02U,0x04U,0x08U,0x10U,0x20U,0x00U,0x00U}, /* 字符 < */
    {0x00U,0x00U,0x00U,0x00U,0x1FU,0x00U,0x00U,0x1FU,0x00U,0x00U,0x00U,0x00U}, /* 字符 = */
    {0x00U,0x02U,0x04U,0x08U,0x10U,0x20U,0x10U,0x08U,0x04U,0x02U,0x00U,0x00U}, /* 字符 > */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x08U,0x04U,0x04U,0x00U,0x04U,0x00U,0x00U}, /* 字符 ? */
    {0x00U,0x00U,0x0EU,0x11U,0x19U,0x15U,0x15U,0x1DU,0x01U,0x1EU,0x00U,0x00U}, /* 字符 @ */
    {0x00U,0x00U,0x04U,0x04U,0x0CU,0x0AU,0x0AU,0x1EU,0x12U,0x33U,0x00U,0x00U}, /* 字符 A */
    {0x00U,0x00U,0x0FU,0x12U,0x12U,0x0EU,0x12U,0x12U,0x12U,0x0FU,0x00U,0x00U}, /* 字符 B */
    {0x00U,0x00U,0x1EU,0x11U,0x01U,0x01U,0x01U,0x01U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 C */
    {0x00U,0x00U,0x0FU,0x12U,0x12U,0x12U,0x12U,0x12U,0x12U,0x0FU,0x00U,0x00U}, /* 字符 D */
    {0x00U,0x00U,0x1FU,0x12U,0x0AU,0x0EU,0x0AU,0x02U,0x12U,0x1FU,0x00U,0x00U}, /* 字符 E */
    {0x00U,0x00U,0x1FU,0x12U,0x0AU,0x0EU,0x0AU,0x02U,0x02U,0x07U,0x00U,0x00U}, /* 字符 F */
    {0x00U,0x00U,0x1CU,0x12U,0x01U,0x01U,0x39U,0x11U,0x12U,0x0CU,0x00U,0x00U}, /* 字符 G */
    {0x00U,0x00U,0x33U,0x12U,0x12U,0x1EU,0x12U,0x12U,0x12U,0x33U,0x00U,0x00U}, /* 字符 H */
    {0x00U,0x00U,0x1FU,0x04U,0x04U,0x04U,0x04U,0x04U,0x04U,0x1FU,0x00U,0x00U}, /* 字符 I */
    {0x00U,0x00U,0x3EU,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x09U,0x07U,0x00U}, /* 字符 J */
    {0x00U,0x00U,0x37U,0x12U,0x0AU,0x06U,0x0AU,0x0AU,0x12U,0x37U,0x00U,0x00U}, /* 字符 K */
    {0x00U,0x00U,0x07U,0x02U,0x02U,0x02U,0x02U,0x02U,0x22U,0x3FU,0x00U,0x00U}, /* 字符 L */
    {0x00U,0x00U,0x1BU,0x1BU,0x1BU,0x1BU,0x15U,0x15U,0x15U,0x15U,0x00U,0x00U}, /* 字符 M */
    {0x00U,0x00U,0x3BU,0x12U,0x16U,0x16U,0x1AU,0x1AU,0x12U,0x17U,0x00U,0x00U}, /* 字符 N */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x11U,0x11U,0x11U,0x11U,0x0EU,0x00U,0x00U}, /* 字符 O */
    {0x00U,0x00U,0x0FU,0x12U,0x12U,0x0EU,0x02U,0x02U,0x02U,0x07U,0x00U,0x00U}, /* 字符 P */
    {0x00U,0x00U,0x0EU,0x11U,0x11U,0x11U,0x11U,0x17U,0x19U,0x0EU,0x18U,0x00U}, /* 字符 Q */
    {0x00U,0x00U,0x0FU,0x12U,0x12U,0x0EU,0x0AU,0x12U,0x12U,0x37U,0x00U,0x00U}, /* 字符 R */
    {0x00U,0x00U,0x1EU,0x11U,0x01U,0x06U,0x08U,0x10U,0x11U,0x0FU,0x00U,0x00U}, /* 字符 S */
    {0x00U,0x00U,0x1FU,0x15U,0x04U,0x04U,0x04U,0x04U,0x04U,0x0EU,0x00U,0x00U}, /* 字符 T */
    {0x00U,0x00U,0x33U,0x12U,0x12U,0x12U,0x12U,0x12U,0x12U,0x0CU,0x00U,0x00U}, /* 字符 U */
    {0x00U,0x00U,0x33U,0x12U,0x12U,0x0AU,0x0AU,0x0CU,0x04U,0x04U,0x00U,0x00U}, /* 字符 V */
    {0x00U,0x00U,0x15U,0x15U,0x15U,0x0EU,0x0AU,0x0AU,0x0AU,0x0AU,0x00U,0x00U}, /* 字符 W */
    {0x00U,0x00U,0x1BU,0x0AU,0x0AU,0x04U,0x04U,0x0AU,0x0AU,0x1BU,0x00U,0x00U}, /* 字符 X */
    {0x00U,0x00U,0x1BU,0x0AU,0x0AU,0x04U,0x04U,0x04U,0x04U,0x0EU,0x00U,0x00U}, /* 字符 Y */
    {0x00U,0x00U,0x1FU,0x09U,0x08U,0x04U,0x04U,0x02U,0x12U,0x1FU,0x00U,0x00U}, /* 字符 Z */
    {0x00U,0x1CU,0x04U,0x04U,0x04U,0x04U,0x04U,0x04U,0x04U,0x04U,0x1CU,0x00U}, /* 字符 [ */
    {0x00U,0x02U,0x02U,0x02U,0x04U,0x04U,0x08U,0x08U,0x08U,0x10U,0x00U,0x00U}, /* 字符 \\ */
    {0x00U,0x0EU,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x0EU,0x00U}, /* 字符 ] */
    {0x00U,0x04U,0x0AU,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 字符 ^ */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x3FU}, /* 字符 _ */
    {0x00U,0x04U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 字符 ` */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x0CU,0x12U,0x1CU,0x12U,0x3CU,0x00U,0x00U}, /* 字符 a */
    {0x00U,0x00U,0x03U,0x02U,0x02U,0x0EU,0x12U,0x12U,0x12U,0x0EU,0x00U,0x00U}, /* 字符 b */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1CU,0x12U,0x02U,0x02U,0x1CU,0x00U,0x00U}, /* 字符 c */
    {0x00U,0x00U,0x18U,0x10U,0x10U,0x1CU,0x12U,0x12U,0x12U,0x3CU,0x00U,0x00U}, /* 字符 d */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x0CU,0x12U,0x1EU,0x02U,0x1CU,0x00U,0x00U}, /* 字符 e */
    {0x00U,0x00U,0x38U,0x04U,0x04U,0x1EU,0x04U,0x04U,0x04U,0x1EU,0x00U,0x00U}, /* 字符 f */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x3CU,0x12U,0x0CU,0x02U,0x1EU,0x22U,0x1CU}, /* 字符 g */
    {0x00U,0x00U,0x03U,0x02U,0x02U,0x0EU,0x12U,0x12U,0x12U,0x37U,0x00U,0x00U}, /* 字符 h */
    {0x00U,0x00U,0x04U,0x00U,0x00U,0x06U,0x04U,0x04U,0x04U,0x0EU,0x00U,0x00U}, /* 字符 i */
    {0x00U,0x00U,0x08U,0x00U,0x00U,0x0CU,0x08U,0x08U,0x08U,0x08U,0x08U,0x07U}, /* 字符 j */
    {0x00U,0x00U,0x03U,0x02U,0x02U,0x3AU,0x0AU,0x0EU,0x12U,0x37U,0x00U,0x00U}, /* 字符 k */
    {0x00U,0x00U,0x07U,0x04U,0x04U,0x04U,0x04U,0x04U,0x04U,0x1FU,0x00U,0x00U}, /* 字符 l */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x0FU,0x15U,0x15U,0x15U,0x15U,0x00U,0x00U}, /* 字符 m */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x0FU,0x12U,0x12U,0x12U,0x37U,0x00U,0x00U}, /* 字符 n */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x0CU,0x12U,0x12U,0x12U,0x0CU,0x00U,0x00U}, /* 字符 o */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x0FU,0x12U,0x12U,0x12U,0x0EU,0x02U,0x07U}, /* 字符 p */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1CU,0x12U,0x12U,0x12U,0x1CU,0x10U,0x38U}, /* 字符 q */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1BU,0x06U,0x02U,0x02U,0x07U,0x00U,0x00U}, /* 字符 r */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1EU,0x02U,0x0CU,0x10U,0x1EU,0x00U,0x00U}, /* 字符 s */
    {0x00U,0x00U,0x00U,0x04U,0x04U,0x0EU,0x04U,0x04U,0x04U,0x18U,0x00U,0x00U}, /* 字符 t */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1BU,0x12U,0x12U,0x12U,0x3CU,0x00U,0x00U}, /* 字符 u */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x37U,0x12U,0x0AU,0x0CU,0x04U,0x00U,0x00U}, /* 字符 v */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x15U,0x15U,0x0EU,0x0AU,0x0AU,0x00U,0x00U}, /* 字符 w */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1BU,0x0AU,0x04U,0x0AU,0x1BU,0x00U,0x00U}, /* 字符 x */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x37U,0x12U,0x0AU,0x0CU,0x04U,0x04U,0x03U}, /* 字符 y */
    {0x00U,0x00U,0x00U,0x00U,0x00U,0x1EU,0x08U,0x04U,0x04U,0x1EU,0x00U,0x00U}, /* 字符 z */
    {0x00U,0x18U,0x08U,0x08U,0x08U,0x04U,0x08U,0x08U,0x08U,0x08U,0x18U,0x00U}, /* 字符 { */
    {0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U,0x08U}, /* 字符 | */
    {0x00U,0x06U,0x04U,0x04U,0x04U,0x08U,0x04U,0x04U,0x04U,0x04U,0x06U,0x00U}, /* 字符 } */
    {0x02U,0x25U,0x18U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U,0x00U}, /* 字符 ~ */
};

/** @brief 根据 catalog 对一个 factory asset 分配下一个自动 offset；调用者没有指定地址的入口。 */
static uint8_t board_assets_factory_layout_entry(BoardAssets_Entry *entry,
                                                 const BoardAssets_CatalogInfo *spec,
                                                 uint32_t *next_offset)
{
    uint32_t offset;
    if (entry == NULL || spec == NULL || next_offset == NULL) return 0U;
    if (!board_assets_align_up(*next_offset, spec->alignment, &offset)) return 0U;
    if (offset < BOARD_ASSETS_DATA_START || offset >= BOARD_ASSETS_SELFTEST_SECTOR ||
        spec->size > (BOARD_ASSETS_SELFTEST_SECTOR - offset)) return 0U;
    memset(entry, 0, sizeof(*entry));
    entry->id = (uint32_t)spec->id;
    entry->format = spec->format;
    entry->offset = offset;
    entry->size = spec->size;
    entry->flags = spec->flags;
    *next_offset = offset + spec->size;
    return 1U;
}

/** @brief Factory 的 6x12 字体由本模块自己持有；其它 atlas/AFN1 UI 字体由各 owner 动态提供，避免为 factory 再复制一份 MCU Flash 常量。 */
static const void *board_assets_factory_builtin_source(BoardAsset_Id id, uint32_t *size)
{
    if (id == BOARD_ASSET_FONT6X12) {
        if (size != NULL) *size = sizeof(s_factory_font_6x12);
        return s_factory_font_6x12;
    }
    if (size != NULL) *size = 0U;
    return NULL;
}

/** @brief 校验调用者 factory source 数组，所有错误都在第一次擦除发生之前暴露。 */
static BoardAssets_Status board_assets_factory_validate_sources(const BoardAssets_FactorySource *sources,
                                                                uint32_t source_count)
{
    uint32_t i;
    uint32_t j;
    if (source_count != 0U && sources == NULL) return BOARD_ASSETS_ERROR_FACTORY_SOURCE;
    if (source_count > BOARD_ASSETS_MAX_ENTRIES) return BOARD_ASSETS_ERROR_FACTORY_SOURCE;
    for (i = 0U; i < source_count; ++i) {
        const BoardAssets_CatalogInfo *spec = board_assets_catalog_find(sources[i].id);
        uint32_t builtin_size = 0U;
        if (spec == NULL || sources[i].data == NULL || sources[i].size != spec->size)
            return BOARD_ASSETS_ERROR_FACTORY_SOURCE;
        /* 内建字体不接受第二份外部 source，避免人类误以为传入字体可以替换当前 ABI。 */
        if (board_assets_factory_builtin_source(sources[i].id, &builtin_size) != NULL)
            return BOARD_ASSETS_ERROR_FACTORY_SOURCE;
        for (j = i + 1U; j < source_count; ++j) {
            if (sources[i].id == sources[j].id) return BOARD_ASSETS_ERROR_FACTORY_SOURCE;
        }
    }

    /* required 完整性也在擦除前一次性检查。以后人类只新增 catalog + owner source；
     * 如果忘记提供动态资源，这里会明确失败，而不是擦到一半才发现。 */
    for (i = 0U; i < BOARD_ASSETS_CATALOG_COUNT; ++i) {
        const BoardAssets_CatalogInfo *spec = &s_catalog[i];
        uint32_t builtin_size = 0U;
        const void *builtin;
        uint8_t found = 0U;
        if ((spec->flags & BOARD_ASSETS_ENTRY_FLAG_REQUIRED) == 0U) continue;
        builtin = board_assets_factory_builtin_source(spec->id, &builtin_size);
        if (builtin != NULL && builtin_size == spec->size) {
            found = 1U;
        } else {
            for (j = 0U; j < source_count; ++j) {
                if (sources[j].id == spec->id) {
                    found = 1U;
                    break;
                }
            }
        }
        if (!found) return BOARD_ASSETS_ERROR_FACTORY_SOURCE;
    }
    return BOARD_ASSETS_OK;
}

/** @brief 为 catalog 项寻找本次 factory 的真实源；优先内建只读源，再查 owner 提供的动态源。 */
static const void *board_assets_factory_find_source(const BoardAssets_CatalogInfo *spec,
                                                    const BoardAssets_FactorySource *sources,
                                                    uint32_t source_count)
{
    uint32_t i;
    uint32_t builtin_size = 0U;
    const void *builtin;
    if (spec == NULL) return NULL;
    builtin = board_assets_factory_builtin_source(spec->id, &builtin_size);
    if (builtin != NULL) return (builtin_size == spec->size) ? builtin : NULL;
    for (i = 0U; i < source_count; ++i) {
        if (sources[i].id == spec->id) return sources[i].data;
    }
    return NULL;
}
#endif

BoardAssets_Status BoardAssets_Reload(void)
{
    BoardAssets_Status status;
    uint8_t factory_support = s_stats.factory_support;
    uint8_t factory_provisioned = s_stats.factory_provisioned;
    uint32_t signature[2] = {0U, 0U};

    /* 一进入 Reload 就必须发布一个从未使用过的新 identity：即使后续 manifest 读取/CRC 失败，
     * 旧 AppAssets hot cache 也立即失效。generation 绝不回绕；极端耗尽时先撤销 package_ready，
     * 再返回明确 GENERATION，宁可要求重启也不能让历史 borrowed view ABA 复活。 */
    if (s_generation == UINT32_MAX) {
        s_stats.font_ready = 0U;
        s_stats.expected_font_crc32 = 0U;
        s_stats.actual_font_crc32 = 0U;
        board_assets_clear_runtime_manifest();
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        s_stats.last_error = BOARD_ASSETS_ERROR_GENERATION;
        return s_stats.last_error;
    }
    ++s_generation;
    s_stats.generation = s_generation;
    s_stats.font_ready = 0U;
    s_stats.expected_font_crc32 = 0U;
    s_stats.actual_font_crc32 = 0U;
    board_assets_clear_runtime_manifest();
    if (board_assets_refresh_plan_stats() != BOARD_ASSETS_OK) {
        s_stats.factory_support = factory_support;
        s_stats.factory_provisioned = factory_provisioned;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        s_stats.last_error = BOARD_ASSETS_ERROR_CATALOG;
        return s_stats.last_error;
    }

    /* 先看 magic/version 再选择解析器，避免 HAS2 payload CRC 失败后又被 legacy parser 的“格式错误”覆盖根因。 */
    if (BSP_W25Q64_Read(BOARD_ASSETS_METADATA_OFFSET, signature, sizeof(signature)) != BSP_W25Q64_OK) {
        status = BOARD_ASSETS_ERROR_MANIFEST_READ;
    } else if (signature[0] == BOARD_ASSETS_MAGIC && signature[1] == BOARD_ASSETS_VERSION) {
        status = board_assets_load_manifest_v2();
        if (status == BOARD_ASSETS_OK) status = board_assets_load_font_v2();
        if (status != BOARD_ASSETS_OK) {
            board_assets_clear_runtime_manifest();
            s_stats.font_ready = 0U;
            s_stats.expected_font_crc32 = 0U;
            s_stats.actual_font_crc32 = 0U;
        }
    } else if (signature[0] == BOARD_ASSETS_LEGACY_MAGIC && signature[1] == BOARD_ASSETS_LEGACY_VERSION) {
        status = board_assets_load_legacy_font();
    } else {
        status = BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
    }

    s_stats.factory_support = factory_support;
    s_stats.factory_provisioned = factory_provisioned;
    s_stats.qspi_ready = BSP_W25Q64_IsReady();
    s_stats.last_error = status;
    return status;
}

BoardAssets_Status BoardAssets_Init(void)
{
    BSP_W25Q64_Status qspi_status;
    memset(&s_stats, 0, sizeof(s_stats));
    s_stats.generation = s_generation;
    s_stats.factory_first_mismatch_offset = 0xFFFFFFFFUL;
    s_stats.factory_first_programmed_offset = 0xFFFFFFFFUL;
#if BOARD_ASSETS_FACTORY_ENABLED
    s_stats.factory_support = 1U;
#else
    s_stats.factory_support = 0U;
#endif
    memset(s_font_6x12_cache, 0, sizeof(s_font_6x12_cache));
    board_assets_clear_runtime_manifest();
    if (board_assets_refresh_plan_stats() != BOARD_ASSETS_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_CATALOG;
        return s_stats.last_error;
    }

    qspi_status = BSP_W25Q64_Init();
    if (qspi_status != BSP_W25Q64_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_QSPI;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }
    s_stats.qspi_ready = 1U;
    return BoardAssets_Reload();
}

uint8_t BoardAssets_IsPackageReady(void)
{
    return s_stats.package_ready;
}

uint32_t BoardAssets_GetGeneration(void)
{
    return s_generation;
}

uint8_t BoardAssets_IsFont6x12Ready(void)
{
    return s_stats.font_ready;
}

const uint8_t *BoardAssets_GetFont6x12Glyph(uint32_t glyph_index)
{
    if (s_stats.font_ready && glyph_index < BOARD_ASSETS_FONT6X12_GLYPHS) return s_font_6x12_cache[glyph_index];
    if (glyph_index == 0U) return s_fallback_space;
    return s_fallback_question;
}

uint8_t BoardAssets_IsFactoryProvisionRequired(void)
{
#if BOARD_ASSETS_FACTORY_ENABLED
    /* generation 是 borrowed-view/package identity，绝不允许回绕。若已经耗尽，本次上电周期必须重启，
     * 不能再提示工程师执行 Factory：否则会先擦写整包，最后 Reload 又因 identity 无法发布而失败。 */
    if (s_generation == UINT32_MAX) return 0U;

    /* package_ready 已经由 catalog 自动证明所有 required 目录项；payload 运行期若再发现 read/CRC 错，
     * last_error 会保持证据并要求下一次 factory 重建整包。这里不再手写 FONT/ROT/TILE 清单。 */
    return (uint8_t)(!s_stats.package_ready || !s_stats.font_ready ||
                     s_stats.last_error == BOARD_ASSETS_ERROR_ASSET_READ ||
                     s_stats.last_error == BOARD_ASSETS_ERROR_ASSET_CRC);
#else
    return 0U;
#endif
}

BoardAssets_Status BoardAssets_FactoryProvision(const BoardAssets_FactorySource *sources, uint32_t source_count)
{
#if BOARD_ASSETS_FACTORY_ENABLED
    BoardAssets_Header h;
    BoardAssets_Entry entries[BOARD_ASSETS_MAX_ENTRIES];
    const void *payloads[BOARD_ASSETS_MAX_ENTRIES];
    uint32_t next_offset = BOARD_ASSETS_DATA_START;
    uint32_t erase_end;
    uint32_t entry_count = 0U;
    uint32_t i;
    uint32_t verify_offset = 0xFFFFFFFFUL;
    uint8_t erased = 0U;
    BSP_W25Q64_Status qspi_status;
    BoardAssets_Status status;

    s_stats.factory_provisioned = 0U;
    s_stats.factory_first_mismatch_offset = 0xFFFFFFFFUL;
    s_stats.factory_first_programmed_offset = 0xFFFFFFFFUL;

    /* Factory 的最终发布动作仍需要 BoardAssets_Reload() 分配一个全新的 package generation。
     * identity 若已耗尽，必须在任何 QSPI erase/program 之前拒绝，避免“资源已被重写但运行时无法发布”
     * 这种最难恢复的人为故障。重启 MCU 会重新建立本次上电周期的 runtime identity 空间。 */
    if (s_generation == UINT32_MAX) {
        s_stats.last_error = BOARD_ASSETS_ERROR_GENERATION;
        return s_stats.last_error;
    }

    status = board_assets_refresh_plan_stats();
    if (status != BOARD_ASSETS_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_CATALOG;
        return s_stats.last_error;
    }
    status = board_assets_factory_validate_sources(sources, source_count);
    if (status != BOARD_ASSETS_OK) {
        s_stats.last_error = status;
        return status;
    }
    /* Factory 允许在前一轮资源读取把 QSPI ready 拉低后做一次显式重新识别；硬件参数仍完全来自 CubeMX。 */
    if (!BSP_W25Q64_IsReady() && BSP_W25Q64_Init() != BSP_W25Q64_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_QSPI;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }
    s_stats.qspi_ready = 1U;

    memset(entries, 0, sizeof(entries));
    memset(payloads, 0, sizeof(payloads));

    /* Catalog 是唯一布局声明。新增资源只加 catalog + factory source，下面算法无需修改。 */
    for (i = 0U; i < BOARD_ASSETS_CATALOG_COUNT; ++i) {
        const BoardAssets_CatalogInfo *spec = &s_catalog[i];
        const void *source = board_assets_factory_find_source(spec, sources, source_count);
        if (source == NULL) {
            if ((spec->flags & BOARD_ASSETS_ENTRY_FLAG_REQUIRED) != 0U) {
                s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_SOURCE;
                return s_stats.last_error;
            }
            continue;
        }
        if (entry_count >= BOARD_ASSETS_MAX_ENTRIES ||
            !board_assets_factory_layout_entry(&entries[entry_count], spec, &next_offset)) {
            s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_LAYOUT;
            return s_stats.last_error;
        }
        payloads[entry_count] = source;
        entries[entry_count].crc32 = board_assets_crc32(source, entries[entry_count].size);
        ++entry_count;
    }

    if (entry_count == 0U || !board_assets_align_up(next_offset, BSP_W25Q64_SECTOR_SIZE, &erase_end) ||
        erase_end > BOARD_ASSETS_SELFTEST_SECTOR) {
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_LAYOUT;
        return s_stats.last_error;
    }

    /* 从这一刻开始 RAM 中也不能再把旧目录宣称为有效：即便擦除/写入中途失败，
     * status/后续调用都必须看到 package_ready=0，避免拿已被擦掉的旧 offset 再访问 Flash。
     * 字体 hot cache 不清空，因此工厂失败时 LCD 仍可以继续显示已有 RAM 字形。 */
    board_assets_clear_runtime_manifest();

    /* metadata 位于擦除范围起点；第一笔 4KiB/64KiB erase 完成后旧 Header 即物理失效。
     * 任何中途断电都会在下次启动被当作未完成包，而不是半成品。 */
    if (BSP_W25Q64_EraseRange(BOARD_ASSETS_METADATA_OFFSET,
                              erase_end - BOARD_ASSETS_METADATA_OFFSET) != BSP_W25Q64_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_ERASE;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }

    /* Factory 在 IWDG 启动前运行，可以承受完整 read-back。先证明整个发布范围确实为 0xFF，
     * 再写任何 payload；若某个扇区/Block 擦除失败，记录第一个仍被编程的绝对地址。 */
    qspi_status = BSP_W25Q64_CheckErased(BOARD_ASSETS_METADATA_OFFSET,
                                         erase_end - BOARD_ASSETS_METADATA_OFFSET,
                                         &erased, &verify_offset);
    if (qspi_status != BSP_W25Q64_OK || erased == 0U) {
        s_stats.factory_first_programmed_offset = verify_offset;
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_VERIFY;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }

    for (i = 0U; i < entry_count; ++i) {
        if (BSP_W25Q64_Write(entries[i].offset, payloads[i], entries[i].size) != BSP_W25Q64_OK) {
            s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_WRITE;
            s_stats.qspi_ready = BSP_W25Q64_IsReady();
            return s_stats.last_error;
        }
        verify_offset = 0xFFFFFFFFUL;
        qspi_status = BSP_W25Q64_Verify(entries[i].offset, payloads[i], entries[i].size, &verify_offset);
        if (qspi_status != BSP_W25Q64_OK) {
            s_stats.factory_first_mismatch_offset = verify_offset;
            s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_VERIFY;
            s_stats.qspi_ready = BSP_W25Q64_IsReady();
            return s_stats.last_error;
        }
    }

    memset(&h, 0, sizeof(h));
    h.magic = BOARD_ASSETS_MAGIC;
    h.version = BOARD_ASSETS_VERSION;
    h.header_bytes = sizeof(BoardAssets_Header);
    h.entry_bytes = sizeof(BoardAssets_Entry);
    h.entry_count = entry_count;
    h.total_bytes = next_offset;
    h.flags = BOARD_ASSETS_MANIFEST_FLAG_COMPLETE;
    h.manifest_crc32 = board_assets_manifest_crc(&h, entries);

    /* Directory 先写并逐字节 read-back；只有目录已经被证明正确，才允许写 Header 发布点。 */
    if (BSP_W25Q64_Write(BOARD_ASSETS_METADATA_OFFSET + sizeof(BoardAssets_Header),
                          entries, entry_count * sizeof(BoardAssets_Entry)) != BSP_W25Q64_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_WRITE;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }
    verify_offset = 0xFFFFFFFFUL;
    if (BSP_W25Q64_Verify(BOARD_ASSETS_METADATA_OFFSET + sizeof(BoardAssets_Header),
                           entries, entry_count * sizeof(BoardAssets_Entry), &verify_offset) != BSP_W25Q64_OK) {
        s_stats.factory_first_mismatch_offset = verify_offset;
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_VERIFY;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }

    /* Header 的 COMPLETE + manifest CRC 是唯一发布点；写完仍立即逐字节验证。 */
    if (BSP_W25Q64_Write(BOARD_ASSETS_METADATA_OFFSET, &h, sizeof(h)) != BSP_W25Q64_OK) {
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_WRITE;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }
    verify_offset = 0xFFFFFFFFUL;
    if (BSP_W25Q64_Verify(BOARD_ASSETS_METADATA_OFFSET, &h, sizeof(h), &verify_offset) != BSP_W25Q64_OK) {
        s_stats.factory_first_mismatch_offset = verify_offset;
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_VERIFY;
        s_stats.qspi_ready = BSP_W25Q64_IsReady();
        return s_stats.last_error;
    }

    s_stats.factory_provisioned = 1U;
    status = BoardAssets_Reload();
    if (status != BOARD_ASSETS_OK || !s_stats.package_ready || !s_stats.font_ready) {
        s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_VERIFY;
        return s_stats.last_error;
    }
    s_stats.factory_provisioned = 1U;
    s_stats.last_error = BOARD_ASSETS_OK;
    return BOARD_ASSETS_OK;
#else
    (void)sources;
    (void)source_count;
    s_stats.last_error = BOARD_ASSETS_ERROR_FACTORY_DISABLED;
    return s_stats.last_error;
#endif
}

void BoardAssets_GetStats(BoardAssets_Stats *out_stats)
{
    if (out_stats == NULL) return;
    *out_stats = s_stats;
}
