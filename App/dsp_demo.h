#ifndef DSP_DEMO_H
#define DSP_DEMO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/**
 * @file dsp_demo.h
 * @brief 信号/DSP/李萨如可视化模块的公共接口。
 *
 * @details
 * 本模块属于应用层层，而不是 BSP。它只负责“生成信号、调用 CMSIS-DSP、把结果画到
 * 已经取得所有权的帧缓冲”；不会直接访问 SPI5、DMA、FMC、MPU 或 UART 寄存器。
 * 因此以后继续用 CubeMX 的“重新生成代码”功能时，不需要把 DSP 业务塞进 Core/Src 自动生成文件。
 *
 * 设计目标：
 * - 使用 Cortex-M7 FPU + CMSIS-DSP float32 路线，优先可读性和可验证性；
 * - 波形动画由 HAL_GetTick() 的时间决定，不绑定“每提交一帧阶段++”，所以 FPS 变化不会
 *   改变动画物理速度；
 * - 当前演示阶段的 DSP 工作数组使用 `MEM_SDRAM_CACHED`，这是因为现阶段实时性要求不高、优先保留片内 SRAM；这不是永久合同。未来有明确截止时刻时应按 DWT/缓存/总线实测把热点小工作集迁 DTCM/AXI SRAM、热点代码迁 ITCM，或采用 SDRAM 分块流水；
 * - 绘图只操作应用层当前可写帧缓冲，提交/双缓冲生命周期仍由原 LCD 驱动负责；
 * - 李萨如图使用 X/Y 参数轨迹，专门展示频率比与相位差，不当成普通 y(t) 页面处理；
 * - 所有李萨如页面均为时间驱动动态展示：保持整数频率比不变，同时缓慢调制相位/幅值，
 *   并显示沿轨迹移动的当前采样点，因此图形变化速度不依赖 LCD FPS。
 *
 * @par CMSIS-DSP 依赖
 * 工程通过 Keil RTE 选择 ARM::CMSIS-DSP 源组件，并定义 `ARM_MATH_CM7` 与
 * `ARM_MATH_LOOPUNROLL`；后者允许 CMSIS-DSP 在支持的函数中采用手工循环展开。
 * 若本机未安装对应 Pack，请在 Keil Pack Installer 安装 CMSIS-DSP 后再 `Rebuild All`。
 * 这不是 CubeMX 外设配置，因此不修改 .ioc。
 *
 * @par 应用层层最小使用示例
 * @code
 * DSP_Demo_Init();
 *
 * // 仅在确认帧缓冲当前不被 DMA 使用时绘制：
 * uint16_t *fb = LCD_GetFrameBuffer(draw_index);
 * DSP_Demo_RenderSignal(fb, DSP_SIGNAL_SINE, HAL_GetTick());
 * // 再由应用层调 LCD_TryPresentFrameBuffer(draw_index) 非阻塞提交。
 * @endcode
 */

/**
 * @section dsp_usage_contract DSP 渲染接口的正确调用方式
 *
 * 本模块**不拥有帧缓冲，也不提交帧缓冲**。调用顺序应始终是：
 *
 *   LCD_IsFrameBufferInUse(buffer_index)==0
 *       -> LCD_GetFrameBuffer(buffer_index)
 *       -> DSP_Demo_RenderSignal()/DSP_Demo_RenderProcess()/DSP_Demo_RenderLissajous()
 *       -> LCD_TryPresentFrameBuffer(buffer_index)
 *
 * 如果提交返回0，已经绘制好的内容可以保持不变，等以后再次尝试提交。不要在 DMA 已经持有这块
 * 帧缓冲后继续调用 DSP_Demo_Render*() 修改它。
 *
 * @par 时间参数怎么传
 * 所有动态页都接收 `now_ms`，推荐直接传当前 `HAL_GetTick()` 快照。动画由“时间”决定而不是
 * “第几帧”决定，所以 20FPS 和 50FPS 下运动速度一致。李萨如内部会先对 tick 做有限周期取模，
 * 以避免长时间运行后 单精度浮点时间精度下降。
 *
 * @par 一帧的推荐模板
 * @code
 * uint32_t now = HAL_GetTick();
 * uint8_t draw_index = 0U;
 * if (!LCD_IsFrameBufferInUse(draw_index)) {
 *     uint16_t *fb = LCD_GetFrameBuffer(draw_index);
 *     DSP_Demo_RenderLissajous(fb, DSP_LISSAJOUS_RATIO_2_3, now);
 *     if (LCD_TryPresentFrameBuffer(draw_index)) draw_index ^= 1U;
 * }
 * @endcode
 *
 * @warning 渲染函数会复用本模块静态 float32 工作区，不可重入；不要从 ISR 调用，也不要在
 *          两个 RTOS 任务中并发调用。当前设计假设只有应用层超级循环是唯一渲染者。
 */

