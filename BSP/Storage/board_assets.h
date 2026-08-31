#ifndef BOARD_ASSETS_H
#define BOARD_ASSETS_H

/**
 * @file board_assets.h
 * @brief 板载 W25Q64 静态资源目录、自动 offset 布局和热缓存加载接口。
 *
 * @details
 * W25Q64 只承担“冷资源仓库”；运行期高频访问仍落在 RAM/SDRAM：
 * - LCD 6x12 ASCII 字体：W25Q64 -> AXI SRAM 1140B cache；
 * - LVGL 旋转 sprite atlas：W25Q64 -> WB SDRAM 518400B hot cache；
 * - LVGL tile sprite atlas：W25Q64 -> WB SDRAM 2076672B hot cache；
 * - LVGL UI14/UI18/UI24 字体：W25Q64 AFN1 冷副本 -> WB SDRAM hot cache -> AppFonts `lv_font_t`。
 *
 * 人类开发者禁止给单项资源手写 Flash offset。新增冷资源时只需要：
 * 1. 在 `BOARD_ASSETS_CATALOG(X)` 增加一行稳定 ID/format/size/flags 声明；
 * 2. factory 构建时由资源 owner 提供该 ID 对应的 RAM/Flash 源指针（仅 FONT6X12 是 BoardAssets 内建源）；
 * 3. 资源 owner/底层诊断按 ID 使用 `BoardAssets_ReadAsset()`；普通页面/业务代码优先使用上层 `AppAssets` hot-cache API，
 *    不直接依赖 W25Q64、manifest、CRC 或物理 offset。
 *
 * Factory layout 会根据 catalog 自动计算 offset。普通资源按 256B Page Program 边界紧凑排列；
 * 整包擦除仍自动扩展到 4KiB Sector 边界。这样增加/删除/扩大资源不会要求人工重算后续地址，
 * 同时最后一个 4KiB 自检扇区永远不会被生产资源占用。
 *
 * 当前物理保留区：
 * - `0x000000..0x000FFF`：Metadata + Asset Directory；
 * - `0x001000..`：自动布局的生产资源；
 * - `0x7FF000..0x7FFFFF`：W25Q64 受控读写自检专用扇区，永不分配生产资源。
 *
 * @par 工厂首刷
 * 推荐临时定义 `BOARD_ASSETS_FACTORY_PROVISION_ALL=1`。为兼容 R9 早期流程，旧宏
 * `BOARD_ASSETS_FACTORY_PROVISION_FONT=1` 也会启用同一套“完整冷资源包”首刷。
 * 工厂固件在 LVGL 初始化后用当前代码路径生成两套 atlas，并连同 6x12 字体和 UI14/UI18/UI24 AFN1 字体一次性写入 W25Q64；
 * 完成后删除工厂宏并重新烧正式固件。正式构建不携带完整字体常量，也不会把 atlas 像素编入 MCU Flash。
 */

#include "w25q64.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef BOARD_ASSETS_FACTORY_PROVISION_ALL
#define BOARD_ASSETS_FACTORY_PROVISION_ALL 0
#endif

/* R9 早期公开过该宏，继续兼容，避免旧生产说明/Keil Define 失效。 */
#ifndef BOARD_ASSETS_FACTORY_PROVISION_FONT
#define BOARD_ASSETS_FACTORY_PROVISION_FONT 0
#endif

#define BOARD_ASSETS_FACTORY_ENABLED \
    ((BOARD_ASSETS_FACTORY_PROVISION_ALL != 0) || (BOARD_ASSETS_FACTORY_PROVISION_FONT != 0))

