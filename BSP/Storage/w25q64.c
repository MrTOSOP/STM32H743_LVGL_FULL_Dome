/**
 * @file w25q64.c
 * @brief FK743M5-XIH6 板载 W25Q64 的 HAL QUADSPI 间接访问实现。
 *
 * @details
 * QUADSPI 外设、内核时钟和 PG6/PF6/PF7/PF8/PF9/PF10 引脚完全由 CubeMX `.ioc` -> `quadspi.c` 管理；
 * 本文件只消费已经初始化好的 `hqspi`，不再自行打开 RCC、配置 GPIO、复位/重写 QUADSPI 寄存器。
 * 当前板卡六根 QUADSPI 信号均由 `.ioc` 占用；现阶段驱动固定使用已验证的 1-1-1 SDR：0x9F JEDEC ID、0x0B Fast Read、
 * 0x06 Write Enable、0x02 Page Program、0x20 4KiB Sector Erase、0xD8 64KiB Block Erase、0x05/0x35 Status-1/2、0x66/0x99 Reset；
 * 0x15 Status-3 仅在 `BSP_W25Q64_SR3_POLICY` 允许且器件能力成立时读取，以兼容只定义 SR1/SR2 的 legacy/FV 风格 W25Q64。
 *
 * 驱动为裸机 cooperative 主循环设计；ISR/DMA callback/PRIMASK/BASEPRI/FAULTMASK critical context 会被公开 API 硬拒绝，且并发第二调用者会返回 BUSY。
 * 业务资源必须继续通过 AppAssets/BoardAssets/HAS2 按稳定 Asset ID
 * 访问；本 BSP 的 Write/Erase/Verify/CheckErased 主要服务 factory、bring-up 和诊断，不应让页面层直接硬编码 Flash offset。
 */
#include "w25q64.h"
#include "quadspi.h"

#include <stddef.h>
#include <string.h>

#define W25Q64_CMD_WRITE_ENABLE          0x06U
#define W25Q64_CMD_READ_STATUS1          0x05U
#define W25Q64_CMD_READ_STATUS2          0x35U
#define W25Q64_CMD_READ_STATUS3          0x15U
#define W25Q64_CMD_PAGE_PROGRAM          0x02U
#define W25Q64_CMD_SECTOR_ERASE_4K       0x20U
#define W25Q64_CMD_BLOCK_ERASE_64K       0xD8U
#define W25Q64_CMD_FAST_READ             0x0BU
#define W25Q64_CMD_JEDEC_ID              0x9FU
#define W25Q64_CMD_RESET_ENABLE          0x66U
#define W25Q64_CMD_RESET_MEMORY          0x99U

#define W25Q64_STATUS1_BUSY              (1U << 0)
#define W25Q64_STATUS1_WEL               (1U << 1)
#define W25Q64_STATUS1_BP_MASK           (0x07U << 2)
#define W25Q64_STATUS2_CMP               (1U << 6)
#define W25Q64_STATUS3_WPS               (1U << 2)

#define W25Q64_FAST_READ_DUMMY_CYCLES    8U
#define W25Q64_QSPI_IO_TIMEOUT_MS        100U
#define W25Q64_PROGRAM_TIMEOUT_MS        1000U
#define W25Q64_ERASE_TIMEOUT_MS          5000U
#define W25Q64_BLOCK_ERASE_TIMEOUT_MS    10000U
#define W25Q64_READ_CHUNK_BYTES          4096UL
#define W25Q64_VERIFY_CHUNK_BYTES        64UL
#define W25Q64_INVALID_OFFSET            0xFFFFFFFFUL
#define W25Q64_EXPECTED_QSPI_PRESCALER    5UL
#define W25Q64_EXPECTED_QSPI_FIFO_THRESHOLD 1UL

static BSP_W25Q64_Stats s_stats;
static HAL_StatusTypeDef s_last_hal_status = HAL_OK;
/* AUTO 模式第一次 SR3 探测后的能力锁存；Recover/Init 会重新识别，避免一次异常读永久污染本次启动。 */
static uint8_t s_status3_support_known;
/* 公开驱动 owner。访问位本身用极短 PRIMASK 临界区保护，避免 ISR 在 check/set 之间抢到同一个 QUADSPI。 */
static volatile uint8_t s_operation_active;

/** @brief 判断 `[offset, offset+length)` 是否完全落在 8 MiB 器件范围。空范围允许 offset==capacity。 */
static uint8_t w25q64_range_ok(uint32_t offset, uint32_t length)
{
    if (length == 0U) return (uint8_t)(offset <= BSP_W25Q64_CAPACITY_BYTES);
    if (offset >= BSP_W25Q64_CAPACITY_BYTES) return 0U;
    return (uint8_t)(length <= (BSP_W25Q64_CAPACITY_BYTES - offset));
}

/**
 * @brief 回读 CubeMX 句柄的冻结 QSPI 几何/时序/拓扑/时钟合同，并刷新只读诊断字段。
 * @return 1=当前 `hqspi` 完全符合本项目 `.ioc`/generated init 的 W25Q64 硬件合同；否则0。
 * @details 本函数绝不重配 RCC/GPIO/QUADSPI，也不发送 Flash 指令。除 Init/Recover 外，公开 Status 诊断入口也必须先过
 *          这道门禁，避免在 `.ioc`/generated init 漂移时绕过 Init，以错误 bank/clock mode/sample shift/几何或总线速率访问外部 NOR。
 */
