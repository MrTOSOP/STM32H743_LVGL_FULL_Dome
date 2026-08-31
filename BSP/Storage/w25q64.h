#ifndef BSP_W25Q64_H
#define BSP_W25Q64_H

/**
 * @file w25q64.h
 * @brief FK743M5-XIH6 板载 W25Q64（8 MiB）串行 NOR Flash 的板级驱动接口。
 *
 * @details
 * 外设 ownership 由 CubeMX `.ioc` 统一管理：PG6=NCS、PF8=IO0、PF9=IO1、PF7=IO2、PF6=IO3、PF10=CLK，
 * `MX_QUADSPI_Init()` 建立 240MHz D1HCLK kernel / prescaler 5 = 40MHz、8MiB FlashSize。
 * CubeMX 同时占用 IO2/IO3 以完整表达板级连线并防止后续引脚冲突；当前驱动仍使用 1-1-1 SDR 指令/地址/数据，不启用 QE/四线模式。
 *
 * @note 本模块只使用 CubeMX 生成的 `hqspi` + HAL_QSPI API，不直接配置 GPIO/RCC/QUADSPI 寄存器。
 * @note API 面向裸机 cooperative 主循环。驱动内部有原子 owner，第二调用者会返回 BUSY；ISR/DMA callback 或调用者处于
 *       PRIMASK/BASEPRI/FAULTMASK critical context 时会被硬拒绝为 CONTEXT，防止阻塞 HAL QSPI 在 SysTick/可重入性无法证明的上下文里运行。页面/业务资源继续走 AppAssets/BoardAssets/HAS2。
 *
 * @par 人类工程师推荐使用顺序
 * 1. 正常固件只在启动阶段调用一次 `BSP_W25Q64_Init()`；随后资源层使用 `BSP_W25Q64_Read()`。
 * 2. bring-up/维修先看 `BSP_W25Q64_GetStats()`：确认 `ready=1`、`geometry_valid=1`、`contract_valid=1`、40 MHz、JEDEC 容量码 0x17，
 *    再看 SR1/SR2、`status3_supported/status3_valid`、`array_protected/individual_block_protect` 和最近操作/错误。
 * 3. Program/Erase 只用于 factory/诊断；调用者负责选择不属于生产资源的安全区域。驱动会检查范围、页边界、BUSY/WEL、BP/CMP，
 *    并在 SR3 有效时检查 WPS；但**不会**为了“方便”自动清状态寄存器/QE/WPS/保护位、不会发送 Individual Block Unlock，
 *    也不会替调用者选择资产 offset。
 * 4. 写/擦后建议立即用 `BSP_W25Q64_Verify()` / `BSP_W25Q64_CheckErased()` 做 read-back；HAS2 Factory 已经强制执行。
 * 5. 超时/总线错误使 `ready` 失效后，先保存 stats，再由主循环显式调用 `BSP_W25Q64_Recover()`；不要在失败点无限自动重试。
 */

#include "stm32h7xx_hal.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_W25Q64_CAPACITY_BYTES      0x00800000UL /**< W25Q64 标称容量：64 Mbit = 8 MiB。 */
#define BSP_W25Q64_SECTOR_SIZE         4096UL       /**< 4 KiB 最小扇区擦除粒度。 */
#define BSP_W25Q64_PAGE_SIZE           256UL        /**< Page Program 单页最大字节数。 */
#define BSP_W25Q64_BLOCK64_SIZE         65536UL      /**< 64 KiB Block Erase 粒度；大资源工厂首刷优先使用。 */
#define BSP_W25Q64_EXPECTED_MFR_ID     0xEFU        /**< Winbond JEDEC 厂商号。 */
#define BSP_W25Q64_EXPECTED_CAPACITY_ID 0x17U       /**< 64 Mbit JEDEC 容量码。 */
#define BSP_W25Q64_TARGET_HZ           40000000UL   /**< 本板第一版稳定目标：40 MHz。 */
#define BSP_W25Q64_EXPECTED_FLASH_SIZE 22U          /**< STM32 QUADSPI FlashSize=address_bits-1；W25Q64 24-bit 地址对应 22。 */