/**
 * @section dsp_extension_example 新增 DSP 页面示例
 * @code
 * // 1. 在 DSP_ProcessPage 增加 DSP_PROCESS_MY_ALGO；
 * // 2. 在 dsp_demo.c 的标题表增加同顺序标题；
 * // 3. 在 DSP_Demo_RenderProcess() 增加分派；
 * // 4. 先按实时截止时刻/容量/DMA 可达性选择 DTCM/AXI/SDRAM；当前在 SDRAM 不代表未来必须留在那里；
 * // 5. 若算法需要 DMA/MDMA，DSP 模块只做算法，DMA 所有权管理应下沉到专门 BSP。
 * @endcode
 *
 * @note 本模块绘图函数不是可重入接口。当前应用层一次只渲染一个页面，因此静态工作区可
 *       安全复用；若未来引入 RTOS 并发渲染，需要把工作区实例化或增加更高层互斥策略。
 */

/**
 * @section dsp_buffer_numeric_contract 渲染缓冲区与数值计算合同
 * `DSP_Demo_Render*()` 收到的 `uint16_t *frame` 必须指向调用者已经取得独占写权限的完整 LCD 帧缓冲；
 * 本模块不会检查 DMA 是否正在读取这块内存，也不会替调用者提交/释放帧缓冲。所有 `float32_t` 工作区
 * 都是模块静态状态，函数返回后允许下一页复用，因此不要把这些内部数组地址缓存到外部。
 *
 * CMSIS-DSP 算法使用 `float32_t`，最终像素写入则遵守 LCD 模块定义的 RGB565/线序合同；以后若
 * 更换像素格式，应该先修改 LCD 的统一像素编码边界，再审计 DSP 绘图辅助函数，不能只把帧指针类型
 * 从 `uint16_t *` 改成别的类型就认为转换已经完成。
 */

/**
 * @brief 基础时域信号页面索引。
 * @details 每个枚举值对应一个完整页面；`DSP_SIGNAL_COUNT` 只用于数量/边界，不是可绘制页面。
 */
typedef enum {
    DSP_SIGNAL_SINE = 0,       /**< 平滑正弦参考信号，适合观察 AA 曲线质量。 */
    DSP_SIGNAL_SQUARE,         /**< 方波，展示快速边沿/占空结构。 */
    DSP_SIGNAL_TRIANGLE,       /**< 三角波，线性上升/下降。 */
    DSP_SIGNAL_SAWTOOTH,       /**< 锯齿波，展示线性斜坡与周期复位。 */
    DSP_SIGNAL_AM,             /**< 幅度调制：载波幅值随低频包络变化。 */
    DSP_SIGNAL_FM,             /**< 频率调制：瞬时频率随调制量变化。 */
    DSP_SIGNAL_CHIRP,          /**< 扫频/扫频，频率随时间变化。 */
    DSP_SIGNAL_JITTER,         /**< 带相位/时间抖动的周期信号。 */
    DSP_SIGNAL_IMPULSE_RING,   /**< 脉冲激励与衰减振铃组合。 */
    DSP_SIGNAL_PRBS_ISI,       /**< PRBS/码间干扰风格数字通信波形。 */
    DSP_SIGNAL_NOISE,          /**< 伪随机噪声页面。 */
    DSP_SIGNAL_MULTI_TONE,     /**< 多正弦叠加，适合与频谱页对应观察。 */
    DSP_SIGNAL_DAMPED_SINE,    /**< 阻尼正弦，幅值随时间衰减。 */
    DSP_SIGNAL_COUNT           /**< 页面数量哨兵；不要作为渲染索引。 */
} DSP_SignalPage;