static uint8_t w25q64_hardware_contract_valid(void)
{
    uint32_t divider;
    uint8_t init_valid;

    /* STM32H7 的 HAL_RCCEx_GetPeriphCLKFreq() 并不覆盖 QSPI；对 RCC_PERIPHCLK_QSPI
     * 会返回 0，不能拿它做 QSPI kernel 读回。当前 `.ioc` 明确冻结 QSPI source=D1HCLK，
     * 因此先直接回读 RCC 的 QSPI source 位；只有仍为 D1HCLK 时，才用 HAL_RCC_GetHCLKFreq()
     * 取得该 source 的真实频率。source 漂到 PLL/CLKP 时直接把 kernel 置 0 并 fail closed。 */
    if (__HAL_RCC_GET_QSPI_SOURCE() == RCC_QSPICLKSOURCE_D1HCLK) {
        s_stats.kernel_hz = HAL_RCC_GetHCLKFreq();
    } else {
        s_stats.kernel_hz = 0U;
    }
    divider = hqspi.Init.ClockPrescaler + 1UL;
    s_stats.bus_hz = (divider != 0U) ? (s_stats.kernel_hz / divider) : 0U;
    s_stats.geometry_valid = (uint8_t)(hqspi.Init.FlashSize == BSP_W25Q64_EXPECTED_FLASH_SIZE);

    /* `.ioc` 是外设 ownership/参数唯一真源；这里读取 CubeMX 已生成并初始化的 handle，只做 fail-closed
     * 一致性检查，不在 BSP 内偷偷“修回”参数。ClockMode/FlashID/DualFlash 虽是当前 generated defaults，
     * 但它们同样决定物理拓扑/采样语义，漂移时继续发送 Flash 指令并不安全。 */
    init_valid = (uint8_t)(hqspi.Instance == QUADSPI &&
                           hqspi.Init.ClockPrescaler == W25Q64_EXPECTED_QSPI_PRESCALER &&
                           hqspi.Init.FifoThreshold == W25Q64_EXPECTED_QSPI_FIFO_THRESHOLD &&
                           hqspi.Init.SampleShifting == QSPI_SAMPLE_SHIFTING_HALFCYCLE &&
                           hqspi.Init.ChipSelectHighTime == QSPI_CS_HIGH_TIME_3_CYCLE &&
                           hqspi.Init.ClockMode == QSPI_CLOCK_MODE_0 &&
                           hqspi.Init.FlashID == QSPI_FLASH_ID_1 &&
                           hqspi.Init.DualFlash == QSPI_DUALFLASH_DISABLE);

    s_stats.contract_valid = (uint8_t)(init_valid != 0U && divider != 0U &&
                                            (uint64_t)s_stats.kernel_hz == ((uint64_t)BSP_W25Q64_TARGET_HZ * (uint64_t)divider) &&
                                            s_stats.bus_hz == BSP_W25Q64_TARGET_HZ && s_stats.geometry_valid != 0U);
    return s_stats.contract_valid;
}

/**
 * @brief 原子取得公开驱动 owner，并开始一次操作。
 * @return OK=已取得 owner；BUSY=已有调用者正在使用 QUADSPI，当前调用必须立即返回且不能改写 owner 的现场。
 */
static BSP_W25Q64_Status w25q64_begin(BSP_W25Q64_Operation operation, uint32_t offset, uint32_t length)
{
    uint32_t primask;

    /* 所有公开 QSPI 操作都是阻塞式 HAL 调用。ISR 中运行会破坏 cooperative ownership；调用者已经置
     * PRIMASK/BASEPRI/FAULTMASK 时，SysTick/超时源也可能被屏蔽或当前上下文已不适合进入阻塞 HAL。
     * 因此这些上下文都在触碰 QUADSPI/HAL 之前硬拒绝。 */
    if (__get_IPSR() != 0U || __get_PRIMASK() != 0U || __get_BASEPRI() != 0U || __get_FAULTMASK() != 0U) {
        ++s_stats.context_rejects;
        return BSP_W25Q64_ERROR_CONTEXT;
    }

    primask = __get_PRIMASK();
    __disable_irq();
    if (s_operation_active != 0U) {
        ++s_stats.reentry_rejects;
        if (primask == 0U) __enable_irq();
        return BSP_W25Q64_ERROR_BUSY;
    }
    s_operation_active = 1U;
    s_stats.operation_active = 1U;
    if (primask == 0U) __enable_irq();

    s_stats.last_operation = operation;
    s_stats.last_offset = offset;
    s_stats.last_length = length;
    s_stats.last_status = BSP_W25Q64_OK;
    s_last_hal_status = HAL_OK;
    s_stats.last_hal_status = (uint32_t)HAL_OK;
    return BSP_W25Q64_OK;
}

static void w25q64_end(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    s_stats.operation_active = 0U;
    s_operation_active = 0U;
    __DMB();
    if (primask == 0U) __enable_irq();
}

/** @brief HAL 调用后统一保存返回值，避免故障现场只剩一个抽象 BSP 状态。 */
static HAL_StatusTypeDef w25q64_set_hal_status(HAL_StatusTypeDef status)
{
    s_last_hal_status = status;
    s_stats.last_hal_status = (uint32_t)status;
    return status;
}

/** @brief 记录成功；成功操作不清除 last_error，保留最近历史故障证据。 */
static BSP_W25Q64_Status w25q64_ok(void)
{
    s_stats.last_status = BSP_W25Q64_OK;
    w25q64_end();
    return BSP_W25Q64_OK;
}

/** @brief 记录错误；timeout 非零时同时累加超时计数。 */
static BSP_W25Q64_Status w25q64_fail(BSP_W25Q64_Status status, uint8_t timeout, uint8_t invalidate_ready)
{
    s_stats.last_status = status;
    s_stats.last_error = status;
    ++s_stats.errors;
    if (timeout != 0U) ++s_stats.timeouts;
    if (invalidate_ready != 0U) s_stats.ready = 0U;
    w25q64_end();
    return status;
}

/** @brief 根据最近一次 HAL QSPI 结果把底层失败收敛成 BSP 状态，并使 ready 失效。 */
static BSP_W25Q64_Status w25q64_fail_hal(BSP_W25Q64_Status fallback)
{
    if (s_last_hal_status == HAL_TIMEOUT) {
        return w25q64_fail(BSP_W25Q64_ERROR_TIMEOUT, 1U, 1U);
    }
    return w25q64_fail(fallback, 0U, 1U);
}

/** @brief 把内部 raw helper 的状态收敛成公开调用失败，同时维持既有 ready/timeout 语义。 */
static BSP_W25Q64_Status w25q64_fail_status(BSP_W25Q64_Status status)
{
    if (status == BSP_W25Q64_ERROR_TIMEOUT) {
        return w25q64_fail(status, 1U, 1U);
    }
    if (status == BSP_W25Q64_ERROR_PERIPHERAL || status == BSP_W25Q64_ERROR_PROGRAM ||
        status == BSP_W25Q64_ERROR_ERASE) {
        return w25q64_fail(status, 0U, 1U);
    }
    return w25q64_fail(status, 0U, 0U);
}

/**
 * @brief 已取得公开 owner 后，确认设备仍 ready 且 CubeMX QSPI 硬件合同没有在运行期漂移。
 * @details Init/Recover 已做同样门禁；这里再在每次真正数组访问前 O(1) 复核一次，防止其它模块非法重写
 *          `hqspi.Init`/QSPI kernel 后 sticky `ready=1` 继续放行错误 bank/clock/geometry 访问。正常路径只读取句柄与时钟，
 *          相比一次外部 NOR 事务开销可忽略。合同失败会撤销 ready，之后必须显式 Recover。
 */
static BSP_W25Q64_Status w25q64_require_ready_contract(void)
{
    if (!s_stats.ready) return w25q64_fail(BSP_W25Q64_ERROR_NOT_READY, 0U, 0U);
    if (!w25q64_hardware_contract_valid()) return w25q64_fail(BSP_W25Q64_ERROR_PERIPHERAL, 0U, 1U);
    return BSP_W25Q64_OK;
}

