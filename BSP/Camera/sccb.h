#ifndef BSP_CAMERA_SCCB_H
#define BSP_CAMERA_SCCB_H

/**
 * @file sccb.h
 * @brief OV2640 SCCB 软件总线接口。
 *
 * 本模块只负责 OV2640 的 8位寄存器读写，不拥有 GPIO 初始化。
 * PI8/PI9 必须在 CubeMX 中分别配置用户标签（`User Label`） `SCCB_SCL` / `SCCB_SDA`，
 * GPIO 模式=开漏、无上下拉；实际上拉由摄像头模块提供。
 *
 * SCCB 与 I2C 的线级时序非常相近，OV2640 使用 8位设备地址：
 * 写地址 0x60，读地址 0x61。本实现只在初始化/调参时使用，视频数据走 DCMI，
 * 因此优先考虑可靠、可诊断，而不是把软件位模拟做成最高速。
 */

#include "main.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @section sccb_electrical_contract 电气与地址约定
 * `OV2640_DEVICE_ADDRESS` 使用 8 位写地址 0x60；读事务在运行时 OR 0x01 得 0x61。
 * SCL/SDA 必须是开漏输出，GPIO 写 SET 代表“释放”，真实高电平由摄像头模组外部上拉产生。
 */
#define OV2640_DEVICE_ADDRESS 0x60U
#define SCCB_ACK_OK           1U
#define SCCB_ACK_ERR          0U

#define SCCB_SCL_PORT SCCB_SCL_GPIO_Port
#define SCCB_SCL_PIN  SCCB_SCL_Pin
#define SCCB_SDA_PORT SCCB_SDA_GPIO_Port
#define SCCB_SDA_PIN  SCCB_SDA_Pin

/** 约 2us 的半周期目标；实际频率还包含 HAL_GPIO_WritePin()/ReadPin 开销。 */
#define SCCB_HALF_PERIOD_US 2U

/**
 * @brief 写一个 8位 OV2640 寄存器。
 * @param reg 当前传感器/DSP 寄存器组中的 8位子地址。
 * @param value 数据。
 * @return 1=地址/子地址/数据均 ACK；0=任一阶段 NACK。
 * @note 公开接口不可重入；当前只允许摄像头控制路径串行调用。
 */
uint8_t SCCB_WriteReg(uint8_t reg, uint8_t value);

/**
 * @brief 读 OV2640 一个 8位寄存器。
 * @param reg 寄存器地址。
 * @param value 输出数据，不能为空。
 * @return 1=完整事务成功；0=NACK/非法参数。
 */
uint8_t SCCB_ReadRegChecked(uint8_t reg, uint8_t *value);

/**
 * @brief 兼容传统 OV2640 驱动的简化读接口。
 * @param reg 要读取的 OV2640 8 位寄存器地址；函数按当前 SCCB 从设备地址发起完整读事务。
 * @return 成功时为寄存器值；失败时返回 0。需要区分“真实 0”和“通信失败”时使用 SCCB_ReadRegChecked()。
 */
uint8_t SCCB_ReadReg(uint8_t reg);

#ifdef __cplusplus
}
#endif

#endif /* BSP_CAMERA_SCCB_H：头文件保护结束。 */
