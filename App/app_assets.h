#ifndef APP_ASSETS_H
#define APP_ASSETS_H

/**
 * @file app_assets.h
 * @brief 普通业务模块使用的板载资源薄 SDK：Asset ID -> 已 CRC 验证的 RAM/SDRAM hot cache。
 *
 * @details
 * 本层建立在 `BoardAssets/HAS2` 之上，不改变 W25Q64 物理驱动，不允许业务代码指定 Flash offset。
 * 普通开发者最推荐的模式是：
 *
 * @code
 * // 只写资源符号，不写 size、不写 W25Q64 offset、不手选 SDRAM 地址。
 * APP_ASSET_CACHE_DEFINE(g_logo_cache, LVGL_TILE_ATLAS);
 *
 * AppAssetView logo;
 * if (AppAssets_EnsureView(&g_logo_cache, &logo) == BOARD_ASSETS_OK) {
 *     const void *pixels = logo.data;
 * }
 * @endcode
 *
 * `APP_ASSET_CACHE_DEFINE()` 会从唯一 `BOARD_ASSETS_CATALOG()` 自动取得字节数，并把像素缓存放到
 * `LVGL_MEM_ASSET`（当前 WB SDRAM）。启动期 `PrepareCache()` 只读 W25Q64 一次并执行 HAS2 CRC；
 * 后续页面可重复调用 `EnsureCache/EnsureView()`；cache 仍有效时只做 O(1) RAM identity 检查，不再触发 QSPI。
 */

#include "board_assets.h"
#include "bsp_memory.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 开发/bring-up 构建可选的一次启动 W25Q64 自检；默认关闭，Production 必须保持 0。
 * @details 设为1后 `App_Init()` 会在 IWDG 启动前自动测试 BoardAssets 保留的最后 4KiB self-test sector，
 *          成功后再次擦成0xFF，不会触碰生产资源。
 */
#ifndef APP_ASSETS_BOOT_STORAGE_SELFTEST
#define APP_ASSETS_BOOT_STORAGE_SELFTEST 0
#endif

#if (APP_ASSETS_BOOT_STORAGE_SELFTEST != 0) && (APP_ASSETS_BOOT_STORAGE_SELFTEST != 1)
#error "APP_ASSETS_BOOT_STORAGE_SELFTEST must be 0 or 1"
#endif

typedef struct {
    BoardAsset_Id id;                /**< 稳定 Asset ID。 */
    void *storage;                   /**< 调用者拥有的 hot-cache 存储。 */
    uint32_t capacity;               /**< storage 容量。 */
    uint32_t size;                   /**< 成功加载后的真实资源大小。 */
    uint32_t format;                 /**< 成功加载后的资源 ABI format。 */
    uint32_t crc32;                  /**< 当前 HAS2 entry CRC。 */
    uint32_t generation;             /**< 加载时 `BoardAssets_GetGeneration()`；用于 package 级 O(1) 身份判断。 */
    uint32_t cache_epoch;            /**< 本 cache 每次 Prepare/Invalidate 都推进且绝不回绕；耗尽后 cache 拒绝再 Prepare。 */
    uint32_t manifest_crc32;         /**< 加载时 manifest CRC，仅用于诊断。 */
    uint32_t asset_version;          /**< 加载时 HAS2 package version，仅用于诊断。 */
    BoardAssets_Status last_status;  /**< 本 cache 最近一次 prepare 结果。 */
    uint8_t ready;                   /**< 1=缓存内容已完整读取并 CRC 验证。 */
    uint8_t reserved[3];
} AppAssetCache;

typedef struct {
    BoardAsset_Id id;
    const char *name;
    uint32_t size;
    uint32_t format;
    uint32_t crc32;
    uint32_t flags;
} AppAssetInfo;

/**
 * @brief 一次 hot-cache 查询得到的借用 RAM 视图；不包含任何 W25Q64 物理 offset。
 * @warning `owner` 与 `data` 都是借用关系。来源 `AppAssetCache` 及其 storage 必须至少活到 view 最后一次使用/校验之后；
 *          推荐使用全局/静态 `APP_ASSET_CACHE_DEFINE()`。不要从函数内局部 `AppAssetCache` 返回或长期保存 view。
 */
typedef struct {
    BoardAsset_Id id;
    const AppAssetCache *owner;      /**< 借用来源；只用于 O(1) epoch 校验，不拥有 cache。 */
    const void *data;
    uint32_t size;
    uint32_t format;
    uint32_t generation;             /**< 取得 view 时的 HAS2 package generation。 */
    uint32_t cache_epoch;            /**< 取得 view 时的 cache-local epoch；Prepare/Invalidate 后立即失效。 */
} AppAssetView;

typedef enum {
    APP_ASSETS_STORAGE_TEST_OK = 0U,
    APP_ASSETS_STORAGE_TEST_NOT_INITIALIZED,
    APP_ASSETS_STORAGE_TEST_WATCHDOG_ACTIVE,
    APP_ASSETS_STORAGE_TEST_QSPI_NOT_READY,
    APP_ASSETS_STORAGE_TEST_PRE_ERASE,
    APP_ASSETS_STORAGE_TEST_PROGRAM,
    APP_ASSETS_STORAGE_TEST_POST_ERASE
} AppAssets_StorageTestStatus;