/** @brief 构造所有 W25Q64 指令共享的 HAL QSPI 基线。 */
static QSPI_CommandTypeDef w25q64_command_base(uint8_t instruction)
{
    QSPI_CommandTypeDef cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.Instruction = instruction;
    cmd.InstructionMode = QSPI_INSTRUCTION_1_LINE;
    cmd.AddressMode = QSPI_ADDRESS_NONE;
    cmd.AddressSize = QSPI_ADDRESS_24_BITS;
    cmd.AlternateByteMode = QSPI_ALTERNATE_BYTES_NONE;
    cmd.DataMode = QSPI_DATA_NONE;
    cmd.DummyCycles = 0U;
    cmd.DdrMode = QSPI_DDR_MODE_DISABLE;
    cmd.DdrHoldHalfCycle = QSPI_DDR_HHC_ANALOG_DELAY;
    cmd.SIOOMode = QSPI_SIOO_INST_EVERY_CMD;
    return cmd;
}

static HAL_StatusTypeDef w25q64_command_only(uint8_t instruction)
{
    QSPI_CommandTypeDef cmd = w25q64_command_base(instruction);
    return w25q64_set_hal_status(HAL_QSPI_Command(&hqspi, &cmd, W25Q64_QSPI_IO_TIMEOUT_MS));
}

static HAL_StatusTypeDef w25q64_read_no_address(uint8_t instruction, uint8_t *dst, uint32_t length)
{
    QSPI_CommandTypeDef cmd;
    HAL_StatusTypeDef hal_status;

    if (dst == NULL || length == 0U) return w25q64_set_hal_status(HAL_ERROR);

    cmd = w25q64_command_base(instruction);
    cmd.DataMode = QSPI_DATA_1_LINE;
    cmd.NbData = length;
    hal_status = w25q64_set_hal_status(HAL_QSPI_Command(&hqspi, &cmd, W25Q64_QSPI_IO_TIMEOUT_MS));
    if (hal_status == HAL_OK) {
        hal_status = w25q64_set_hal_status(HAL_QSPI_Receive(&hqspi, dst, W25Q64_QSPI_IO_TIMEOUT_MS));
    }
    return hal_status;
}

static HAL_StatusTypeDef w25q64_read_address(uint8_t instruction, uint32_t address, uint32_t dummy_cycles,
                                             uint8_t *dst, uint32_t length)
{
    QSPI_CommandTypeDef cmd;
    HAL_StatusTypeDef hal_status;

    if (dst == NULL || length == 0U) return w25q64_set_hal_status(HAL_ERROR);

    cmd = w25q64_command_base(instruction);
    cmd.AddressMode = QSPI_ADDRESS_1_LINE;
    cmd.Address = address & 0x00FFFFFFUL;
    cmd.DataMode = QSPI_DATA_1_LINE;
    cmd.DummyCycles = dummy_cycles;
    cmd.NbData = length;
    hal_status = w25q64_set_hal_status(HAL_QSPI_Command(&hqspi, &cmd, W25Q64_QSPI_IO_TIMEOUT_MS));
    if (hal_status == HAL_OK) {
        hal_status = w25q64_set_hal_status(HAL_QSPI_Receive(&hqspi, dst, W25Q64_QSPI_IO_TIMEOUT_MS));
    }
    return hal_status;
}

static HAL_StatusTypeDef w25q64_write_address(uint8_t instruction, uint32_t address,
                                              const uint8_t *src, uint32_t length)
{
    QSPI_CommandTypeDef cmd;
    HAL_StatusTypeDef hal_status;

    if (src == NULL || length == 0U) return w25q64_set_hal_status(HAL_ERROR);

    cmd = w25q64_command_base(instruction);
    cmd.AddressMode = QSPI_ADDRESS_1_LINE;
    cmd.Address = address & 0x00FFFFFFUL;
    cmd.DataMode = QSPI_DATA_1_LINE;
    cmd.NbData = length;
    hal_status = w25q64_set_hal_status(HAL_QSPI_Command(&hqspi, &cmd, W25Q64_QSPI_IO_TIMEOUT_MS));
    if (hal_status == HAL_OK) {
        hal_status = w25q64_set_hal_status(HAL_QSPI_Transmit(&hqspi, (uint8_t *)src, W25Q64_PROGRAM_TIMEOUT_MS));
    }
    return hal_status;
}

static HAL_StatusTypeDef w25q64_command_address(uint8_t instruction, uint32_t address)
{
    QSPI_CommandTypeDef cmd = w25q64_command_base(instruction);
    cmd.AddressMode = QSPI_ADDRESS_1_LINE;
    cmd.Address = address & 0x00FFFFFFUL;
    return w25q64_set_hal_status(HAL_QSPI_Command(&hqspi, &cmd, W25Q64_QSPI_IO_TIMEOUT_MS));
}

/** @brief 读取 Status-1 并把最近一次硬件状态保存在 stats 中。 */
static HAL_StatusTypeDef w25q64_read_status1_raw(uint8_t *status)
{
    HAL_StatusTypeDef hal_status;
    if (status == NULL) return w25q64_set_hal_status(HAL_ERROR);
    ++s_stats.busy_polls;
    hal_status = w25q64_read_no_address(W25Q64_CMD_READ_STATUS1, status, 1U);
    if (hal_status == HAL_OK) s_stats.last_status1 = *status;
    return hal_status;
}

/**
 * @brief 按板级兼容策略读取可选 Status Register-3。
 *
 * AUTO 不是对具体料号的严格 JEDEC family 识别：常见 W25Q64FV/JV 可能共享 EF4017。
 * 对未支持 0x15 的器件，QUADSPI 通常读到总线空闲值 0xFF，因此 AUTO 把首读 0xFF 当成“无可用 SR3”。
 * 一旦 Production BOM 明确，应固定 FORCE_OFF/FORCE_ON，避免依赖总线空闲电平推断器件能力。
 */