/**
 * @brief W25Q64 Status Register-3 兼容策略。
 *
 * Winbond 不同代 W25Q64 的状态寄存器布局并不完全相同：较新的 JV 系列提供 0x15 Status-3/WPS，
 * 较老的 FV 系列只定义 Status-1/2。仅凭常见 JEDEC `EF 40 17` 无法可靠区分所有板上批次。
 *
 * - AUTO：默认。第一次诊断时尝试 0x15；若返回 0xFF，则按 legacy/FV 风格“无可用 SR3”处理；
 *         若返回其它值，则按支持 SR3 处理。此模式适合 BOM 尚未锁定的开发板，但不能替代正式 BOM 管理。
 * - FORCE_OFF：确认器件为无 SR3 的 legacy/FV 兼容料号时使用，完全不发送 0x15。
 * - FORCE_ON：确认器件支持 SR3/WPS（例如已核对 datasheet/BOM 的 JV 兼容料号）时使用。
 *
 * Production BOM 一旦明确，建议在工程级宏或本头文件中固定 FORCE_OFF/FORCE_ON，
 * 避免把总线空闲电平当成器件能力探测。无论何种策略，驱动都不会修改 SR3/WPS。
 */
#define BSP_W25Q64_SR3_POLICY_AUTO       0U
#define BSP_W25Q64_SR3_POLICY_FORCE_OFF  1U
#define BSP_W25Q64_SR3_POLICY_FORCE_ON   2U

#ifndef BSP_W25Q64_SR3_POLICY
#define BSP_W25Q64_SR3_POLICY BSP_W25Q64_SR3_POLICY_AUTO
#endif

#if (BSP_W25Q64_SR3_POLICY != BSP_W25Q64_SR3_POLICY_AUTO) && \
    (BSP_W25Q64_SR3_POLICY != BSP_W25Q64_SR3_POLICY_FORCE_OFF) && \
    (BSP_W25Q64_SR3_POLICY != BSP_W25Q64_SR3_POLICY_FORCE_ON)
#error "Invalid BSP_W25Q64_SR3_POLICY"
#endif

typedef enum {
    BSP_W25Q64_OK = 0,
    BSP_W25Q64_ERROR_ARGUMENT,
    BSP_W25Q64_ERROR_BUSY,
    BSP_W25Q64_ERROR_NOT_READY,
    BSP_W25Q64_ERROR_TIMEOUT,
    BSP_W25Q64_ERROR_JEDEC,
    BSP_W25Q64_ERROR_PROGRAM,
    BSP_W25Q64_ERROR_ERASE,
    BSP_W25Q64_ERROR_VERIFY,
    BSP_W25Q64_ERROR_PROTECTED,
    BSP_W25Q64_ERROR_PERIPHERAL,
    BSP_W25Q64_ERROR_CONTEXT,
    BSP_W25Q64_ERROR_PROGRAM_CONFLICT
} BSP_W25Q64_Status;

/** @brief 最近一次高层驱动操作类型；只用于状态/故障诊断。 */
typedef enum {
    BSP_W25Q64_OP_NONE = 0U,
    BSP_W25Q64_OP_INIT,
    BSP_W25Q64_OP_RECOVER,
    BSP_W25Q64_OP_READ,
    BSP_W25Q64_OP_WRITE,
    BSP_W25Q64_OP_ERASE_SECTOR,
    BSP_W25Q64_OP_ERASE_RANGE,
    BSP_W25Q64_OP_READ_STATUS1,
    BSP_W25Q64_OP_READ_STATUS_REGISTERS,
    BSP_W25Q64_OP_VERIFY,
    BSP_W25Q64_OP_CHECK_ERASED,
    BSP_W25Q64_OP_CHECK_PROGRAM_COMPATIBLE,
    BSP_W25Q64_OP_PROGRAM_CHECKED,
    BSP_W25Q64_OP_ERASE_RANGE_CHECKED
} BSP_W25Q64_Operation;