typedef struct {
    AppAssets_StorageTestStatus status; /**< 自检阶段结果。 */
    BSP_W25Q64_Status qspi_status;      /**< 失败阶段对应的底层 W25Q64 状态。 */
    uint32_t first_problem_offset;      /**< 冲突/Verify/擦除残留的首个绝对偏移；无证据时为 UINT32_MAX。 */
} AppAssets_StorageTestResult;

typedef struct {
    BoardAssets_Status last_error;   /**< 最近一次高层资源错误；成功不会清除历史错误。 */
    uint32_t loads;                  /**< 一次性 `AppAssets_Load()` 成功次数。 */
    uint32_t cache_prepares;         /**< hot cache 成功准备次数。 */
    uint32_t cache_hits;             /**< `GetData()` 命中仍有效缓存次数。 */
    uint32_t cache_stale;            /**< package identity 改变或 ready cache 元数据形状非法而自动失效的次数。 */
    uint32_t failures;               /**< 高层资源调用失败累计。 */
    uint32_t storage_selftests;      /**< 保留 4KiB sector 一键自检调用次数。 */
    uint32_t storage_selftest_failures; /**< 自检失败次数。 */
    AppAssets_StorageTestStatus last_storage_test; /**< 最近一次自检阶段结果。 */
    BSP_W25Q64_Status last_storage_qspi_status;    /**< 最近一次自检底层 W25Q64 状态。 */
    uint32_t last_storage_problem_offset;          /**< 最近一次自检首个问题偏移；无问题为 UINT32_MAX。 */
} AppAssets_Stats;

#define APP_ASSET_CACHE_INITIALIZER(asset_id, buffer, buffer_bytes) \
    { (asset_id), (void *)(buffer), (uint32_t)(buffer_bytes), 0U, 0U, 0U, 0U, 0U, 0U, 0U, BOARD_ASSETS_OK, 0U, {0U,0U,0U} }

/**
 * @brief 最推荐的 hot-cache 声明：size 自动来自 catalog，存储自动进入 WB SDRAM `LVGL_MEM_ASSET`。
 * @param name 生成的 `AppAssetCache` 变量名。
 * @param symbol `BOARD_ASSETS_CATALOG()` 中的 symbol，例如 `LVGL_TILE_ATLAS`，不要写 `BOARD_ASSET_` 前缀。
 * @note 宏应放在 `.c` 文件全局作用域；对应 SDRAM 段为 UNINIT，内容只能在 FMC 初始化后的 `PrepareCache()` 后读取。
 */