static HAL_StatusTypeDef w25q64_read_status3_compatible(uint8_t *status3,
                                                        uint8_t *supported,
                                                        uint8_t *valid)
{
    if (status3 == NULL || supported == NULL || valid == NULL) {
        return w25q64_set_hal_status(HAL_ERROR);
    }

    *status3 = 0U;
    *supported = 0U;
    *valid = 0U;

#if BSP_W25Q64_SR3_POLICY == BSP_W25Q64_SR3_POLICY_FORCE_OFF
    s_status3_support_known = 1U;
    return w25q64_set_hal_status(HAL_OK);
#else
    uint8_t raw = 0U;
#if BSP_W25Q64_SR3_POLICY == BSP_W25Q64_SR3_POLICY_FORCE_ON
    if (w25q64_read_no_address(W25Q64_CMD_READ_STATUS3, &raw, 1U) != HAL_OK) {
        return s_last_hal_status;
    }
    *status3 = raw;
    *supported = 1U;
    *valid = 1U;
    s_status3_support_known = 1U;
    return HAL_OK;
#else
    if (s_status3_support_known != 0U) {
        if (s_stats.status3_supported == 0U) {
            /* 本次 Init/Recover 已识别为 legacy/FV 风格；保留首次原始探测值，不反复发送未知 0x15。 */
            *status3 = s_stats.last_status3;
            return w25q64_set_hal_status(HAL_OK);
        }
        if (w25q64_read_no_address(W25Q64_CMD_READ_STATUS3, &raw, 1U) != HAL_OK) {
            return s_last_hal_status;
        }
        *status3 = raw;
        *supported = 1U;
        *valid = 1U;
        return HAL_OK;
    }

    if (w25q64_read_no_address(W25Q64_CMD_READ_STATUS3, &raw, 1U) != HAL_OK) {
        return s_last_hal_status;
    }
    *status3 = raw;
    s_status3_support_known = 1U;
    if (raw == 0xFFU) {
        /* AUTO 兼容判据：保留原始 0xFF 供 status 诊断，但不解释 WPS 位。 */
        s_stats.status3_supported = 0U;
        s_stats.status3_valid = 0U;
        return HAL_OK;
    }

    *supported = 1U;
    *valid = 1U;
    s_stats.status3_supported = 1U;
    s_stats.status3_valid = 1U;
    return HAL_OK;
#endif
#endif
}

/** @brief 读取 SR1/SR2 和兼容的可选 SR3，并更新统一只读诊断快照；不会修改任何状态寄存器。 */
static HAL_StatusTypeDef w25q64_read_status_registers_raw(BSP_W25Q64_StatusRegisters *out_registers)
{
    BSP_W25Q64_StatusRegisters regs;

    if (out_registers == NULL) return w25q64_set_hal_status(HAL_ERROR);
    memset(&regs, 0, sizeof(regs));
    if (w25q64_read_status1_raw(&regs.status1) != HAL_OK) return s_last_hal_status;
    if (w25q64_read_no_address(W25Q64_CMD_READ_STATUS2, &regs.status2, 1U) != HAL_OK) return s_last_hal_status;
    if (w25q64_read_status3_compatible(&regs.status3, &regs.status3_supported, &regs.status3_valid) != HAL_OK) {
        return s_last_hal_status;
    }

    regs.busy = (uint8_t)((regs.status1 & W25Q64_STATUS1_BUSY) != 0U);
    regs.write_enable = (uint8_t)((regs.status1 & W25Q64_STATUS1_WEL) != 0U);
    regs.individual_block_protect = (uint8_t)((regs.status3_valid != 0U) &&
                                               ((regs.status3 & W25Q64_STATUS3_WPS) != 0U));
    /*
     * 业务/factory 不拥有状态寄存器或 Individual Block Lock 策略：
     * - legacy/FV 风格（无有效 SR3）时，只按 SR1.BP + SR2.CMP 判断数组保护；
     * - 有效 SR3 且 WPS=0 时，任何 BP[2:0] 或 CMP 非默认状态都按“存在数组保护”处理；
     * - 有效 SR3 且 WPS=1 时，器件使用 Individual Block Lock，SR1 的 BP 语义不足以证明目标地址可写。当前 BSP
     *   不读取/解锁每个 block lock，因此必须保守拒绝 Program/Erase。
     * 驱动只拒绝写擦，不会为了方便而自动清 BP/CMP/WPS/QE 或发送 Individual Block Unlock。
     */
    regs.array_protected = (uint8_t)(regs.individual_block_protect ||
                                     ((regs.status1 & W25Q64_STATUS1_BP_MASK) != 0U) ||
                                     ((regs.status2 & W25Q64_STATUS2_CMP) != 0U));

    s_stats.last_status1 = regs.status1;
    s_stats.last_status2 = regs.status2;
    s_stats.last_status3 = regs.status3;
    s_stats.status3_supported = regs.status3_supported;
    s_stats.status3_valid = regs.status3_valid;
    s_stats.array_protected = regs.array_protected;
    s_stats.individual_block_protect = regs.individual_block_protect;
    *out_registers = regs;
    return HAL_OK;
}

/** @brief owner 已经取得时只读确认保护位；不结束 owner，供 checked 复合操作复用。 */
static BSP_W25Q64_Status w25q64_modify_allowed_raw(void)
{
    BSP_W25Q64_StatusRegisters regs = {0};

    if (w25q64_read_status_registers_raw(&regs) != HAL_OK) {
        return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PERIPHERAL;
    }
    if (regs.array_protected != 0U) return BSP_W25Q64_ERROR_PROTECTED;
    return BSP_W25Q64_OK;
}

/** @brief 写/擦前只读确认保护位；失败时保留原始状态，不自动改任何非易失配置。 */
static BSP_W25Q64_Status w25q64_check_modify_allowed(void)
{
    BSP_W25Q64_Status status = w25q64_modify_allowed_raw();
    if (status == BSP_W25Q64_OK) return status;
    return w25q64_fail_status(status);
}

/** @brief 等待 Flash BUSY 位清零；超时会明确发布 HAL_TIMEOUT，供高层把 ready 收敛为0。 */
static HAL_StatusTypeDef w25q64_wait_ready(uint32_t timeout_ms)
{
    uint32_t started = HAL_GetTick();
    uint8_t status = 0xFFU;

    for (;;) {
        if (w25q64_read_status1_raw(&status) != HAL_OK) return s_last_hal_status;
        if ((status & W25Q64_STATUS1_BUSY) == 0U) return HAL_OK;
        if ((uint32_t)(HAL_GetTick() - started) >= timeout_ms) {
            return w25q64_set_hal_status(HAL_TIMEOUT);
        }
        HAL_Delay(1U);
    }
}

/** @brief 发 Write Enable 并读回 WEL，避免在器件拒绝写使能时继续发 Program/Erase。 */
static HAL_StatusTypeDef w25q64_write_enable(void)
{
    uint8_t status = 0U;
    if (w25q64_command_only(W25Q64_CMD_WRITE_ENABLE) != HAL_OK) return s_last_hal_status;
    if (w25q64_read_status1_raw(&status) != HAL_OK) return s_last_hal_status;
    if ((status & W25Q64_STATUS1_WEL) == 0U) return w25q64_set_hal_status(HAL_ERROR);
    return HAL_OK;
}

