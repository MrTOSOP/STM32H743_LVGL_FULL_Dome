#ifndef CUBE_DEMO_H
#define CUBE_DEMO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/**
 * @file cube_demo.h
 * @brief 三维旋转立方体显示动画测试的公开接口。
 *
 * @details
 * 本模块只负责“CPU 在一块已经归应用层所有的 LCD 帧缓冲中绘制一帧立方体”。
 * 它不直接启动 SPI、不等待 DMA、不切换帧缓冲，也不修改 LCD 控制器寄存器。
 * 因此它可以安全地接入现有应用层双帧缓冲调度器，并继续复用
 * `LCD_TryPresentFrameBuffer()` 已经验证过的 D-缓存写回和 SPI DMA 所有权协议。
 *
 * 该动画不是静态伪三维图片：每一帧都会根据系统 Tick 重新计算三个欧拉旋转角，依次执行
 * 三维旋转、透视投影、面的深度排序、背面判定、三角形扫描线填充和可见边描绘。
 * 这样既能直观看出 LCD 连续动画是否流畅，也能同时覆盖浮点运算、二维绘图、双缓冲、
 * D-缓存写回、长像素 DMA 以及页面切换等真实运行路径。
 *
 * @par 调用约束
 * - `frame` 必须来自 `LCD_GetFrameBuffer()`，并且当前不处于 LCD DMA 使用状态；
 * - 调用者负责在绘制完成后通过 `LCD_TryPresentFrameBuffer()` 提交；
 * - 本函数允许每一轮主循环调用一次，不包含 `HAL_Delay()` 或任何阻塞等待；
 * - `now_ms` 应传入 `HAL_GetTick()` 的当前值，动画速度因此不依赖实际显示帧率。
 */

/**
 * @brief 在指定 LCD 帧缓冲中绘制一帧带透视效果的旋转三维立方体。
 *
 * @param frame   当前由 CPU 独占、允许写入的 LCD 帧缓冲首地址。
 * @param now_ms  当前系统毫秒 Tick；仅用于计算动画相位，允许自然发生 32 位回绕。
 *
 * @note 当 `frame == NULL` 时函数直接返回，不会访问无效内存。
 * @note 本函数只写帧缓冲，不会自动把这一帧送到屏幕。
 */
void Cube_Demo_Render(uint16_t *frame, uint32_t now_ms);

/**
 * @brief 返回 3D 立方体页面在状态输出中使用的固定标题。
 *
 * @return 指向静态只读字符串的指针；调用者不能释放或修改该字符串。
 */
const char *Cube_Demo_GetTitle(void);

#ifdef __cplusplus
}
#endif

#endif /* CUBE_DEMO_H：三维立方体动画测试接口的头文件保护结束。 */
