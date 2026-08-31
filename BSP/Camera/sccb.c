/**
 * @file sccb.c
 * @brief OV2640 SCCB 两线软件时序、ACK 检查与 8位寄存器事务实现。
 *
 * @details
 * SCCB 控制面只负责传感器寄存器配置，视频像素完全由 DCMI 接收。SCL/SDA 在 CubeMX 中配置成
 * 开漏 GPIO，本文件通过“输出 1 = 释放总线，由外部上拉拉高”的方式模拟两线协议。
 *
 * 时序延时使用 Cortex-M7 DWT CYCCNT，而不是空 for 循环，从而使 Debug/释放优化等级变化不会把
 * 延时压缩到不可预测。这里仍属于软件位模拟：调用期间 CPU 忙等，故只适用于初始化/低频调参，
 * 不应放进逐像素、逐帧热路径。
 *
 * OV2640 单寄存器读取采用已验证的 SCCB 厂商序列：写设备地址+子地址 -> 停止 -> 新启动 -> 读取。
 * 它不是为了追求标准 I2C 重复开始的最短事务，而是优先兼容不同 OV2640 模组。
 *
 * @warning 本模块没有多主机/RTOS 并发仲裁。当前假设只有应用层/摄像头控制路径串行调用；若未来从多个
 * 任务或 ISR 并发访问，必须在更高层加互斥，不能只依赖 GPIO 原子写。
 */
#include "sccb.h"

/*
 * SCCB 只在摄像头初始化/调参时运行。用 DWT 周期计数器做短延时，可以避免旧例程
 * “for循环次数依赖编译器优化等级”的问题；SystemCoreClock 在 App_Init 前已正确更新。
 */
/**
 * @brief 使用 DWT 周期计数器产生近似微秒级忙等延时。
 * @param us 目标延时微秒数。
 * @details 若 CYCCNT 尚未开启，函数会使能 CoreDebug trace/DWT 并清零计数器；随后按 SystemCoreClock
 * 换算目标周期。无符号差值允许 CYCCNT 在等待期间自然回卷。该延时用于 SCCB 半周期，不是通用调度器。
 */
static void sccb_delay_us(uint32_t us)
{
    /* 局部变量：`cycles_per_us`：时间量，单位微秒；用于 `sccb_delay_us()` 的诊断/性能计算。 */
    uint32_t cycles_per_us;
    /* 局部变量：`start`：进入忙等前的 DWT CYCCNT 快照；后续用无符号差值允许 32 位计数器自然回卷。 */
    uint32_t start;
    /* 局部变量：`target`：按当前 `SystemCoreClock` 换算得到的 DWT 等待周期数，用于实现 SCCB 位操作所需微秒级延时。 */
    uint32_t target;

    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0U) {
        CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
        DWT->CYCCNT = 0U;
        DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    }

    cycles_per_us = SystemCoreClock / 1000000UL;
    if (cycles_per_us == 0U) cycles_per_us = 1U;
    target = cycles_per_us * us;
    start = DWT->CYCCNT;
    while ((uint32_t)(DWT->CYCCNT - start) < target) { }
}

/**
 * @brief 驱动 SCCB SCL 开漏输出逻辑电平。
 * @param high 非零表示写 GPIO=SET，即释放开漏线由外部上拉拉高；0 表示主动拉低。
 */
