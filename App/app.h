#ifndef APP_H
#define APP_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file app.h
 * @brief 应用层入口接口。
 *
 * @details
 * 本文件只暴露应用层最小入口，不暴露 LCD/UART/SDRAM 的底层细节。
 * 工程采用“CubeMX 生成层 → BSP 驱动层 → 应用层业务层”的分层结构：
 *
 *   Core/        CubeMX 生成的时钟、GPIO、DMA、SPI、UART、FMC、DCMI、NVIC
 *      ↓
 *   BSP/         LCD、UART、摄像头、内存/缓存/SDRAM 等硬件抽象
 *      ↓
 *   应用层/         页面切换、命令解析、CMSIS-DSP、3D Cube、LVGL GUI 与 OV2640 实时预览等业务逻辑
 *
 * 这样做的目的，是让以后重新用 CubeMX 的“重新生成代码”功能时，不需要把业务逻辑
 * 塞回 spi.c/usart.c/fmc.c 等自动生成文件。
 *
 * @par 推荐启动顺序
 * CubeMX 生成的 main.c 当前会先完成 HAL、时钟、GPIO、DMA、DMA2D、SPI5、FMC、USART1
 * 初始化，然后在 USER CODE 区调用 App_Init()；主循环中持续调用 App_Run()。SPI5 的 80 Mbit/s
 * 与 DMA2D 启用都由权威 `.ioc` 负责，不在应用层层建立第二套硬件初始化。
 *
 * @code
 * // 伪代码，仅展示调用关系；实际调用位于 CubeMX USER CODE 区。
 * HAL_Init();
 * SystemClock_Config();
 * MX_GPIO_Init();
 * MX_DMA_Init();
 * MX_DMA2D_Init();
 * MX_SPI5_Init();
 * MX_FMC_Init();
 * MX_USART1_UART_Init();
 * MX_DCMI_Init();
 * App_Init();
 *
 * while (1) {
 *     App_Run();
 * }
 * @endcode
 *
 * @warning
 * App_Run() 是协作式超级循环服务函数，设计目标是“快速返回”。不要在里面
 * 加入长时间 HAL_Delay()、整帧 HAL_SPI_Transmit()、阻塞 UART 接收等操作，
 * 否则会同时拖慢 LCD_Service()、UART_Service() 和命令响应。
 */

/**
 * @section app_runtime_model 应用层运行模型：使用者通常只需要记住两件事
 *
 * 1. `App_Init()`：所有 CubeMX 外设初始化完成后调用一次；
 * 2. `App_Run()`：进入 while(1) 后尽可能频繁地调用，绝不能被长阻塞操作饿死。
 *
 * App_Run() 自己会协调 LCD_Service、BSP_UART_Service、OV2640_Service、页面绘制、双帧缓冲提交、UART 命令
 * 和自动轮播，因此普通业务不要绕过应用层直接在别处再建立第二套 LCD/UART 状态机。
 *
 * @par LVGL 生产环境快速上手
 * `App_Init()` 成功后，LVGL 通用生产环境优化已经由 `LVGL_Port_Init()` 自动生效。
 * **普通业务页面通常只需要 `#include "lvgl.h"`，不要 include `lvgl_benchmark.h`，也不要定义
 * `LVGL_PORT_INTERNAL_DIAGNOSTICS/LVGL_DEMO_INTERNAL_DIAGNOSTICS`。** 页面直接使用
 * `lv_obj_create/lv_label_create/lv_anim_start/...` 等标准 LVGL API 即可，不需要也不应该
 * 在业务代码里打开 `invbatch/gate/pipe/fastspi/sat15` 等历史实验开关。
 * 若页面声明大静态资源，再额外 `#include "bsp_memory.h"`，按意图使用
 * `LVGL_MEM_DRAW / LVGL_MEM_ASSET / LVGL_MEM_CAPACITY / LVGL_MEM_DMA_SHARED`，避免业务层手选 WT/WB/NC。
 *
 * @code
 * #include "lvgl.h"
 *
 * void MyPage_Create(void)
 * {
 *     lv_obj_t *screen = lv_obj_create(NULL);
 *     lv_obj_t *label = lv_label_create(screen);
 *     lv_label_set_text(label, "Hello");
 *     lv_screen_load(screen);
 * }
 * @endcode
 *
 * @par 如果要增加一个新页面
 * - 若只是业务显示，优先在应用层/dsp_demo 扩展，不改 Core；
 * - 绘图前必须尊重 LCD 帧缓冲所有权；
 * - 页面算法如果很重，先配置档 CPU 时间，必要时拆成协作式状态机；
 * - 页面切换/命令入口应更新枚举/数量/标题，不要散落 magic 页面号；
 * - 只有硬件配置真的变化时才改 `.ioc`。
 *
 * @par 如果要并入自己的主循环任务
 * @code
 * while (1) {
 *     App_Run();          // 先让 LCD/UART/DSP 运行时逻辑获得服务机会
 *     Sensor_Service();   // 也应非阻塞、快速返回
 *     Control_Service();
 * }
 * @endcode
 */