#define BOARD_ASSETS_MAGIC                 0x32534148UL /**< 小端字节为 `HAS2`。 */
#define BOARD_ASSETS_VERSION               2UL
#define BOARD_ASSETS_LEGACY_MAGIC          0x31534148UL /**< R9 初版 `HAS1` 字体-only 包。 */
#define BOARD_ASSETS_LEGACY_VERSION        1UL
#define BOARD_ASSETS_METADATA_OFFSET       0x000000UL
#define BOARD_ASSETS_METADATA_BYTES        BSP_W25Q64_SECTOR_SIZE
#define BOARD_ASSETS_DATA_START            0x001000UL
#define BOARD_ASSETS_SELFTEST_SECTOR       0x007FF000UL
#define BOARD_ASSETS_MAX_ENTRIES           16U
#define BOARD_ASSETS_DEFAULT_ALIGNMENT     BSP_W25Q64_PAGE_SIZE

#define BOARD_ASSETS_FONT6X12_GLYPHS       95UL
#define BOARD_ASSETS_FONT6X12_ROWS         12UL
#define BOARD_ASSETS_FONT6X12_BYTES        (BOARD_ASSETS_FONT6X12_GLYPHS * BOARD_ASSETS_FONT6X12_ROWS)
#define BOARD_ASSETS_LVGL_ROT_ATLAS_BYTES  518400UL
#define BOARD_ASSETS_LVGL_TILE_ATLAS_BYTES 2076672UL
#define BOARD_ASSETS_LVGL_FONT_UI14_BYTES   8949UL
#define BOARD_ASSETS_LVGL_FONT_UI18_BYTES   13290UL
#define BOARD_ASSETS_LVGL_FONT_UI24_BYTES   20749UL

#define BOARD_ASSETS_MANIFEST_FLAG_COMPLETE (1UL << 0)
#define BOARD_ASSETS_ENTRY_FLAG_PRESENT     (1UL << 0)
#define BOARD_ASSETS_ENTRY_FLAG_IMMUTABLE   (1UL << 1)
#define BOARD_ASSETS_ENTRY_FLAG_HOT_CACHE   (1UL << 2)
#define BOARD_ASSETS_ENTRY_FLAG_REQUIRED    (1UL << 3)
#define BOARD_ASSETS_ENTRY_FLAG_KNOWN_MASK  (BOARD_ASSETS_ENTRY_FLAG_PRESENT | BOARD_ASSETS_ENTRY_FLAG_IMMUTABLE | \
                                              BOARD_ASSETS_ENTRY_FLAG_HOT_CACHE | BOARD_ASSETS_ENTRY_FLAG_REQUIRED)

/** @brief 常见冷资源 flags 组合，减少新增 catalog 项时重复手写位运算。 */
#define BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE \
    (BOARD_ASSETS_ENTRY_FLAG_PRESENT | BOARD_ASSETS_ENTRY_FLAG_IMMUTABLE | \
     BOARD_ASSETS_ENTRY_FLAG_HOT_CACHE | BOARD_ASSETS_ENTRY_FLAG_REQUIRED)
#define BOARD_ASSETS_FLAGS_OPTIONAL_HOT_CACHE \
    (BOARD_ASSETS_ENTRY_FLAG_PRESENT | BOARD_ASSETS_ENTRY_FLAG_IMMUTABLE | BOARD_ASSETS_ENTRY_FLAG_HOT_CACHE)

/** @brief 每类资源的 ABI/像素布局版本；生成算法或二进制布局变化时必须递增。 */
typedef enum {
    BOARD_ASSET_FORMAT_NONE = 0U,
    BOARD_ASSET_FORMAT_FONT6X12_V1 = 0x00010001UL,
    BOARD_ASSET_FORMAT_LVGL_ROT_ARGB8888_V1 = 0x00020001UL,
    BOARD_ASSET_FORMAT_LVGL_TILE_ARGB8888_V1 = 0x00030001UL,
    BOARD_ASSET_FORMAT_LVGL_FONT_UI14_AFN1_V1 = 0x00040001UL,
    BOARD_ASSET_FORMAT_LVGL_FONT_UI18_AFN1_V1 = 0x00050001UL,
    BOARD_ASSET_FORMAT_LVGL_FONT_UI24_AFN1_V1 = 0x00060001UL
} BoardAsset_Format;