/**
 * @brief CMSIS-DSP 处理演示页面索引。
 * @details 这些页面不仅画“名字”，而是实际调用 CMSIS-DSP float32 接口生成处理结果。
 */
typedef enum {
    DSP_PROCESS_FIR_LOWPASS = 0,    /**< FIR 低通：含噪输入与滤波结果。 */
    DSP_PROCESS_BIQUAD_LOWPASS,     /**< Biquad/IIR 低通处理演示。 */
    DSP_PROCESS_FFT_SPECTRUM,       /**< 256点实数 RFFT 幅度频谱。 */
    DSP_PROCESS_HANN_FFT,           /**< 汉宁加窗后 RFFT，用于观察旁瓣/泄漏差异。 */
    DSP_PROCESS_ENVELOPE,           /**< 调幅类信号的包络提取/平滑展示。 */
    DSP_PROCESS_AUTOCORRELATION,    /**< 自相关曲线，用于展示周期性。 */
    DSP_PROCESS_RMS_PEAK,           /**< 时域波形并计算 RMS/峰值数值。 */
    DSP_PROCESS_COUNT               /**< 页面数量哨兵；不要作为渲染索引。 */
} DSP_ProcessPage;

/**
 * @brief 动态李萨如 XY 页面索引。
 *
 * @details
 * 参数形式为 `x=A*sin(a*t+delta)`、`y=B*sin(b*t)`。整数频率比 `a:b` 决定轨迹的闭合结构，
 * 相位差 `delta` 决定旋转/椭圆/直线关系。当前实现为了“动态但仍保持物理意义”，不会随时间
 * 漂移整数频率比；每页只缓慢调制相位与约 +/-5% 幅值，并画一个沿轨迹移动的采样亮点。
 * `DSP_LISSAJOUS_COUNT` 只用于页面数量与边界检查。
 */
typedef enum {
    DSP_LISSAJOUS_PHASE_SWEEP_1_1 = 0, /**< 1:1，增量随时间缓慢扫描，线→椭圆→圆动态变化。 */
    DSP_LISSAJOUS_CIRCLE_1_1,          /**< 1:1 动态圆/椭圆轨道，围绕 90° 相位连续呼吸。 */
    DSP_LISSAJOUS_RATIO_1_2,           /**< 1:2 动态相位/幅值调制。 */
    DSP_LISSAJOUS_RATIO_2_3,           /**< 2:3 动态相位/幅值调制。 */
    DSP_LISSAJOUS_RATIO_3_4,           /**< 3:4 动态相位/幅值调制。 */
    DSP_LISSAJOUS_RATIO_3_5,           /**< 3:5 动态相位/幅值调制。 */
    DSP_LISSAJOUS_RATIO_4_5,           /**< 4:5 动态相位/幅值调制。 */
    DSP_LISSAJOUS_COUNT
} DSP_LissajousPage;

/**
 * @brief 一次性初始化本模块依赖的 CMSIS-DSP 实例与固定窗函数。
 * @details 建立固定 256 点 `arm_rfft_fast_instance_f32`、FIR/Biquad 实例，并预计算汉宁窗。
 *          页面渲染只清必要状态并执行算法，不会每帧重复初始化/cos 计算。
 * @post 成功时 DSP_Demo_IsReady()==1；RFFT 初始化失败时为0，状态页可见。
 * @note 应在 App_Init() 中调用一次；这是纯软件初始化，不修改 FMC/SPI/DMA/.ioc。
 */