/** @brief owner 已取得时执行只读 0->1 冲突检查；不修改 Flash，也不结束 owner。 */
static BSP_W25Q64_Status w25q64_check_program_compatible_raw(uint32_t offset, const uint8_t *desired,
                                                              uint32_t length, uint8_t *out_compatible,
                                                              uint32_t *first_conflict_offset)
{
    uint8_t scratch[W25Q64_VERIFY_CHUNK_BYTES];
    uint32_t current = offset;
    uint32_t remaining = length;

    *out_compatible = 1U;
    if (first_conflict_offset != NULL) *first_conflict_offset = W25Q64_INVALID_OFFSET;

    while (remaining != 0U) {
        uint32_t chunk = (remaining > W25Q64_VERIFY_CHUNK_BYTES) ? W25Q64_VERIFY_CHUNK_BYTES : remaining;
        uint32_t i;
        if (w25q64_read_address(W25Q64_CMD_FAST_READ, current, W25Q64_FAST_READ_DUMMY_CYCLES,
                                scratch, chunk) != HAL_OK) {
            return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PERIPHERAL;
        }
        for (i = 0U; i < chunk; ++i) {
            /* NOR Page Program 只能把 1 写成 0；若 old & desired != desired，至少一位需要 0->1。 */
            if ((uint8_t)(scratch[i] & desired[i]) != desired[i]) {
                *out_compatible = 0U;
                if (first_conflict_offset != NULL) *first_conflict_offset = current + i;
                return BSP_W25Q64_OK;
            }
        }
        current += chunk;
        desired += chunk;
        remaining -= chunk;
    }
    return BSP_W25Q64_OK;
}

/** @brief owner 已取得且参数/保护已验证时执行自动跨页 Program。 */
static BSP_W25Q64_Status w25q64_program_raw(uint32_t offset, const uint8_t *src, uint32_t length)
{
    uint32_t current = offset;
    uint32_t remaining = length;
    const uint8_t *in = src;

    while (remaining != 0U) {
        uint32_t page_remaining = BSP_W25Q64_PAGE_SIZE - (current & (BSP_W25Q64_PAGE_SIZE - 1UL));
        uint32_t chunk = (remaining < page_remaining) ? remaining : page_remaining;
        if (w25q64_write_enable() != HAL_OK) {
            return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PROGRAM;
        }
        if (w25q64_write_address(W25Q64_CMD_PAGE_PROGRAM, current, in, chunk) != HAL_OK) {
            return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PROGRAM;
        }
        if (w25q64_wait_ready(W25Q64_PROGRAM_TIMEOUT_MS) != HAL_OK) {
            return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PROGRAM;
        }
        current += chunk;
        in += chunk;
        remaining -= chunk;
    }
    return BSP_W25Q64_OK;
}

/** @brief owner 已取得时逐字节 read-back；不修改统计/owner。 */
static BSP_W25Q64_Status w25q64_verify_raw(uint32_t offset, const uint8_t *expected, uint32_t length,
                                            uint32_t *first_mismatch_offset)
{
    uint8_t scratch[W25Q64_VERIFY_CHUNK_BYTES];
    uint32_t current = offset;
    uint32_t remaining = length;
    const uint8_t *reference = expected;

    if (first_mismatch_offset != NULL) *first_mismatch_offset = W25Q64_INVALID_OFFSET;
    while (remaining != 0U) {
        uint32_t chunk = (remaining > W25Q64_VERIFY_CHUNK_BYTES) ? W25Q64_VERIFY_CHUNK_BYTES : remaining;
        uint32_t i;
        if (w25q64_read_address(W25Q64_CMD_FAST_READ, current, W25Q64_FAST_READ_DUMMY_CYCLES,
                                scratch, chunk) != HAL_OK) {
            return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PERIPHERAL;
        }
        for (i = 0U; i < chunk; ++i) {
            if (scratch[i] != reference[i]) {
                if (first_mismatch_offset != NULL) *first_mismatch_offset = current + i;
                return BSP_W25Q64_ERROR_VERIFY;
            }
        }
        current += chunk;
        reference += chunk;
        remaining -= chunk;
    }
    return BSP_W25Q64_OK;
}