/** @brief W25Q64 状态寄存器只读快照；兼容仅有 SR1/SR2 的 legacy/FV 风格器件。 */
typedef struct {
    uint8_t status1;          /**< SR1：bit0=BUSY，bit1=WEL，bit[4:2]=BP[2:0]。 */
    uint8_t status2;          /**< SR2：bit6=CMP；其余位仅保留给人工诊断。 */
    uint8_t status3;          /**< 最近一次 SR3 原始值；`status3_valid=0` 时只用于诊断，不能解释位语义。 */
    uint8_t status3_supported;/**< 1=当前策略/探测认为器件支持 0x15 SR3；0=legacy/禁用。 */
    uint8_t status3_valid;    /**< 1=`status3` 可按当前 WPS 语义解释；0=没有可用 SR3。 */
    uint8_t busy;             /**< 1=SR1.BUSY。 */
    uint8_t write_enable;     /**< 1=SR1.WEL。 */
    uint8_t array_protected;  /**< 1=检测到 BP/CMP 保护，或在有效 SR3 中检测到 WPS individual-lock 模式。 */
    uint8_t individual_block_protect; /**< 1=有效 SR3.WPS；无 SR3 时恒为0。 */
    uint8_t reserved[3];      /**< 对齐/后续扩展。 */
} BSP_W25Q64_StatusRegisters;

/** @brief W25Q64 运行时只读诊断快照。 */
typedef struct {
    uint32_t kernel_hz;          /**< 按 RCC QSPI source 只读回读并推导的 QUADSPI kernel；当前 `.ioc` 为 D1HCLK/HCLK3，单位 Hz。 */
    uint32_t bus_hz;             /**< PRESCALER 读回后得到的实际串行时钟，单位 Hz。 */
    uint32_t jedec_id;           /**< 24 位 JEDEC ID，按 `MFR|TYPE|CAPACITY` 打包到低 24 位。 */
    uint32_t reads;              /**< 成功完成的高层 Read 调用次数。 */
    uint32_t writes;             /**< 成功完成的高层 Write 调用次数。 */
    uint32_t sector_erases;      /**< 成功擦除的“等效 4 KiB 扇区数”；64 KiB block erase 每次累计 16。 */
    uint32_t errors;             /**< 所有失败操作累计次数。 */
    uint32_t timeouts;           /**< 其中因为 QUADSPI/Flash 等待超时失败的次数。 */
    uint32_t peripheral_resets;  /**< HAL_QSPI_Abort 成功归一化非 READY 控制器状态的次数；不改写 CubeMX 外设配置。 */
    uint32_t busy_polls;         /**< 轮询 Status-1 BUSY/WEL 累计读取次数；用于分析慢擦写/异常忙等待。 */
    uint32_t verify_calls;       /**< 显式 Verify + checked Program 的 read-back 验证次数。 */
    uint32_t verify_failures;    /**< Verify 首字节不匹配次数；总线失败由 `errors` 统计。 */
    uint32_t erase_checks;       /**< 显式 CheckErased + checked Erase 的擦除态验证次数。 */
    uint32_t program_checks;     /**< 0->1 冲突预检累计次数。 */
    uint32_t program_conflicts;  /**< 预检发现至少一个目标 bit 需要 0->1 的次数；checked Program 不会发写命令。 */
    uint32_t checked_writes;     /**< `BSP_W25Q64_ProgramChecked()` 完整“预检+写+Verify”成功次数。 */
    uint32_t checked_erases;     /**< `BSP_W25Q64_EraseRangeChecked()` 完整“擦除+0xFF复核”成功次数。 */
    uint32_t reentry_rejects;    /**< 已有公开操作进行时，第二调用者被原子拒绝的次数。 */
    uint32_t context_rejects;    /**< ISR 或 PRIMASK/BASEPRI/FAULTMASK critical-context 调用被硬拒绝次数。 */
    uint32_t last_offset;        /**< 最近一次高层操作的 Flash 起始偏移；无地址操作为 0。 */
    uint32_t last_length;        /**< 最近一次高层操作的逻辑长度；无数据操作可为 0/1。 */
    uint32_t last_hal_status;    /**< 最近一次 HAL QSPI 返回值，按 `HAL_StatusTypeDef` 数值保存。 */
    uint8_t ready;               /**< 1=GPIO/QUADSPI/JEDEC 校验均通过；0=不可用于资源读取。 */
    uint8_t manufacturer_id;     /**< JEDEC 厂商字节，Winbond 正常应为 0xEF。 */
    uint8_t memory_type;         /**< JEDEC Memory Type；不同 W25Q64 批次可能不同，因此仅记录。 */
    uint8_t capacity_id;         /**< JEDEC Capacity；64 Mbit 正常应为 0x17。 */
    uint8_t last_status1;        /**< 最近一次成功读到的 Status Register-1；bit0=BUSY，bit1=WEL。 */
    uint8_t last_status2;        /**< 最近一次成功读到的 Status Register-2。 */
    uint8_t last_status3;        /**< 最近一次 SR3 原始值；仅在 `status3_valid=1` 时具有 SR3 位语义。 */
    uint8_t status3_supported;   /**< 1=当前策略/探测认为器件支持 0x15 SR3。 */
    uint8_t status3_valid;       /**< 1=最近 SR3 值有效；legacy/FV 风格或 FORCE_OFF 时为0。 */
    uint8_t array_protected;     /**< 1=最近状态快照显示 BP/CMP 或有效 WPS 保护，写擦接口会拒绝修改。 */
    uint8_t individual_block_protect; /**< 1=有效 SR3.WPS，当前驱动不管理 individual block locks。 */
    uint8_t geometry_valid;      /**< 1=CubeMX QUADSPI FlashSize 与 8 MiB W25Q64 合同一致。 */
    uint8_t contract_valid;      /**< 1=当前 CubeMX handle + 实际 QSPI kernel 完整满足本项目冻结的 W25Q64 时钟/时序/拓扑合同。 */
    uint8_t status3_policy;      /**< 编译期 `BSP_W25Q64_SR3_POLICY`，便于串口日志确认 BOM 兼容策略。 */
    uint8_t operation_active;    /**< 1=当前已有一个公开 W25Q64 操作持有驱动 owner；只读诊断。 */
    BSP_W25Q64_Operation last_operation; /**< 最近一次高层操作类型。 */
    BSP_W25Q64_Status last_status; /**< 最近一次高层调用结果；成功调用会更新为 OK。 */
    BSP_W25Q64_Status last_error;  /**< 最近一次失败原因；后续成功调用不会抹掉历史故障证据。 */
} BSP_W25Q64_Stats;