static void sccb_scl(uint8_t high)
{
    HAL_GPIO_WritePin(SCCB_SCL_PORT, SCCB_SCL_PIN, high ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

/**
 * @brief 驱动/释放 SCCB SDA 开漏线。
 * @param high 非零=释放 SDA，0=主动拉低。
 * @note 读取 ACK/数据前必须先调用本辅助函数释放 SDA，否则 MCU 会与传感器输出争总线。
 */
static void sccb_sda(uint8_t high)
{
    HAL_GPIO_WritePin(SCCB_SDA_PORT, SCCB_SDA_PIN, high ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

/**
 * @brief 执行一个 SCCB 固定半周期延时。
 * @details 统一使用 `SCCB_HALF_PERIOD_US`，避免启动/停止/数据/ACK 各处出现不一致 magic 延迟。
 */
static void sccb_delay(void)
{
    sccb_delay_us(SCCB_HALF_PERIOD_US);
}

/**
 * @brief 产生 SCCB 开始：SCL 为高期间 SDA 从高跳到低，随后拉低 SCL 进入数据期。
 * @details 调用前不要求显式发送停止；函数先释放两根线形成确定的空闲基线，再制造起始边沿。
 */
static void sccb_start(void)
{
    sccb_sda(1U);
    sccb_scl(1U);
    sccb_delay();
    sccb_sda(0U);
    sccb_delay();
    sccb_scl(0U);
    sccb_delay();
}

/**
 * @brief 产生 SCCB 停止：SCL 为高期间 SDA 从低跳到高，最终释放总线。
 * @details 所有公开事务无论成功失败都会执行停止，避免 NACK 后总线长期停在半事务状态。
 */
static void sccb_stop(void)
{
    sccb_scl(0U);
    sccb_sda(0U);
    sccb_delay();
    sccb_scl(1U);
    sccb_delay();
    sccb_sda(1U);
    sccb_delay();
}

/**
 * @brief 在第 9 个时钟释放 SDA 并采样从机 ACK。
 * @return 1=采样到低电平 ACK；0=高电平 NACK。
 * @details 采样完成后重新拉低 SCL，保证调用者可直接继续下一字节。没有无限等待，因此不会因为从机失联卡死在 ACK 轮询。
 */
static uint8_t sccb_wait_ack(void)
{
    /* 局部变量：`ack`：SCCB 从设备 ACK 采样结果；0 表示拉低应答成功，非 0 表示 NACK/超时。 */
    uint8_t ack;

    /* SDA=1 对开漏输出等价于释放总线，由外部上拉拉高。 */
    sccb_sda(1U);
    sccb_delay();
    sccb_scl(1U);
    sccb_delay();
    ack = (HAL_GPIO_ReadPin(SCCB_SDA_PORT, SCCB_SDA_PIN) == GPIO_PIN_RESET) ? 1U : 0U;
    sccb_scl(0U);
    sccb_delay();
    return ack;
}

/**
 * @brief 最高有效位优先发送一个 8位 SCCB 字节并检查从机 ACK。
 * @param value 要发送的数据；函数内部左移工作副本，不影响调用者。
 * @return 1=第 9 个时钟收到 ACK；0=NACK。
 * @details 每一位都在 SCL 低时设置 SDA，在 SCL 高时保持稳定，符合 SCCB/I2C 基本数据有效窗口。
 */
static uint8_t sccb_write_byte(uint8_t value)
{
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    for (i = 0U; i < 8U; ++i) {
        sccb_sda((value & 0x80U) ? 1U : 0U);
        sccb_delay();
        sccb_scl(1U);
        sccb_delay();
        sccb_scl(0U);
        value <<= 1U;
    }
    sccb_sda(1U);
    return sccb_wait_ack();
}

/**
 * @brief 从 SCCB 从机最高有效位优先读取一个字节，并以 NACK 结束单字节读取。
 * @return 采样到的 8位数据。
 * @details 先释放 SDA 让传感器驱动数据；8 位后主机保持 SDA 高并给第 9 个时钟表示“不再继续读”，随后由外层停止收尾。
 */
static uint8_t sccb_read_byte_nack(void)
{
    /* 局部变量：`value`：SCCB 读字节的 8 位接收累加器；每个 SCL 周期左移一位并把当前 SDA 电平并入最低位。 */
    uint8_t value = 0U;
    /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
    uint32_t i;

    sccb_sda(1U);
    for (i = 0U; i < 8U; ++i) {
        value <<= 1U;
        sccb_scl(1U);
        sccb_delay();
        if (HAL_GPIO_ReadPin(SCCB_SDA_PORT, SCCB_SDA_PIN) == GPIO_PIN_SET) value |= 1U;
        sccb_scl(0U);
        sccb_delay();
    }

    /* 单字节读取结束时主机发送 NACK：SDA 保持高，给出第9个时钟。 */
    sccb_sda(1U);
    sccb_scl(1U);
    sccb_delay();
    sccb_scl(0U);
    sccb_delay();
    return value;
}

/**
 * @brief 执行 OV2640 单寄存器写事务。
 * @param reg 8位寄存器子地址。
 * @param value 写入值。
 * @return 1=设备地址、寄存器地址、数据三个字节都获得 ACK；否则 0。
 * @details 事务始终以停止结束；返回失败后上层可记录错误或重试，不需要额外做 bus 复位。
 */
uint8_t SCCB_WriteReg(uint8_t reg, uint8_t value)
{
    /* 局部变量：`ok`：当前复合操作是否仍保持成功的布尔标志；任一步失败后用于阻止继续发布结果。 */
    uint8_t ok = 0U;

    sccb_start();
    if (sccb_write_byte(OV2640_DEVICE_ADDRESS) &&
        sccb_write_byte(reg) &&
        sccb_write_byte(value)) {
        ok = 1U;
    }
    sccb_stop();
    return ok;
}

/**
 * @brief 可靠读取 OV2640 单个 8位寄存器，并把通信成功与“寄存器值恰好为0”区分开。
 * @param reg 寄存器子地址。
 * @param value 成功时写入结果；NULL 立即失败且不会发起总线事务。
 * @return 1=写子地址阶段和读地址阶段都 ACK；0=任一 NACK/参数非法。
 * @details 使用停止分隔写子地址事务与读取事务，这是当前模组上已验证的 SCCB 序列。
 */
uint8_t SCCB_ReadRegChecked(uint8_t reg, uint8_t *value)
{
    /* 局部变量：`ok`：当前复合操作是否仍保持成功的布尔标志；任一步失败后用于阻止继续发布结果。 */
    uint8_t ok = 0U;

    if (value == NULL) return 0U;

    /* OV2640/SCCB 厂商参考序列：先完成“写子地址”事务并停止，再开启新的读事务。
     * I2C 重复开始在很多器件上也能工作，但这里优先保持已验证的 SCCB 时序，避免
     * 某些 OV2640 模组/上拉组合对重复开始的兼容差异。 */
    sccb_start();
    if (sccb_write_byte(OV2640_DEVICE_ADDRESS) && sccb_write_byte(reg)) {
        sccb_stop();
        sccb_start();
        if (sccb_write_byte((uint8_t)(OV2640_DEVICE_ADDRESS | 0x01U))) {
            *value = sccb_read_byte_nack();
            ok = 1U;
        }
    }
    sccb_stop();
    return ok;
}

/**
 * @brief 兼容旧驱动的“只返回数值”读寄存器接口。
 * @param reg 寄存器地址。
 * @return 读取值；通信失败时也返回 0，因此无法区分“真实 0”和错误。
 * @note 新代码需要诊断可靠性时优先使用 SCCB_ReadRegChecked()。
 */
uint8_t SCCB_ReadReg(uint8_t reg)
{
    /* 局部变量：`value`：SCCB 读字节的 8 位接收累加器；每个 SCL 周期左移一位并把当前 SDA 电平并入最低位。 */
    uint8_t value = 0U;
    (void)SCCB_ReadRegChecked(reg, &value);
    return value;
}
