/**
 * @file app_assets.c
 * @brief BoardAssets/HAS2 的普通业务 hot-cache 薄包装。
 */
#include "app_assets.h"
#include "fault_diag.h"

#include <stddef.h>
#include <string.h>

#define APP_ASSETS_STORAGE_TEST_BYTES   64U
#define APP_ASSETS_STORAGE_TEST_OFFSET  (BOARD_ASSETS_SELFTEST_SECTOR + BSP_W25Q64_PAGE_SIZE - 16UL)

#if (BOARD_ASSETS_SELFTEST_SECTOR + BSP_W25Q64_SECTOR_SIZE) != BSP_W25Q64_CAPACITY_BYTES
#error "BoardAssets self-test sector must remain the final W25Q64 4KiB sector"
#endif
#if (APP_ASSETS_STORAGE_TEST_OFFSET + APP_ASSETS_STORAGE_TEST_BYTES) > (BOARD_ASSETS_SELFTEST_SECTOR + BSP_W25Q64_SECTOR_SIZE)
#error "AppAssets storage self-test pattern exceeds reserved sector"
#endif

static AppAssets_Stats s_stats;
static uint8_t s_initialized;

static uint8_t app_assets_advance_cache_epoch(AppAssetCache *cache)
{
    if (cache == NULL || cache->cache_epoch == UINT32_MAX) return 0U;
    ++cache->cache_epoch;
    return 1U;
}

static BoardAssets_Status app_assets_fail(BoardAssets_Status status)
{
    s_stats.last_error = status;
    ++s_stats.failures;
    return status;
}

static void app_assets_fill_info(BoardAsset_Id id, const BoardAssets_Entry *entry, AppAssetInfo *out_info)
{
    if (out_info == NULL || entry == NULL) return;
    out_info->id = id;
    out_info->name = BoardAssets_GetAssetName(id);
    out_info->size = entry->size;
    out_info->format = entry->format;
    out_info->crc32 = entry->crc32;
    out_info->flags = entry->flags;
}

void AppAssets_Init(void)
{
    if (s_initialized) return;
    memset(&s_stats, 0, sizeof(s_stats));
    s_stats.last_storage_test = APP_ASSETS_STORAGE_TEST_OK;
    s_stats.last_storage_qspi_status = BSP_W25Q64_OK;
    s_stats.last_storage_problem_offset = 0xFFFFFFFFUL;
    s_initialized = 1U;
}

BoardAssets_Status AppAssets_Load(BoardAsset_Id id, void *dst, uint32_t capacity, AppAssetInfo *out_info)
{
    BoardAssets_Entry entry;
    BoardAssets_Status status;
    uint32_t generation_before;

    if (out_info != NULL) memset(out_info, 0, sizeof(*out_info));
    if (!s_initialized || id == BOARD_ASSET_NONE || dst == NULL) return app_assets_fail(BOARD_ASSETS_ERROR_ARGUMENT);
    /* AppAssets 只承诺完整 HAS2 package。先区分“整包尚未 ready”和“某个 optional ID 不存在”，
     * 让开发者不会把空白/旧 HAS1 Flash 误诊成单个资源漏烧。这里是纯 RAM 状态检查，不访问 QSPI。 */
    if (!BoardAssets_IsPackageReady()) return app_assets_fail(BOARD_ASSETS_ERROR_MANIFEST_FORMAT);
    generation_before = BoardAssets_GetGeneration();
    if (generation_before == 0U) return app_assets_fail(BOARD_ASSETS_ERROR_GENERATION);
    if (!BoardAssets_GetEntry(id, &entry)) return app_assets_fail(BOARD_ASSETS_ERROR_ASSET_NOT_FOUND);
    if (capacity < entry.size) return app_assets_fail(BOARD_ASSETS_ERROR_ASSET_SIZE);

    status = BoardAssets_ReadAsset(id, dst, capacity);
    if (status != BOARD_ASSETS_OK) return app_assets_fail(status);

    /* 当前 R9 是 cooperative 单 owner，但把“冷读前后 package identity 必须稳定”写成发布条件，
     * 可以防止以后新增 reload owner 后把跨 generation 的 entry/数据组合发布给业务层。generation 不回绕，
     * 因此观察到变化就只能返回 GENERATION，调用者重新 Ensure/Load 即可。 */
    if (!BoardAssets_IsPackageReady() || BoardAssets_GetGeneration() != generation_before) {
        return app_assets_fail(BOARD_ASSETS_ERROR_GENERATION);
    }

    app_assets_fill_info(id, &entry, out_info);
    ++s_stats.loads;
    return BOARD_ASSETS_OK;
}