/** @brief owner 已取得时检查物理范围是否全 0xFF；不修改统计/owner。 */
static BSP_W25Q64_Status w25q64_check_erased_raw(uint32_t offset, uint32_t length, uint8_t *out_erased,
                                                  uint32_t *first_programmed_offset)
{
    uint8_t scratch[W25Q64_VERIFY_CHUNK_BYTES];
    uint32_t current = offset;
    uint32_t remaining = length;

    *out_erased = 0U;
    if (first_programmed_offset != NULL) *first_programmed_offset = W25Q64_INVALID_OFFSET;
    while (remaining != 0U) {
        uint32_t chunk = (remaining > W25Q64_VERIFY_CHUNK_BYTES) ? W25Q64_VERIFY_CHUNK_BYTES : remaining;
        uint32_t i;
        if (w25q64_read_address(W25Q64_CMD_FAST_READ, current, W25Q64_FAST_READ_DUMMY_CYCLES,
                                scratch, chunk) != HAL_OK) {
            return (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_PERIPHERAL;
        }
        for (i = 0U; i < chunk; ++i) {
            if (scratch[i] != 0xFFU) {
                if (first_programmed_offset != NULL) *first_programmed_offset = current + i;
                return BSP_W25Q64_OK;
            }
        }
        current += chunk;
        remaining -= chunk;
    }
    *out_erased = 1U;
    return BSP_W25Q64_OK;
}

/** @brief 公共初始化/恢复核心；只归一化已有 CubeMX 句柄，不重新拥有 RCC/GPIO/QUADSPI 配置。 */
static BSP_W25Q64_Status w25q64_init_core(BSP_W25Q64_Operation operation)
{
    uint8_t id[3] = {0U, 0U, 0U};
    HAL_QSPI_StateTypeDef state;

    { BSP_W25Q64_Status begin_status = w25q64_begin(operation, 0U, 0U); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    s_stats.ready = 0U;
    s_stats.kernel_hz = 0U;
    s_stats.bus_hz = 0U;
    s_stats.jedec_id = 0U;
    s_stats.manufacturer_id = 0U;
    s_stats.memory_type = 0U;
    s_stats.capacity_id = 0U;
    s_stats.last_status1 = 0U;
    s_stats.last_status2 = 0U;
    s_stats.last_status3 = 0U;
    s_stats.status3_supported = 0U;
    s_stats.status3_valid = 0U;
    s_status3_support_known = 0U;
    s_stats.array_protected = 0U;
    s_stats.individual_block_protect = 0U;
    s_stats.geometry_valid = 0U;
    s_stats.status3_policy = (uint8_t)BSP_W25Q64_SR3_POLICY;

    /* `.ioc` 固定 QSPI kernel=D1HCLK/HCLK3=240MHz；ClockPrescaler=5，所以串行时钟为40MHz。 */
    if (!w25q64_hardware_contract_valid()) {
        /* BSP 不重新配置硬件；若 `.ioc`/Generate 漂移导致 QSPI 未初始化或串行时钟不是40MHz，直接拒绝访问。 */
        return w25q64_fail(BSP_W25Q64_ERROR_PERIPHERAL, 0U, 1U);
    }

    /* 正常启动时 CubeMX MX_QUADSPI_Init() 已把句柄置 READY。重复 BSP init/recover 时若上一次 HAL 操作异常退出，
     * 只用 HAL_QSPI_Abort() 归一化状态，不重新拥有/改写 RCC、GPIO 或 init 参数。 */
    state = HAL_QSPI_GetState(&hqspi);
    if (state != HAL_QSPI_STATE_READY) {
        if (w25q64_set_hal_status(HAL_QSPI_Abort(&hqspi)) != HAL_OK ||
            HAL_QSPI_GetState(&hqspi) != HAL_QSPI_STATE_READY) {
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
        }
        ++s_stats.peripheral_resets;
    }

    if (w25q64_command_only(W25Q64_CMD_RESET_ENABLE) != HAL_OK ||
        w25q64_command_only(W25Q64_CMD_RESET_MEMORY) != HAL_OK) {
        return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
    }
    HAL_Delay(1U);

    if (w25q64_read_no_address(W25Q64_CMD_JEDEC_ID, id, sizeof(id)) != HAL_OK) {
        return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
    }

    s_stats.manufacturer_id = id[0];
    s_stats.memory_type = id[1];
    s_stats.capacity_id = id[2];
    s_stats.jedec_id = ((uint32_t)id[0] << 16U) | ((uint32_t)id[1] << 8U) | (uint32_t)id[2];

    if (id[0] != BSP_W25Q64_EXPECTED_MFR_ID || id[2] != BSP_W25Q64_EXPECTED_CAPACITY_ID) {
        return w25q64_fail(BSP_W25Q64_ERROR_JEDEC, 0U, 1U);
    }

    if (w25q64_wait_ready(W25Q64_QSPI_IO_TIMEOUT_MS) != HAL_OK) {
        return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
    }
    {
        BSP_W25Q64_StatusRegisters regs;
        if (w25q64_read_status_registers_raw(&regs) != HAL_OK) {
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
        }
    }

    s_stats.ready = 1U;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_Init(void)
{
    return w25q64_init_core(BSP_W25Q64_OP_INIT);
}

BSP_W25Q64_Status BSP_W25Q64_Recover(void)
{
    return w25q64_init_core(BSP_W25Q64_OP_RECOVER);
}

uint8_t BSP_W25Q64_IsReady(void)
{
    return s_stats.ready;
}

uint8_t BSP_W25Q64_IsOperationActive(void)
{
    return s_operation_active;
}

const char *BSP_W25Q64_GetStatusName(BSP_W25Q64_Status status)
{
    switch (status) {
    case BSP_W25Q64_OK:               return "OK";
    case BSP_W25Q64_ERROR_ARGUMENT:   return "ARGUMENT";
    case BSP_W25Q64_ERROR_BUSY:       return "BUSY";
    case BSP_W25Q64_ERROR_NOT_READY:  return "NOT_READY";
    case BSP_W25Q64_ERROR_TIMEOUT:    return "TIMEOUT";
    case BSP_W25Q64_ERROR_JEDEC:      return "JEDEC";
    case BSP_W25Q64_ERROR_PROGRAM:    return "PROGRAM";
    case BSP_W25Q64_ERROR_PROGRAM_CONFLICT: return "PROGRAM_CONFLICT";
    case BSP_W25Q64_ERROR_ERASE:      return "ERASE";
    case BSP_W25Q64_ERROR_VERIFY:     return "VERIFY";
    case BSP_W25Q64_ERROR_PROTECTED:  return "PROTECTED";
    case BSP_W25Q64_ERROR_PERIPHERAL: return "PERIPHERAL";
    case BSP_W25Q64_ERROR_CONTEXT:    return "CONTEXT";
    default:                           return "UNKNOWN";
    }
}

const char *BSP_W25Q64_GetOperationName(BSP_W25Q64_Operation operation)
{
    switch (operation) {
    case BSP_W25Q64_OP_NONE:          return "NONE";
    case BSP_W25Q64_OP_INIT:          return "INIT";
    case BSP_W25Q64_OP_RECOVER:       return "RECOVER";
    case BSP_W25Q64_OP_READ:          return "READ";
    case BSP_W25Q64_OP_WRITE:         return "WRITE";
    case BSP_W25Q64_OP_ERASE_SECTOR:  return "ERASE_SECTOR";
    case BSP_W25Q64_OP_ERASE_RANGE:   return "ERASE_RANGE";
    case BSP_W25Q64_OP_READ_STATUS1:  return "READ_STATUS1";
    case BSP_W25Q64_OP_READ_STATUS_REGISTERS: return "READ_STATUS_REGS";
    case BSP_W25Q64_OP_VERIFY:        return "VERIFY";
    case BSP_W25Q64_OP_CHECK_ERASED:  return "CHECK_ERASED";
    case BSP_W25Q64_OP_CHECK_PROGRAM_COMPATIBLE: return "CHECK_PROGRAM";
    case BSP_W25Q64_OP_PROGRAM_CHECKED: return "PROGRAM_CHECKED";
    case BSP_W25Q64_OP_ERASE_RANGE_CHECKED: return "ERASE_CHECKED";
    default:                           return "UNKNOWN";
    }
}

BSP_W25Q64_Status BSP_W25Q64_ReadStatus1(uint8_t *out_status1)
{
    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_READ_STATUS1, 0U, 1U); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (out_status1 == NULL) return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    if (!w25q64_hardware_contract_valid()) return w25q64_fail(BSP_W25Q64_ERROR_PERIPHERAL, 0U, 1U);
    if (w25q64_read_status1_raw(out_status1) != HAL_OK) return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_ReadStatusRegisters(BSP_W25Q64_StatusRegisters *out_registers)
{
    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_READ_STATUS_REGISTERS, 0U, 3U); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (out_registers == NULL) return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    if (!w25q64_hardware_contract_valid()) return w25q64_fail(BSP_W25Q64_ERROR_PERIPHERAL, 0U, 1U);
    if (w25q64_read_status_registers_raw(out_registers) != HAL_OK) {
        return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
    }
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_Read(uint32_t offset, void *dst, uint32_t length)
{
    uint8_t *out = (uint8_t *)dst;
    uint32_t current = offset;
    uint32_t remaining = length;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_READ, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (!w25q64_range_ok(offset, length) || (length != 0U && dst == NULL)) {
        return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    }
    if (length == 0U) return w25q64_ok();
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }

    while (remaining != 0U) {
        uint32_t chunk = (remaining > W25Q64_READ_CHUNK_BYTES) ? W25Q64_READ_CHUNK_BYTES : remaining;
        if (w25q64_read_address(W25Q64_CMD_FAST_READ, current, W25Q64_FAST_READ_DUMMY_CYCLES, out, chunk) != HAL_OK) {
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
        }
        current += chunk;
        out += chunk;
        remaining -= chunk;
    }
    ++s_stats.reads;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_Write(uint32_t offset, const void *src, uint32_t length)
{
    const uint8_t *in = (const uint8_t *)src;
    uint32_t current = offset;
    uint32_t remaining = length;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_WRITE, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (!w25q64_range_ok(offset, length) || (length != 0U && src == NULL)) {
        return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    }
    if (length == 0U) return w25q64_ok();
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }
    {
        BSP_W25Q64_Status modify_status = w25q64_check_modify_allowed();
        if (modify_status != BSP_W25Q64_OK) return modify_status;
    }

    while (remaining != 0U) {
        uint32_t page_remaining = BSP_W25Q64_PAGE_SIZE - (current & (BSP_W25Q64_PAGE_SIZE - 1UL));
        uint32_t chunk = (remaining < page_remaining) ? remaining : page_remaining;

        if (w25q64_write_enable() != HAL_OK) return w25q64_fail_hal(BSP_W25Q64_ERROR_PROGRAM);
        if (w25q64_write_address(W25Q64_CMD_PAGE_PROGRAM, current, in, chunk) != HAL_OK) {
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PROGRAM);
        }
        if (w25q64_wait_ready(W25Q64_PROGRAM_TIMEOUT_MS) != HAL_OK) {
            /* 器件 BUSY 超时后状态已经无法证明，必须 ready=0；下一次使用只能显式 Init/Recover + JEDEC。 */
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PROGRAM);
        }

        current += chunk;
        in += chunk;
        remaining -= chunk;
    }
    ++s_stats.writes;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_CheckProgramCompatible(uint32_t offset, const void *desired, uint32_t length,
                                                     uint8_t *out_compatible, uint32_t *first_conflict_offset)
{
    BSP_W25Q64_Status status;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_CHECK_PROGRAM_COMPATIBLE, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    ++s_stats.program_checks;
    if (first_conflict_offset != NULL) *first_conflict_offset = W25Q64_INVALID_OFFSET;
    if (out_compatible == NULL || !w25q64_range_ok(offset, length) || (length != 0U && desired == NULL)) {
        return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    }
    *out_compatible = 0U;
    if (length == 0U) {
        *out_compatible = 1U;
        return w25q64_ok();
    }
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }

    status = w25q64_check_program_compatible_raw(offset, (const uint8_t *)desired, length,
                                                  out_compatible, first_conflict_offset);
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);
    if (*out_compatible == 0U) ++s_stats.program_conflicts;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_ProgramChecked(uint32_t offset, const void *src, uint32_t length,
                                             uint32_t *first_problem_offset)
{
    BSP_W25Q64_Status status;
    uint8_t compatible = 0U;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_PROGRAM_CHECKED, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    ++s_stats.program_checks;
    if (first_problem_offset != NULL) *first_problem_offset = W25Q64_INVALID_OFFSET;
    if (!w25q64_range_ok(offset, length) || (length != 0U && src == NULL)) {
        return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    }
    if (length == 0U) return w25q64_ok();
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }

    status = w25q64_modify_allowed_raw();
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);

    status = w25q64_check_program_compatible_raw(offset, (const uint8_t *)src, length,
                                                  &compatible, first_problem_offset);
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);
    if (compatible == 0U) {
        ++s_stats.program_conflicts;
        return w25q64_fail(BSP_W25Q64_ERROR_PROGRAM_CONFLICT, 0U, 0U);
    }

    status = w25q64_program_raw(offset, (const uint8_t *)src, length);
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);

    ++s_stats.verify_calls;
    status = w25q64_verify_raw(offset, (const uint8_t *)src, length, first_problem_offset);
    if (status == BSP_W25Q64_ERROR_VERIFY) ++s_stats.verify_failures;
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);

    ++s_stats.writes;
    ++s_stats.checked_writes;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_EraseSector(uint32_t offset)
{
    uint32_t sector;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_ERASE_SECTOR, offset, BSP_W25Q64_SECTOR_SIZE); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (!w25q64_range_ok(offset, 1U)) return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }
    {
        BSP_W25Q64_Status modify_status = w25q64_check_modify_allowed();
        if (modify_status != BSP_W25Q64_OK) return modify_status;
    }

    sector = offset & ~(BSP_W25Q64_SECTOR_SIZE - 1UL);
    if (w25q64_write_enable() != HAL_OK) return w25q64_fail_hal(BSP_W25Q64_ERROR_ERASE);
    if (w25q64_command_address(W25Q64_CMD_SECTOR_ERASE_4K, sector) != HAL_OK) {
        return w25q64_fail_hal(BSP_W25Q64_ERROR_ERASE);
    }
    if (w25q64_wait_ready(W25Q64_ERASE_TIMEOUT_MS) != HAL_OK) {
        return w25q64_fail_hal(BSP_W25Q64_ERROR_ERASE);
    }
    ++s_stats.sector_erases;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_EraseRange(uint32_t offset, uint32_t length)
{
    uint32_t start;
    uint32_t end;
    uint32_t current;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_ERASE_RANGE, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (!w25q64_range_ok(offset, length)) return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    if (length == 0U) return w25q64_ok();
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }
    {
        BSP_W25Q64_Status modify_status = w25q64_check_modify_allowed();
        if (modify_status != BSP_W25Q64_OK) return modify_status;
    }

    start = offset & ~(BSP_W25Q64_SECTOR_SIZE - 1UL);
    end = offset + length;
    end = (end + BSP_W25Q64_SECTOR_SIZE - 1UL) & ~(BSP_W25Q64_SECTOR_SIZE - 1UL);
    current = start;

    while (current < end) {
        uint32_t remaining = end - current;
        uint8_t use_block64 = (uint8_t)(((current & (BSP_W25Q64_BLOCK64_SIZE - 1UL)) == 0UL) &&
                                         (remaining >= BSP_W25Q64_BLOCK64_SIZE));
        uint8_t command = use_block64 ? W25Q64_CMD_BLOCK_ERASE_64K : W25Q64_CMD_SECTOR_ERASE_4K;
        uint32_t timeout_ms = use_block64 ? W25Q64_BLOCK_ERASE_TIMEOUT_MS : W25Q64_ERASE_TIMEOUT_MS;
        uint32_t erased_bytes = use_block64 ? BSP_W25Q64_BLOCK64_SIZE : BSP_W25Q64_SECTOR_SIZE;

        if (w25q64_write_enable() != HAL_OK) return w25q64_fail_hal(BSP_W25Q64_ERROR_ERASE);
        if (w25q64_command_address(command, current) != HAL_OK) return w25q64_fail_hal(BSP_W25Q64_ERROR_ERASE);
        if (w25q64_wait_ready(timeout_ms) != HAL_OK) return w25q64_fail_hal(BSP_W25Q64_ERROR_ERASE);

        /* 统计字段继续以“等效 4KiB 扇区数”为单位，避免改变既有 status 语义。 */
        s_stats.sector_erases += erased_bytes / BSP_W25Q64_SECTOR_SIZE;
        current += erased_bytes;
    }
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_EraseRangeChecked(uint32_t offset, uint32_t length,
                                                uint32_t *first_programmed_offset)
{
    uint32_t start;
    uint32_t end;
    uint32_t current;
    BSP_W25Q64_Status status;
    uint8_t erased = 0U;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_ERASE_RANGE_CHECKED, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    if (first_programmed_offset != NULL) *first_programmed_offset = W25Q64_INVALID_OFFSET;
    if (!w25q64_range_ok(offset, length)) return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    if (length == 0U) {
        ++s_stats.checked_erases;
        return w25q64_ok();
    }
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }

    status = w25q64_modify_allowed_raw();
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);

    start = offset & ~(BSP_W25Q64_SECTOR_SIZE - 1UL);
    end = offset + length;
    end = (end + BSP_W25Q64_SECTOR_SIZE - 1UL) & ~(BSP_W25Q64_SECTOR_SIZE - 1UL);
    current = start;

    while (current < end) {
        uint32_t remaining = end - current;
        uint8_t use_block64 = (uint8_t)(((current & (BSP_W25Q64_BLOCK64_SIZE - 1UL)) == 0UL) &&
                                         (remaining >= BSP_W25Q64_BLOCK64_SIZE));
        uint8_t command = use_block64 ? W25Q64_CMD_BLOCK_ERASE_64K : W25Q64_CMD_SECTOR_ERASE_4K;
        uint32_t timeout_ms = use_block64 ? W25Q64_BLOCK_ERASE_TIMEOUT_MS : W25Q64_ERASE_TIMEOUT_MS;
        uint32_t erased_bytes = use_block64 ? BSP_W25Q64_BLOCK64_SIZE : BSP_W25Q64_SECTOR_SIZE;

        if (w25q64_write_enable() != HAL_OK) {
            status = (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_ERASE;
            return w25q64_fail_status(status);
        }
        if (w25q64_command_address(command, current) != HAL_OK) {
            status = (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_ERASE;
            return w25q64_fail_status(status);
        }
        if (w25q64_wait_ready(timeout_ms) != HAL_OK) {
            status = (s_last_hal_status == HAL_TIMEOUT) ? BSP_W25Q64_ERROR_TIMEOUT : BSP_W25Q64_ERROR_ERASE;
            return w25q64_fail_status(status);
        }
        s_stats.sector_erases += erased_bytes / BSP_W25Q64_SECTOR_SIZE;
        current += erased_bytes;
    }

    ++s_stats.erase_checks;
    status = w25q64_check_erased_raw(start, end - start, &erased, first_programmed_offset);
    if (status != BSP_W25Q64_OK) return w25q64_fail_status(status);
    if (erased == 0U) return w25q64_fail(BSP_W25Q64_ERROR_VERIFY, 0U, 0U);

    ++s_stats.checked_erases;
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_Verify(uint32_t offset, const void *expected, uint32_t length,
                                    uint32_t *first_mismatch_offset)
{
    const uint8_t *reference = (const uint8_t *)expected;
    uint8_t scratch[W25Q64_VERIFY_CHUNK_BYTES];
    uint32_t current = offset;
    uint32_t remaining = length;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_VERIFY, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    ++s_stats.verify_calls;
    if (first_mismatch_offset != NULL) *first_mismatch_offset = W25Q64_INVALID_OFFSET;

    if (!w25q64_range_ok(offset, length) || (length != 0U && expected == NULL)) {
        return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    }
    if (length == 0U) return w25q64_ok();
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }

    while (remaining != 0U) {
        uint32_t chunk = (remaining > W25Q64_VERIFY_CHUNK_BYTES) ? W25Q64_VERIFY_CHUNK_BYTES : remaining;
        uint32_t i;

        if (w25q64_read_address(W25Q64_CMD_FAST_READ, current, W25Q64_FAST_READ_DUMMY_CYCLES, scratch, chunk) != HAL_OK) {
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
        }
        for (i = 0U; i < chunk; ++i) {
            if (scratch[i] != reference[i]) {
                uint32_t mismatch = current + i;
                ++s_stats.verify_failures;
                if (first_mismatch_offset != NULL) *first_mismatch_offset = mismatch;
                return w25q64_fail(BSP_W25Q64_ERROR_VERIFY, 0U, 0U);
            }
        }
        current += chunk;
        reference += chunk;
        remaining -= chunk;
    }
    return w25q64_ok();
}

BSP_W25Q64_Status BSP_W25Q64_CheckErased(uint32_t offset, uint32_t length, uint8_t *out_erased,
                                         uint32_t *first_programmed_offset)
{
    uint8_t scratch[W25Q64_VERIFY_CHUNK_BYTES];
    uint32_t current = offset;
    uint32_t remaining = length;

    { BSP_W25Q64_Status begin_status = w25q64_begin(BSP_W25Q64_OP_CHECK_ERASED, offset, length); if (begin_status != BSP_W25Q64_OK) return begin_status; }
    ++s_stats.erase_checks;
    if (first_programmed_offset != NULL) *first_programmed_offset = W25Q64_INVALID_OFFSET;

    if (out_erased == NULL || !w25q64_range_ok(offset, length)) {
        return w25q64_fail(BSP_W25Q64_ERROR_ARGUMENT, 0U, 0U);
    }
    *out_erased = 0U;
    if (length == 0U) {
        *out_erased = 1U;
        return w25q64_ok();
    }
    {
        BSP_W25Q64_Status ready_status = w25q64_require_ready_contract();
        if (ready_status != BSP_W25Q64_OK) return ready_status;
    }

    while (remaining != 0U) {
        uint32_t chunk = (remaining > W25Q64_VERIFY_CHUNK_BYTES) ? W25Q64_VERIFY_CHUNK_BYTES : remaining;
        uint32_t i;

        if (w25q64_read_address(W25Q64_CMD_FAST_READ, current, W25Q64_FAST_READ_DUMMY_CYCLES, scratch, chunk) != HAL_OK) {
            return w25q64_fail_hal(BSP_W25Q64_ERROR_PERIPHERAL);
        }
        for (i = 0U; i < chunk; ++i) {
            if (scratch[i] != 0xFFU) {
                if (first_programmed_offset != NULL) *first_programmed_offset = current + i;
                return w25q64_ok();
            }
        }
        current += chunk;
        remaining -= chunk;
    }

    *out_erased = 1U;
    return w25q64_ok();
}

void BSP_W25Q64_GetStats(BSP_W25Q64_Stats *out_stats)
{
    if (out_stats == NULL) return;
    *out_stats = s_stats;
}