/**
 * @brief 初始化板载 W25Q64，并读取 JEDEC ID 验证芯片身份。
 * @return `BSP_W25Q64_OK` 表示可用；其它值表示初始化失败。
 * @note 可重复调用；重复调用会在必要时通过 HAL_QSPI_Abort() 归一化控制器状态，再重新识别 Flash；不会改写 CubeMX 硬件配置。
 */
BSP_W25Q64_Status BSP_W25Q64_Init(void);

/** @return 1=当前驱动已经完成初始化和 JEDEC 校验；0=尚未就绪。 */
uint8_t BSP_W25Q64_IsReady(void);

/**
 * @return 1=当前已有公开 W25Q64 调用持有 QUADSPI owner；0=空闲。
 * @note 只读诊断。若第二调用者在 owner 活动期间进入，公开 API 会立即返回 `BSP_W25Q64_ERROR_BUSY`，不会触碰 HAL QSPI。
 */
uint8_t BSP_W25Q64_IsOperationActive(void);

/**
 * @brief 在 HAL/QSPI 异常或 Flash BUSY 超时后重新归一化控制器并重新识别器件。
 * @return 状态码；成功后 `BSP_W25Q64_IsReady()==1`。
 * @details 等价于一次显式“重新初始化/重新 JEDEC 校验”，不会重新配置 RCC/GPIO/QUADSPI 参数，
 *          也不会擦写 Flash。普通业务不要在每次读失败后无条件自动重试，先保留原始故障现场。
 */
BSP_W25Q64_Status BSP_W25Q64_Recover(void);

/** @brief 把状态码转换为稳定英文短名，便于 UART/status 日志；返回静态字符串。 */
const char *BSP_W25Q64_GetStatusName(BSP_W25Q64_Status status);

/** @brief 把最近操作枚举转换为稳定英文短名；返回静态字符串。 */
const char *BSP_W25Q64_GetOperationName(BSP_W25Q64_Operation operation);

/**
 * @brief 读取 Status Register-1（BUSY/WEL）；只用于 BSP/工厂/诊断。
 * @param out_status1 输出状态字节；NULL 返回参数错误。
 * @return 状态码。
 * @note 即使只做诊断也会先验证当前 CubeMX QUADSPI instance、ClockPrescaler=5/40MHz、FlashSize 以及 FIFO/sample-shift/CS/clock-mode/flash-bank/single-flash 冻结合同；若配置漂移返回 `PERIPHERAL`，不会发送 Flash 指令。
 */