BoardAssets_Status AppAssets_PrepareCache(AppAssetCache *cache)
{
    BoardAssets_Entry entry;
    BoardAssets_Stats assets;
    BoardAssets_Status status;
    uint32_t generation_before;

    if (!s_initialized || cache == NULL || cache->id == BOARD_ASSET_NONE || cache->storage == NULL) {
        return app_assets_fail(BOARD_ASSETS_ERROR_ARGUMENT);
    }

    /* 一进入 Prepare 就必须取得从未使用过的新 cache-local epoch。即使后续 QSPI 读到一半失败，
     * 旧 borrowed view 也立即失效。epoch 绝不回绕；耗尽后 cache 永久保持 not-ready，避免 ABA。 */
    if (!app_assets_advance_cache_epoch(cache)) {
        cache->ready = 0U;
        cache->last_status = BOARD_ASSETS_ERROR_GENERATION;
        return app_assets_fail(cache->last_status);
    }
    cache->ready = 0U;
    cache->size = 0U;
    cache->format = BOARD_ASSET_FORMAT_NONE;
    cache->crc32 = 0U;
    cache->generation = 0U;
    cache->manifest_crc32 = 0U;
    cache->asset_version = 0U;

    /* 不在 package 未 ready 时先把 QSPI 内容写进 hot-cache buffer。这样空白 Flash、旧 HAS1 或
     * manifest CRC/ABI 失败会直接得到 MANIFEST_FORMAT，缓存 storage 也不会被一次无意义读取部分覆盖。 */
    if (!BoardAssets_IsPackageReady()) {
        cache->last_status = BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        return app_assets_fail(cache->last_status);
    }
    generation_before = BoardAssets_GetGeneration();
    if (generation_before == 0U) {
        cache->last_status = BOARD_ASSETS_ERROR_GENERATION;
        return app_assets_fail(cache->last_status);
    }
    if (!BoardAssets_GetEntry(cache->id, &entry)) {
        cache->last_status = BOARD_ASSETS_ERROR_ASSET_NOT_FOUND;
        return app_assets_fail(cache->last_status);
    }
    if (cache->capacity < entry.size) {
        cache->last_status = BOARD_ASSETS_ERROR_ASSET_SIZE;
        return app_assets_fail(cache->last_status);
    }

    status = BoardAssets_ReadAsset(cache->id, cache->storage, cache->capacity);
    cache->last_status = status;
    if (status != BOARD_ASSETS_OK) return app_assets_fail(status);

    BoardAssets_GetStats(&assets);
    /* 只有完整 HAS2 package 才建立可复用 hot cache。legacy HAS1 字体仍由 BoardAssets 自己维护兼容缓存，
     * 不通过这个通用 SDK 冒充可扩展资源包。更重要的是，冷读前后的 package generation 必须完全一致：
     * 一旦 Reload 在读取期间推进了 identity，即使读取本身 CRC 成功，也不能发布混合 generation 的 cache metadata。 */
    if (!assets.package_ready || !BoardAssets_HasAsset(cache->id)) {
        cache->last_status = BOARD_ASSETS_ERROR_MANIFEST_FORMAT;
        return app_assets_fail(cache->last_status);
    }
    if (!BoardAssets_IsPackageReady() || BoardAssets_GetGeneration() != generation_before) {
        cache->last_status = BOARD_ASSETS_ERROR_GENERATION;
        return app_assets_fail(cache->last_status);
    }

    cache->size = entry.size;
    cache->format = entry.format;
    cache->crc32 = entry.crc32;
    cache->generation = generation_before;
    cache->manifest_crc32 = assets.manifest_crc32;
    cache->asset_version = assets.asset_version;
    cache->ready = 1U;
    ++s_stats.cache_prepares;
    return BOARD_ASSETS_OK;
}

BoardAssets_Status AppAssets_EnsureCache(AppAssetCache *cache)
{
    /* 普通页面可以在每次 enter/build 无条件调用：已有当前 hot cache 时这里只读 RAM identity，
     * 不推进 cache_epoch、不使 borrowed view 失效，也绝不再次访问 QSPI。 */
    if (AppAssets_IsCacheReady(cache)) return BOARD_ASSETS_OK;
    return AppAssets_PrepareCache(cache);
}

BoardAssets_Status AppAssets_EnsureView(AppAssetCache *cache, AppAssetView *out_view)
{
    BoardAssets_Status status;
    if (out_view == NULL) return app_assets_fail(BOARD_ASSETS_ERROR_ARGUMENT);
    memset(out_view, 0, sizeof(*out_view));

    status = AppAssets_EnsureCache(cache);
    if (status != BOARD_ASSETS_OK) return status;
    if (!AppAssets_GetView(cache, out_view)) {
        /* cooperative 主循环下理论上不会从 EnsureCache(OK) 瞬间变 stale；保留明确错误，
         * 避免未来若引入新的 reload owner 时把空 view 当成功。 */
        return app_assets_fail(BOARD_ASSETS_ERROR_GENERATION);
    }
    return BOARD_ASSETS_OK;
}