/**
 * @section app_extension_rule 扩展应用层时的规则
 * - 新功能优先放应用层/BSP，不把业务写进 CubeMX Core；
 * - 任何服务函数都应短小、可重复调用、无阻塞等待；
 * - 需要 DMA 的新模块先按 bsp_memory.h 选择内存区域，再设计所有权/缓存一致性交接；
 * - 页面数量通过枚举/数量推导，避免散落魔数；
 * - UART 命令只是控制面，不应在命令处理函数里执行长时间同步算法。
 */

/**
 * @section app_call_context 应用层入口的调用上下文与可重入性
 * `App_Init()` 和 `App_Run()` 都是 **线程模式 / 主循环接口**，不是中断回调。当前应用层内部会依次
 * 驱动 UART、摄像头、LCD、LVGL、DSP 等多个带静态状态的模块，因此两者都不是可重入：不要从 SysTick、
 * DMA 回调、EXTI 回调或第二个 RTOS 任务再次调用 `App_Run()`。ISR 只应把事件发布给各 BSP，
 * 再由主循环下一次 `App_Run()` 消费。
 *
 * 如果未来迁移到 RTOS，应把“唯一应用层所有者”放到一个固定任务中，而不是让多个任务同时调用这些
 * 接口；否则即使每个 HAL 外设各自有锁，应用层页状态、帧缓冲索引、摄像头帧所有权和
 * UART 命令 parser 仍可能发生跨模块竞态。
 */

/**
 * @brief 初始化完整应用运行层：UART BSP、CMSIS-DSP、ST7789、LVGL 9.5、OV2640/DCMI 和页面状态。
 *
 * @pre CubeMX 已完成 HAL/SystemClock/GPIO/DMA/SPI5/FMC/USART1/DCMI 初始化；特别是 FMC 必须已经可用，
 *      因为 LCD 帧缓冲和 UART 大缓冲位于外部 SDRAM。
 * @post 逻辑基线进入系统信息页/FMC 页面、自动轮播开启并打印 UART 帮助；当前默认 `APP_LCD_TEST_AUTORUN_ON_BOOT=1`，
 *       因此随后由 TFT 自检临时接管显示，先出现 `TFT SELF TEST / AUTO START ACTIVE`，完整测试结束后再恢复普通页面。
 *
 * @warning 正常启动只调用一次。重复调用会重新清应用层/UART/LCD 状态，不应作为运行时软复位方案。
 * @note 本函数可能包含 LCD_Init() 的启动阻塞延时；进入 App_Run() 后运行模型才是持续非阻塞。
 */

void App_Init(void);

/**
 * @brief 推进整个应用协作式超级循环一步；应在 `while(1)` 中持续高频调用。
 *
 * @details `App_Run()` 在重型页面绘制前后各调用一次统一运行时检查点：
 * `LCD_Service -> BSP_UART_Service -> OV2640_Service -> LVGL_Port_SetActive -> LVGL_Demo_Service ->
 * LVGL_Port_ServiceAfterLCD -> LVGL_Benchmark_Service`。这里使用移植层的内部 AfterLCD 入口，避免 public
 * `LVGL_Port_Service()` 再次推进 LCD；两次检查点之间执行 UART 命令解析和页面/双缓冲显示调度，
 * 第二次之后再推进摄像头/LCD 自检与性能统计。这样 IRQ/DMA 事件既能在绘图前及时消费，也能在 CPU 完成
 * 一帧重计算后立刻衔接下一 DMA 阶段；业务代码不要复制第三套服务顺序。
 *
 * @note 函数没有“固定周期”要求，动画使用 HAL_GetTick() 时间驱动，因此 FPS 变化不会改变动画速度。
 * @warning 不要在本函数内部或调用它之前加入长 HAL_Delay、阻塞 UART、整帧阻塞式 SPI；否则会降低
 *          LCD DMA 阶段衔接、UART 错误恢复和命令响应速度。
 */

void App_Run(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_H：应用层公开接口头文件保护结束。 */