BSP_W25Q64_Status BSP_W25Q64_ReadStatus1(uint8_t *out_status1);

/**
 * @brief 读取 SR1/SR2，并按 `BSP_W25Q64_SR3_POLICY` 有条件读取 SR3，解码 BUSY/WEL/数组写保护状态。
 * @param out_registers 输出状态快照；NULL 返回参数错误。
 * @return 状态码。
 * @note 该接口严格只读，不会修改 QE、BP、CMP、WPS 或其它状态寄存器位。legacy/FV 风格器件会以 `status3_valid=0` 明确表示无可解释 SR3。
 *       即使只做诊断也会先验证当前 CubeMX QUADSPI instance、ClockPrescaler=5/40MHz、FlashSize 以及 FIFO/sample-shift/CS/clock-mode/flash-bank/single-flash 冻结合同；配置漂移时不会发送 Flash 指令。
 */
BSP_W25Q64_Status BSP_W25Q64_ReadStatusRegisters(BSP_W25Q64_StatusRegisters *out_registers);

/**
 * @brief 从 W25Q64 读取任意长度字节到 MCU 可写 RAM。
 * @param offset Flash 内偏移，范围 `0..8MiB-1`。
 * @param dst 目标 RAM 指针；`length>0` 时不能为 NULL。
 * @param length 读取字节数；允许为 0。
 * @return 状态码。
 */
BSP_W25Q64_Status BSP_W25Q64_Read(uint32_t offset, void *dst, uint32_t length);

/**
 * @brief 以 Page Program 方式写入任意长度数据，内部自动处理 256B 页边界。
 * @param offset Flash 内偏移。
 * @param src 待写入数据；`length>0` 时不能为 NULL。
 * @param length 写入字节数；调用者必须先保证目标位从 1 写到 0 合法，不能依赖 Program 把 0 改回 1。
 * @return 状态码；检测到 BP/CMP 写保护或有效 SR3.WPS individual-lock 模式时返回 `BSP_W25Q64_ERROR_PROTECTED`，驱动不会自动改保护策略。
 */
BSP_W25Q64_Status BSP_W25Q64_Write(uint32_t offset, const void *src, uint32_t length);

/**
 * @brief 只读预检一段 Page Program 是否只包含合法的 1->0（或保持不变）位变化。
 * @param offset Flash 起始偏移。
 * @param desired 期望写入数据；`length>0` 时不能为空。
 * @param length 检查长度；0 表示兼容。
 * @param out_compatible 必填输出：1=无需擦除即可安全 Program；0=至少一位需要从0改回1。
 * @param first_conflict_offset 可选输出；发现冲突时返回首个绝对 Flash 偏移，否则写 `UINT32_MAX`。
 * @return QSPI/参数访问成功返回 OK；“存在0->1冲突”不是总线错误，通过 `out_compatible=0` 表达。
 * @note 推荐人类工程师在不确定目标擦除态时先调用本接口；它只读 Flash，不修改任何字节。
 */
BSP_W25Q64_Status BSP_W25Q64_CheckProgramCompatible(uint32_t offset, const void *desired, uint32_t length,
                                                     uint8_t *out_compatible, uint32_t *first_conflict_offset);

/**
 * @brief 面向 bring-up/维修的安全编程入口：自动执行 0->1 冲突预检、Page Program 和逐字节 read-back Verify。
 * @param offset Flash 起始偏移。
 * @param src 待写数据；`length>0` 时不能为空。
 * @param length 写入长度；0 表示无操作成功。
 * @param first_problem_offset 可选输出；冲突或 Verify 不一致时返回首个绝对 Flash 偏移，否则写 `UINT32_MAX`。
 * @return 成功返回 OK；若目标没有先擦除且存在0->1冲突，返回 `BSP_W25Q64_ERROR_PROGRAM_CONFLICT` 且绝不发送 Program。
 * @details 这是推荐给人类工程师的默认写接口。Factory 批量首刷已在更高层证明擦除态，因此仍可使用原始 Write + Verify，避免重复读。
 */
BSP_W25Q64_Status BSP_W25Q64_ProgramChecked(uint32_t offset, const void *src, uint32_t length,
                                             uint32_t *first_problem_offset);