BoardAssets_Status AppAssets_PrepareCaches(AppAssetCache *const *caches, uint32_t count)
{
    uint32_t i;
    if (!s_initialized || (count != 0U && caches == NULL)) return app_assets_fail(BOARD_ASSETS_ERROR_ARGUMENT);
    for (i = 0U; i < count; ++i) {
        BoardAssets_Status status;
        if (caches[i] == NULL) return app_assets_fail(BOARD_ASSETS_ERROR_ARGUMENT);
        status = AppAssets_PrepareCache(caches[i]);
        if (status != BOARD_ASSETS_OK) return status;
    }
    return BOARD_ASSETS_OK;
}

uint8_t AppAssets_IsCacheReady(AppAssetCache *cache)
{
    if (!s_initialized || cache == NULL || !cache->ready) return 0U;
    /* O(1) hot-path 先验证 cache 自身形状，再验证 package identity。这样即使业务误用了手工 BIND/内存被覆盖，
     * 也不会仅凭一个 ready=1 就把 NULL storage、越界 size 或零 epoch 的伪 cache 暴露成有效 view。
     * 这里仍然没有目录扫描、Stats memcpy 或 QSPI 访问。 */
    if (cache->id == BOARD_ASSET_NONE || cache->storage == NULL || cache->size == 0U ||
        cache->size > cache->capacity || cache->format == BOARD_ASSET_FORMAT_NONE ||
        cache->generation == 0U || cache->cache_epoch == 0U ||
        !BoardAssets_IsPackageReady() || cache->generation != BoardAssets_GetGeneration()) {
        cache->ready = 0U;
        ++s_stats.cache_stale;
        return 0U;
    }
    return 1U;
}

const void *AppAssets_GetData(AppAssetCache *cache)
{
    if (!AppAssets_IsCacheReady(cache)) return NULL;
    ++s_stats.cache_hits;
    return cache->storage;
}

uint8_t AppAssets_GetView(AppAssetCache *cache, AppAssetView *out_view)
{
    if (out_view == NULL) return 0U;
    memset(out_view, 0, sizeof(*out_view));
    if (!AppAssets_IsCacheReady(cache)) return 0U;
    out_view->id = cache->id;
    out_view->owner = cache;
    out_view->data = cache->storage;
    out_view->size = cache->size;
    out_view->format = cache->format;
    out_view->generation = cache->generation;
    out_view->cache_epoch = cache->cache_epoch;
    ++s_stats.cache_hits;
    return 1U;
}

uint8_t AppAssets_IsViewCurrent(const AppAssetView *view)
{
    const AppAssetCache *cache;
    if (!s_initialized || view == NULL || view->owner == NULL || view->data == NULL ||
        view->generation == 0U || view->cache_epoch == 0U) return 0U;

    cache = view->owner;
    if (!cache->ready || cache->storage == NULL || cache->storage != view->data || cache->id != view->id ||
        cache->id == BOARD_ASSET_NONE || cache->size == 0U || cache->size > cache->capacity ||
        cache->format == BOARD_ASSET_FORMAT_NONE || cache->size != view->size || cache->format != view->format ||
        cache->generation != view->generation || cache->cache_epoch != view->cache_epoch) return 0U;

    return (BoardAssets_IsPackageReady() && view->generation == BoardAssets_GetGeneration()) ? 1U : 0U;
}

uint32_t AppAssets_GetSize(AppAssetCache *cache)
{
    return AppAssets_IsCacheReady(cache) ? cache->size : 0U;
}

uint32_t AppAssets_GetFormat(AppAssetCache *cache)
{
    return AppAssets_IsCacheReady(cache) ? cache->format : (uint32_t)BOARD_ASSET_FORMAT_NONE;
}

void AppAssets_InvalidateCache(AppAssetCache *cache)
{
    if (cache == NULL) return;
    /* epoch 已耗尽时也必须先撤销 ready；不再尝试回绕 identity。 */
    (void)app_assets_advance_cache_epoch(cache);
    cache->ready = 0U;
    cache->size = 0U;
    cache->format = BOARD_ASSET_FORMAT_NONE;
    cache->crc32 = 0U;
    cache->generation = 0U;
    cache->manifest_crc32 = 0U;
    cache->asset_version = 0U;
}

static AppAssets_StorageTestStatus app_assets_storage_test_finish(AppAssets_StorageTestStatus status,
                                                                   BSP_W25Q64_Status qspi_status,
                                                                   uint32_t first_problem_offset,
                                                                   AppAssets_StorageTestResult *out_result)
{
    s_stats.last_storage_test = status;
    s_stats.last_storage_qspi_status = qspi_status;
    s_stats.last_storage_problem_offset = first_problem_offset;
    if (status != APP_ASSETS_STORAGE_TEST_OK) ++s_stats.storage_selftest_failures;
    if (out_result != NULL) {
        out_result->status = status;
        out_result->qspi_status = qspi_status;
        out_result->first_problem_offset = first_problem_offset;
    }
    return status;
}