/**
 * @brief 冷资源 catalog 的唯一人工声明区。
 * @details `X(symbol,id,format,size,alignment,flags)`；offset 故意不存在于这里，由 factory allocator 自动生成。
 *          ID/format 一旦随量产资源发布就只能新增或递增 format，禁止复用旧值表示不同二进制 ABI。
 */
#define BOARD_ASSETS_CATALOG(X) \
    X(FONT6X12,          1U, BOARD_ASSET_FORMAT_FONT6X12_V1,             BOARD_ASSETS_FONT6X12_BYTES,         BOARD_ASSETS_DEFAULT_ALIGNMENT, BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE) \
    X(LVGL_ROT_ATLAS,    2U, BOARD_ASSET_FORMAT_LVGL_ROT_ARGB8888_V1,    BOARD_ASSETS_LVGL_ROT_ATLAS_BYTES,   BOARD_ASSETS_DEFAULT_ALIGNMENT, BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE) \
    X(LVGL_TILE_ATLAS,   3U, BOARD_ASSET_FORMAT_LVGL_TILE_ARGB8888_V1,   BOARD_ASSETS_LVGL_TILE_ATLAS_BYTES,  BOARD_ASSETS_DEFAULT_ALIGNMENT, BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE) \
    X(LVGL_FONT_UI_14,   4U, BOARD_ASSET_FORMAT_LVGL_FONT_UI14_AFN1_V1, BOARD_ASSETS_LVGL_FONT_UI14_BYTES,   BOARD_ASSETS_DEFAULT_ALIGNMENT, BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE) \
    X(LVGL_FONT_UI_18,   5U, BOARD_ASSET_FORMAT_LVGL_FONT_UI18_AFN1_V1, BOARD_ASSETS_LVGL_FONT_UI18_BYTES,   BOARD_ASSETS_DEFAULT_ALIGNMENT, BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE) \
    X(LVGL_FONT_UI_24,   6U, BOARD_ASSET_FORMAT_LVGL_FONT_UI24_AFN1_V1, BOARD_ASSETS_LVGL_FONT_UI24_BYTES,   BOARD_ASSETS_DEFAULT_ALIGNMENT, BOARD_ASSETS_FLAGS_REQUIRED_HOT_CACHE)

/** @brief 稳定 Asset ID；业务层只依赖 ID，不依赖 W25Q64 物理 offset。 */
typedef enum {
    BOARD_ASSET_NONE = 0U,
#define BOARD_ASSETS_DECLARE_ID(symbol, id, format, size, alignment, flags) BOARD_ASSET_##symbol = (id),
    BOARD_ASSETS_CATALOG(BOARD_ASSETS_DECLARE_ID)
#undef BOARD_ASSETS_DECLARE_ID
} BoardAsset_Id;

enum {
    BOARD_ASSETS_CATALOG_COUNT =
#define BOARD_ASSETS_COUNT_ONE(symbol, id, format, size, alignment, flags) +1
        0 BOARD_ASSETS_CATALOG(BOARD_ASSETS_COUNT_ONE)
#undef BOARD_ASSETS_COUNT_ONE
};

/**
 * @brief 从唯一 catalog 自动导出的编译期常量，供高层 `AppAssets` 宏使用。
 * @details 人类开发者不再重复填写 size/format/alignment；新增 catalog 项后 `BOARD_ASSET_SIZE_<SYMBOL>`、
 *          `BOARD_ASSET_FORMAT_<SYMBOL>`、`BOARD_ASSET_ALIGNMENT_<SYMBOL>`、`BOARD_ASSET_FLAGS_<SYMBOL>` 自动出现。
 *          R9 早期的 `BOARD_ASSET_FORMAT_VALUE_<SYMBOL>` 作为兼容别名继续保留。
 */
enum {
#define BOARD_ASSETS_DECLARE_CONSTANTS(symbol, id, format, size, alignment, flags) \
    BOARD_ASSET_SIZE_##symbol = (size), \
    BOARD_ASSET_FORMAT_##symbol = (format), \
    BOARD_ASSET_FORMAT_VALUE_##symbol = BOARD_ASSET_FORMAT_##symbol, /* R9 早期名字：保留源码兼容。 */ \
    BOARD_ASSET_ALIGNMENT_##symbol = (alignment), \
    BOARD_ASSET_FLAGS_##symbol = (flags),
    BOARD_ASSETS_CATALOG(BOARD_ASSETS_DECLARE_CONSTANTS)
#undef BOARD_ASSETS_DECLARE_CONSTANTS
};