/**
 * @brief 擦除包含 `offset` 的一个 4 KiB 扇区。
 * @param offset Flash 内任意地址；函数内部向下对齐到 4 KiB 边界。
 * @return 状态码；检测到 BP/CMP 写保护或有效 SR3.WPS individual-lock 模式时返回 `BSP_W25Q64_ERROR_PROTECTED`。
 */
BSP_W25Q64_Status BSP_W25Q64_EraseSector(uint32_t offset);

/**
 * @brief 擦除覆盖 `[offset, offset+length)` 的最小 4KiB 对齐范围。
 * @details 内部在 64KiB 对齐且剩余范围足够时优先使用 W25Q64 0xD8 Block Erase，
 *          头尾不足 64KiB 的部分回退 0x20 Sector Erase；用于大体积只读资源的一次性工厂首刷。
 * @param offset 起始 Flash 偏移；允许不是 4KiB 对齐，函数内部会向下扩展到扇区边界。
 * @param length 需要覆盖的逻辑字节数；0 表示无操作成功。
 * @return 状态码；检测到 BP/CMP 写保护或有效 SR3.WPS individual-lock 模式时返回 `BSP_W25Q64_ERROR_PROTECTED`。
 */
BSP_W25Q64_Status BSP_W25Q64_EraseRange(uint32_t offset, uint32_t length);

/**
 * @brief 面向 bring-up/维修的安全擦除入口：执行与 `EraseRange()` 相同的自动 4KiB/64KiB 擦除，并立刻复核整个物理覆盖范围全为 0xFF。
 * @param offset 逻辑起始偏移；可不对齐。
 * @param length 逻辑长度；0 表示无操作成功。
 * @param first_programmed_offset 可选输出；擦除后仍发现非0xFF时返回首个绝对 Flash 偏移，否则写 `UINT32_MAX`。
 * @return 完整擦除并复核成功返回 OK；擦除命令成功但 read-back 仍有残留时返回 `BSP_W25Q64_ERROR_VERIFY`。
 * @note 推荐人类工程师优先使用本接口；Factory 大包首刷为了记录阶段边界，仍显式 `EraseRange()+CheckErased()`。
 */
BSP_W25Q64_Status BSP_W25Q64_EraseRangeChecked(uint32_t offset, uint32_t length,
                                                uint32_t *first_programmed_offset);

/**
 * @brief 逐字节验证 Flash 内容是否与期望缓冲区完全一致，不需要调用者提供额外大 RAM。
 * @param offset Flash 起始偏移。
 * @param expected 期望数据；`length>0` 时不能为空。
 * @param length 验证长度；0 表示成功。
 * @param first_mismatch_offset 可选输出；不匹配时返回第一个绝对 Flash 偏移，成功时写 `UINT32_MAX`。
 * @return 完全一致返回 OK；首字节不匹配返回 `BSP_W25Q64_ERROR_VERIFY`；总线/参数错误返回对应状态。
 * @note 该接口适合 factory/bring-up；正常运行的 HAS2 资源完整性仍由 `BoardAssets` 的 CRC/目录合同负责。
 */
BSP_W25Q64_Status BSP_W25Q64_Verify(uint32_t offset, const void *expected, uint32_t length,
                                    uint32_t *first_mismatch_offset);

/**
 * @brief 检查指定范围是否全为擦除态 `0xFF`。
 * @param offset Flash 起始偏移。
 * @param length 检查长度；0 表示空范围，返回 erased=1。
 * @param out_erased 必填输出：1=全为 0xFF，0=至少一个字节不是 0xFF。
 * @param first_programmed_offset 可选输出；发现非 0xFF 时给出首个绝对偏移，否则写 `UINT32_MAX`。
 * @return 访问成功返回 OK；“不是擦除态”不是驱动错误，通过 `out_erased=0` 表达。
 */
BSP_W25Q64_Status BSP_W25Q64_CheckErased(uint32_t offset, uint32_t length, uint8_t *out_erased,
                                         uint32_t *first_programmed_offset);

/**
 * @brief 读取最新驱动统计。
 * @param out_stats 输出结构；NULL 时安全无操作。
 */
void BSP_W25Q64_GetStats(BSP_W25Q64_Stats *out_stats);

#ifdef __cplusplus
}
#endif

#endif