AppAssets_StorageTestStatus AppAssets_RunStorageSelfTest(AppAssets_StorageTestResult *out_result)
{
    uint8_t pattern[APP_ASSETS_STORAGE_TEST_BYTES];
    uint32_t first_problem = 0xFFFFFFFFUL;
    BSP_W25Q64_Status qspi_status;
    uint32_t i;

    if (out_result != NULL) {
        out_result->status = APP_ASSETS_STORAGE_TEST_NOT_INITIALIZED;
        out_result->qspi_status = BSP_W25Q64_ERROR_NOT_READY;
        out_result->first_problem_offset = 0xFFFFFFFFUL;
    }
    if (!s_initialized) {
        return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_NOT_INITIALIZED,
                                              BSP_W25Q64_ERROR_NOT_READY, 0xFFFFFFFFUL, out_result);
    }
    ++s_stats.storage_selftests;

    /* IWDG 一旦启动硬件不能关闭，而一次 4KiB NOR erase 合法耗时可达秒级；这里必须在触碰 QSPI 前硬拒绝。 */
    if (FaultDiag_WatchdogIsStarted()) {
        return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_WATCHDOG_ACTIVE,
                                              BSP_W25Q64_ERROR_CONTEXT, 0xFFFFFFFFUL, out_result);
    }
    if (!BSP_W25Q64_IsReady()) {
        return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_QSPI_NOT_READY,
                                              BSP_W25Q64_ERROR_NOT_READY, 0xFFFFFFFFUL, out_result);
    }

    /* 起点故意放在 page 尾前16B，64B pattern 会跨越 256B 页边界，顺便验证自动分页。 */
    for (i = 0U; i < APP_ASSETS_STORAGE_TEST_BYTES; ++i) {
        pattern[i] = (uint8_t)(((i * 37U) ^ (i >> 1U) ^ 0xA5U) & 0xFFU);
    }

    qspi_status = BSP_W25Q64_EraseRangeChecked(BOARD_ASSETS_SELFTEST_SECTOR,
                                                BSP_W25Q64_SECTOR_SIZE, &first_problem);
    if (qspi_status != BSP_W25Q64_OK) {
        return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_PRE_ERASE,
                                              qspi_status, first_problem, out_result);
    }

    first_problem = 0xFFFFFFFFUL;
    qspi_status = BSP_W25Q64_ProgramChecked(APP_ASSETS_STORAGE_TEST_OFFSET, pattern,
                                            sizeof(pattern), &first_problem);
    if (qspi_status != BSP_W25Q64_OK) {
        /* 故意不做 cleanup erase：保留失败后的物理内容，方便断电前通过调试器/外部编程器取证。 */
        return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_PROGRAM,
                                              qspi_status, first_problem, out_result);
    }

    first_problem = 0xFFFFFFFFUL;
    qspi_status = BSP_W25Q64_EraseRangeChecked(BOARD_ASSETS_SELFTEST_SECTOR,
                                                BSP_W25Q64_SECTOR_SIZE, &first_problem);
    if (qspi_status != BSP_W25Q64_OK) {
        return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_POST_ERASE,
                                              qspi_status, first_problem, out_result);
    }

    return app_assets_storage_test_finish(APP_ASSETS_STORAGE_TEST_OK,
                                          BSP_W25Q64_OK, 0xFFFFFFFFUL, out_result);
}

const char *AppAssets_GetStorageTestStatusName(AppAssets_StorageTestStatus status)
{
    switch (status) {
    case APP_ASSETS_STORAGE_TEST_OK:              return "OK";
    case APP_ASSETS_STORAGE_TEST_NOT_INITIALIZED: return "NOT_INITIALIZED";
    case APP_ASSETS_STORAGE_TEST_WATCHDOG_ACTIVE: return "WATCHDOG_ACTIVE";
    case APP_ASSETS_STORAGE_TEST_QSPI_NOT_READY:  return "QSPI_NOT_READY";
    case APP_ASSETS_STORAGE_TEST_PRE_ERASE:       return "PRE_ERASE";
    case APP_ASSETS_STORAGE_TEST_PROGRAM:         return "PROGRAM";
    case APP_ASSETS_STORAGE_TEST_POST_ERASE:      return "POST_ERASE";
    default:                                      return "UNKNOWN";
    }
}

void AppAssets_GetStats(AppAssets_Stats *out_stats)
{
    if (out_stats == NULL) return;
    *out_stats = s_stats;
}