typedef enum {
    BOARD_ASSETS_OK = 0,
    BOARD_ASSETS_ERROR_QSPI,
    BOARD_ASSETS_ERROR_MANIFEST_READ,
    BOARD_ASSETS_ERROR_MANIFEST_FORMAT,
    BOARD_ASSETS_ERROR_MANIFEST_CRC,
    BOARD_ASSETS_ERROR_ASSET_NOT_FOUND,
    BOARD_ASSETS_ERROR_ASSET_SIZE,
    BOARD_ASSETS_ERROR_ASSET_READ,
    BOARD_ASSETS_ERROR_ASSET_CRC,
    BOARD_ASSETS_ERROR_FACTORY_DISABLED,
    BOARD_ASSETS_ERROR_FACTORY_SOURCE,
    BOARD_ASSETS_ERROR_FACTORY_LAYOUT,
    BOARD_ASSETS_ERROR_FACTORY_ERASE,
    BOARD_ASSETS_ERROR_FACTORY_WRITE,
    BOARD_ASSETS_ERROR_FACTORY_VERIFY,
    BOARD_ASSETS_ERROR_CATALOG,
    BOARD_ASSETS_ERROR_GENERATION,
    BOARD_ASSETS_ERROR_ARGUMENT
} BoardAssets_Status;

/** @brief HAS2 manifest 头；固定 32B。manifest_crc32 计算时本字段自身按 0 处理。 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t header_bytes;
    uint32_t entry_bytes;
    uint32_t entry_count;
    uint32_t total_bytes;
    uint32_t flags;
    uint32_t manifest_crc32;
} BoardAssets_Header;

/** @brief 目录项；固定 24B。offset 由 factory layout 自动生成，业务代码禁止硬编码。 */
typedef struct {
    uint32_t id;
    uint32_t format;
    uint32_t offset;
    uint32_t size;
    uint32_t crc32;
    uint32_t flags;
} BoardAssets_Entry;

/** @brief 固件内的 catalog 描述；name/alignment 不写入 W25Q64，只服务开发与校验。 */
typedef struct {
    BoardAsset_Id id;
    const char *name;
    uint32_t format;
    uint32_t size;
    uint32_t alignment;
    uint32_t flags;
} BoardAssets_CatalogInfo;

/**
 * @brief Factory 动态资源源描述。
 * @details 字体由 BoardAssets 内部提供；LVGL atlas 等由各自 owner 在 factory 阶段把已经生成好的像素指针传进来。
 *          调用者不提供 offset，allocator 会根据 catalog 自动放置。
 */
typedef struct {
    BoardAsset_Id id;
    const void *data;
    uint32_t size;
} BoardAssets_FactorySource;

#define BOARD_ASSETS_FACTORY_SOURCE(asset_id, pointer, bytes) \
    { (asset_id), (const void *)(pointer), (uint32_t)(bytes) }

/**
 * @brief Factory 数组/静态对象便捷源声明：自动使用 `sizeof(object)`，避免人类重复填写字节数。
 * @note 推荐传数组或完整静态对象；若误传普通指针，`sizeof(pointer)` 会在 Factory source 校验阶段因 size 不符而在擦除前失败。
 */
#define BOARD_ASSETS_FACTORY_SOURCE_AUTO(asset_id, object) \
    BOARD_ASSETS_FACTORY_SOURCE((asset_id), (object), sizeof(object))

/**
 * @brief 最推荐的 Factory source 声明：只写 catalog symbol + 数据指针，ID 和 size 都自动来自唯一 catalog。
 * @details 与 `BOARD_ASSETS_FACTORY_SOURCE_AUTO()` 不同，本宏可以安全接收运行时生成像素的普通指针，
 *          不依赖 `sizeof(pointer)`；因此 atlas/image/font owner 无需再次手填 size，也不会因指针宽度误判。
 * @example `BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(LVGL_TILE_ATLAS, generated_pixels)`
 */