void DSP_Demo_Init(void);

/**
 * @brief 查询 DSP 后端初始化状态。
 * @return 1=当前依赖的 CMSIS-DSP RFFT 后端准备完成；0=初始化失败/尚未初始化。
 * @note 基础信号/部分不依赖 RFFT 的页面仍是软件绘制逻辑，但应用应把0视为需要诊断的异常状态。
 */

uint8_t DSP_Demo_IsReady(void);

/**
 * @brief 返回用于状态页/日志显示的 DSP 后端名称。
 * @return 指向只读静态字符串，当前为 "CMSIS-DSP F32"；调用者不要修改或释放。
 */

const char *DSP_Demo_GetBackendName(void);

/**
 * @brief 取得基础信号页的人类可读标题。
 * @param index `DSP_SignalPage` 值。
 * @return 指向静态只读标题；越界时返回安全占位 "信号"。
 */

const char *DSP_Demo_GetSignalTitle(uint8_t index);
/**
 * @brief 取得 CMSIS-DSP 处理页标题。
 * @param index `DSP_ProcessPage` 值。
 * @return 静态只读字符串；越界返回 "DSP"。
 */

const char *DSP_Demo_GetProcessTitle(uint8_t index);
/**
 * @brief 取得李萨如 XY 页标题。
 * @param index `DSP_LissajousPage` 值。
 * @return 静态只读字符串；越界返回 "LISSAJOUS"。
 */

const char *DSP_Demo_GetLissajousTitle(uint8_t index);

/**
 * @brief 把一个基础时域信号页面完整绘制到调用者提供的帧缓冲。
 * @param frame CPU 当前拥有、允许写入的 LCD 帧缓冲。
 * @param index `DSP_SignalPage`；越界自动退回 SINE，避免数组越界。
 * @param now_ms 当前毫秒时间，推荐传 `HAL_GetTick()`；决定 AM/FM/扫频/Jitter 等动画相位。
 *
 * @details 函数会自行画页面标题、网格、生成采样、重采样并用抗锯齿轨迹绘制；不会调用
 * LCD_TryPresentFrameBuffer()，也不会等待 SPI DMA。调用者负责帧缓冲所有权和提交。
 */

void DSP_Demo_RenderSignal(uint16_t *frame, uint8_t index, uint32_t now_ms);

/**
 * @brief 绘制一个 CMSIS-DSP 处理演示页面。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param index `DSP_ProcessPage`；越界退回 FIR 低通。
 * @param now_ms 当前毫秒时间，用于动态生成测试输入/动画。
 *
 * @details 页面可能执行 FIR、Biquad、RFFT、汉宁、Envelope、Autocorrelation、RMS/峰值等
 * float32 运算，然后直接把结果可视化。函数在主循环上下文同步完成 CPU 算法与绘图，但不阻塞
 * 等待 LCD DMA；若未来算法显著变重，应拆分计算或增加服务函数点，而不是搬到 ISR。
 */

void DSP_Demo_RenderProcess(uint16_t *frame, uint8_t index, uint32_t now_ms);

/**
 * @brief 绘制一个**动态** XY 李萨如页面。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param index `DSP_LissajousPage`；越界退回 1:1 阶段 Sweep。
 * @param now_ms 当前毫秒时间；推荐 `HAL_GetTick()`。
 *
 * @details 参数方程 `x=A*sin(a*t+delta), y=B*sin(b*t)`。每个 ratio 页面固定整数 `a:b`，
 * 不用频率漂移伪造动画；动态来自相位差缓慢调制、约 +/-5% 幅值呼吸和沿轨迹移动的高亮采样点。
 * 轨迹用约420个参数点与 AA 线连接并闭合，因此用户能直接观察频率比/相位变化对图形的影响。
 */

void DSP_Demo_RenderLissajous(uint16_t *frame, uint8_t index, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* DSP_DEMO_H：头文件保护结束。 */