#define APP_ASSET_CACHE_DEFINE(name, symbol) \
    static uint8_t name##_storage[BOARD_ASSET_SIZE_##symbol] LVGL_MEM_ASSET; \
    static AppAssetCache name = APP_ASSET_CACHE_INITIALIZER(BOARD_ASSET_##symbol, name##_storage, sizeof(name##_storage))

/**
 * @brief 把调用者已有存储显式绑定成 cache。容量必须显式传入，故意不使用 `sizeof(buffer)` 猜测，避免普通指针被误算成 4B。
 * @example `static AppAssetCache cache = APP_ASSET_CACHE_BIND(BOARD_ASSET_FOO, storage, sizeof(storage));`
 * @warning 若会通过 `AppAssets_GetView()` 借出 view，cache 与 storage 必须具有不短于 view 的生命周期；推荐静态/全局存储。
 */
#define APP_ASSET_CACHE_BIND(asset_id, buffer, buffer_bytes) \
    APP_ASSET_CACHE_INITIALIZER((asset_id), (buffer), (buffer_bytes))

/** @brief 初始化高层统计；不触碰 W25Q64/manifest，由 App_Init() 在 BoardAssets_Init() 后调用。 */
void AppAssets_Init(void);

/**
 * @brief 一次性按 Asset ID 读取资源并做完整 CRC，适合不需要长期缓存的启动/低频逻辑。
 * @param id 稳定 Asset ID。
 * @param dst 目标 RAM/SDRAM。
 * @param capacity 目标容量；无需提前查询资源 size，小于实际 size 会返回 `BOARD_ASSETS_ERROR_ASSET_SIZE`。
 * @param out_info 可选输出资源 name/size/format/crc/flags。
 * @details 冷读只在读取前后 HAS2 package generation 保持一致时发布 `out_info`；若期间 package identity 改变，
 *          返回 `BOARD_ASSETS_ERROR_GENERATION`。失败时 dst 可能已被部分/完整覆盖，调用者不得把它当作已发布资源。
 */
BoardAssets_Status AppAssets_Load(BoardAsset_Id id, void *dst, uint32_t capacity, AppAssetInfo *out_info);

/**
 * @brief 准备一个 `AppAssetCache`；成功后该资源的运行期访问不再触发 W25Q64。
 * @details Prepare 一开始先推进不回绕 cache epoch，使所有旧 view 立即 stale；只有冷读成功且读取前后
 *          HAS2 package generation 稳定时才重新发布 ready/size/format/generation。
 * @return BoardAssets 状态码。
 */
BoardAssets_Status AppAssets_PrepareCache(AppAssetCache *cache);

/**
 * @brief 推荐给普通页面的“确保 hot cache 已就绪”入口。
 * @details cache 与当前 HAS2 generation 已匹配时只做 O(1) RAM 状态检查并立即返回 OK；仅首次、主动
 *          `InvalidateCache()` 或 package Reload 后才真正从 W25Q64 重新读取/CRC。页面 enter/build 可以放心重复调用。
 */
BoardAssets_Status AppAssets_EnsureCache(AppAssetCache *cache);

/**
 * @brief 一步确保 cache 并取得 generation/epoch-safe borrowed view。
 * @details 最适合页面使用：热缓存已存在时不访问 QSPI；需要冷加载时自动 Prepare，成功后填充 view。
 * @warning view 仍是借用关系；跨帧长期保存时应在使用前 `AppAssets_IsViewCurrent()`，或每次重新调用本函数。
 */
BoardAssets_Status AppAssets_EnsureView(AppAssetCache *cache, AppAssetView *out_view);

/**
 * @brief 顺序准备多个 cache；任一项失败立即返回该错误，之前成功项仍保持 ready。
 */
BoardAssets_Status AppAssets_PrepareCaches(AppAssetCache *const *caches, uint32_t count);

/**
 * @brief 判断 cache 是否仍与当前 HAS2 manifest 匹配。
 * @details 若 Factory/Reload 改变 package identity，或 ready cache 自身出现 NULL storage、size>capacity、零 generation/epoch
 *          等非法形状，会自动把 ready 清零，防止业务继续发布伪 hot view。热路径仍只做常数次 RAM 字段检查 +
 *          `package_ready/generation` identity 检查，不扫描目录、不复制统计、更不会访问 QSPI。
 */
uint8_t AppAssets_IsCacheReady(AppAssetCache *cache);

/** @brief 返回 hot-cache 数据指针；只有 `IsCacheReady()` 成立才返回非 NULL。 */
const void *AppAssets_GetData(AppAssetCache *cache);

/**
 * @brief 一次取得 data+size+format 视图，避免页面热路径连续调用三个 getter。
 * @return 1=cache 仍与当前 HAS2 generation 匹配并写入 view；0=无效/stale，同时把 view 清零。
 */
uint8_t AppAssets_GetView(AppAssetCache *cache, AppAssetView *out_view);

/**
 * @brief 判断之前取得的 view 是否仍属于当前 HAS2 generation 且来源 cache 未发生 Prepare/Invalidate。
 * @details 同时验证 owner cache 的基本形状、storage/data 身份、RAM 中的 package-ready/generation 与 cache-local epoch，不访问 QSPI。
 *          这样即使一次 PrepareCache() 中途读失败并部分覆盖 storage，旧 view 也会在 Prepare 开始时立即失效。
 *          若业务需要跨帧保存 view，应在使用前调用本函数；
 *          更推荐在每次页面需要资源时直接 `AppAssets_GetView()`，避免长期持有借用视图。
 */
uint8_t AppAssets_IsViewCurrent(const AppAssetView *view);

/** @brief 返回 hot-cache 资源大小；cache 不再有效时返回 0。 */
uint32_t AppAssets_GetSize(AppAssetCache *cache);

/** @brief 返回 hot-cache 资源 format；cache 不再有效时返回 `BOARD_ASSET_FORMAT_NONE`。 */
uint32_t AppAssets_GetFormat(AppAssetCache *cache);

/** @brief 主动使一个 cache 失效，不清零大块像素内存；下一次 PrepareCache 会重新从 W25Q64 CRC 加载。 */
void AppAssets_InvalidateCache(AppAssetCache *cache);

/**
 * @brief 一键测试 W25Q64 读/擦/跨页 Program/read-back，只使用 BoardAssets 永久保留的最后 4KiB self-test sector。
 * @details 流程固定为“checked erase -> 跨 256B page checked program -> checked erase”。成功后 sector 恢复全0xFF。
 *          任一步失败都会保留阶段/底层状态/首个问题偏移；Program/Verify 失败时故意不再自动擦除，以保存现场证据。
 * @warning 该接口会执行阻塞 NOR erase，只允许在 `FaultDiag_WatchdogStart()` 之前的主循环线程上下文调用；
 *          IWDG 已启动时会在触碰 QSPI 之前返回 `APP_ASSETS_STORAGE_TEST_WATCHDOG_ACTIVE`。
 */
AppAssets_StorageTestStatus AppAssets_RunStorageSelfTest(AppAssets_StorageTestResult *out_result);

/** @brief 自检状态稳定英文短名，便于 UART/生产日志。 */
const char *AppAssets_GetStorageTestStatusName(AppAssets_StorageTestStatus status);

/** @brief 取得高层资源 SDK 统计。 */
void AppAssets_GetStats(AppAssets_Stats *out_stats);

#ifdef __cplusplus
}
#endif

#endif