#define BOARD_ASSETS_FACTORY_SOURCE_SYMBOL(symbol, pointer) \
    BOARD_ASSETS_FACTORY_SOURCE(BOARD_ASSET_##symbol, (pointer), BOARD_ASSET_SIZE_##symbol)

/** @brief 资源层运行时状态。 */
typedef struct {
    BoardAssets_Status last_error;
    uint32_t generation;          /**< RAM 中 manifest/runtime identity 的单调代数；Reload 会推进，供 hot-cache O(1) 失效判断。 */
    uint32_t asset_version;
    uint32_t manifest_crc32;
    uint32_t package_bytes;
    uint32_t planned_package_bytes; /**< 当前固件 catalog 全量自动布局后的逻辑结尾；无需访问 W25Q64。 */
    uint32_t planned_erase_bytes;   /**< 当前 catalog 从 offset 0 起首刷时需要擦除的 4KiB 对齐字节数。 */
    uint32_t free_bytes;            /**< 当前 catalog 全量布局结尾到 self-test sector 之前剩余的可分配字节。 */
    uint32_t expected_font_crc32;
    uint32_t actual_font_crc32;
    uint32_t asset_reads;
    uint32_t asset_crc_failures;
    uint32_t factory_first_mismatch_offset; /**< 最近一次 factory 逐字节 read-back 首个不一致绝对偏移；无不一致为 0xFFFFFFFF。 */
    uint32_t factory_first_programmed_offset; /**< 最近一次 factory 擦除态复核首个非 0xFF 偏移；擦除验证通过为 0xFFFFFFFF。 */
    uint16_t entry_count;
    uint8_t qspi_ready;
    uint8_t package_ready;       /**< 1=HAS2 目录结构/版本/范围/manifest CRC 均有效且本固件所有 required 资源均登记。 */
    uint8_t legacy_v1;           /**< 1=仅识别到旧 HAS1 字体包；字体可用，但 LVGL atlas 不满足当前生产资源合同。 */
    uint8_t font_ready;
    uint8_t rot_atlas_present;
    uint8_t tile_atlas_present;
    uint8_t factory_support;
    uint8_t factory_provisioned;
} BoardAssets_Stats;

/** @brief 初始化 W25Q64 资源层并加载 6x12 字体热缓存。 */
BoardAssets_Status BoardAssets_Init(void);

/** @brief 重新解析当前 W25Q64 manifest 并重新加载字体；工厂首刷完成后使用。 */
BoardAssets_Status BoardAssets_Reload(void);

/** @return 1=当前 HAS2 完整目录结构有效且满足本固件 required catalog；0=无效/旧 HAS1/未烧录。 */
uint8_t BoardAssets_IsPackageReady(void);

/**
 * @return 当前资源运行时 identity 代数；每次 `BoardAssets_Reload()` 一开始就推进。
 * @details 这是纯 RAM O(1) 查询，不访问 QSPI。高层 hot cache 可只比较该值判断 manifest 是否在自己加载后发生过变化，
 *          避免在每帧路径重复扫描目录或复制整份统计。0 保留为“尚未发生过 Reload”。generation 绝不回绕；
 *          极端达到 UINT32_MAX 后 Reload/Factory 会返回 `BOARD_ASSETS_ERROR_GENERATION`，要求重启而不是复用历史 identity。
 */
uint32_t BoardAssets_GetGeneration(void);

/** @return 当前固件 catalog 项数；与物理 W25Q64 offset 无关。 */
uint32_t BoardAssets_GetCatalogCount(void);

/** @brief 按 catalog 下标取得开发信息。 @return 1=成功；0=越界/参数非法。 */
uint8_t BoardAssets_GetCatalogInfo(uint32_t index, BoardAssets_CatalogInfo *out_info);

/** @brief 取得资源的人类可读稳定短名；未知 ID 返回 `unknown`。 */
const char *BoardAssets_GetAssetName(BoardAsset_Id id);

/** @brief 把资源层状态码转换成人类可读稳定短名，便于串口/生产日志定位；未知值返回 `UNKNOWN`。 */
const char *BoardAssets_GetStatusName(BoardAssets_Status status);

/** @return 1=指定 Asset ID 在当前 HAS2 manifest 中存在且 ABI/大小满足本固件合同。 */
uint8_t BoardAssets_HasAsset(BoardAsset_Id id);

/**
 * @brief 按 Asset ID 从 W25Q64 读入 RAM/SDRAM 并执行该项 CRC32。
 * @param id 资源 ID。
 * @param dst 目标可写内存。
 * @param dst_bytes 目标缓冲容量；必须至少等于目录声明的资源 size。
 * @return 成功时为 BOARD_ASSETS_OK；失败不会修改资源 offset/硬件配置。
 */
BoardAssets_Status BoardAssets_ReadAsset(BoardAsset_Id id, void *dst, uint32_t dst_bytes);

/** @brief 查询指定资源目录项。 @return 1=存在并写入 out_entry；0=不存在/参数非法。 */
uint8_t BoardAssets_GetEntry(BoardAsset_Id id, BoardAssets_Entry *out_entry);

/**
 * @brief 查询“当前固件 catalog 全量布局”下某项会被自动分配到的诊断地址，不访问 W25Q64。
 * @details 仅帮助人类开发者预览 allocator 结果；`crc32` 固定为 0，业务代码仍禁止依赖该 offset。
 *          若未来 catalog 引入可选资源而 factory 没提供该项，实际包会自动跳过该项，后续 offset 可因此变化。
 * @return 1=catalog/布局有效且找到 ID；0=catalog 非法、容量不足、ID 不存在或参数非法。
 */
uint8_t BoardAssets_GetPlannedEntry(BoardAsset_Id id, BoardAssets_Entry *out_entry);

/** @return 1=完整 95 字符字体已经校验并加载到 AXI SRAM。 */
uint8_t BoardAssets_IsFont6x12Ready(void);

/** @brief 返回指定可打印 ASCII 字形 12 行位图；资源不可用时返回极小回退字形。 */
const uint8_t *BoardAssets_GetFont6x12Glyph(uint32_t glyph_index);

/**
 * @return 1=本构建启用了工厂资源首刷，且当前 manifest/font 尚未满足 HAS2 required catalog。
 * @note MiB 级 atlas payload 不在本轻量查询中重复整包 CRC；factory 启动流程会实际读取 atlas 并逐项 CRC，失败再重建整包。
 * @note runtime generation 已耗尽时返回0，因为本次上电周期不能再安全发布新 package；显式 FactoryProvision 也会在擦写前返回 GENERATION。
 */
uint8_t BoardAssets_IsFactoryProvisionRequired(void);

/**
 * @brief 根据 catalog + 调用者动态源自动布局并写入完整 HAS2 包。
 * @details
 * - 字体源由本模块内部自动提供，调用者不需要重复传入；
 * - atlas/图片等由 owner 通过 `BoardAssets_FactorySource[]` 传入；
 * - required 资源缺源、重复源、size 不符都会在擦除之前失败；
 * - offset 由 catalog 的 alignment 自动计算；先全范围擦除并验证 0xFF，再逐项写入并逐字节 read-back；
 * - Directory 写入后先逐字节验证，Header 的 COMPLETE+manifest CRC 最后写入并再次验证，避免半成品被发布；
 * - 不允许任何调用者指定物理 offset。
 * @param sources 调用者拥有的动态资源源数组；没有动态源时可为 NULL。
 * @param source_count 数组项数。
 */
BoardAssets_Status BoardAssets_FactoryProvision(const BoardAssets_FactorySource *sources, uint32_t source_count);

/** @brief 取得资源层诊断快照。 */
void BoardAssets_GetStats(BoardAssets_Stats *out_stats);

#ifdef __cplusplus
}
#endif

#endif
