#ifndef LCD_H
#define LCD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file lcd.h
 * @brief ST7789 LCD 非阻塞双帧缓冲驱动公共接口与“如何使用”说明。
 *
 * @details
 * 如果第一次接手本工程，只看本头文件就应该能够正确完成“初始化 -> 取得可写帧 -> 绘图 ->
 * 非阻塞提交 -> 等待驱动释放 -> 继续画下一帧”的完整流程。调用者通常不需要阅读 lcd.c，
 * 更不需要直接操作 SPI5/DMA/GPIO 寄存器。
 *
 * ==========================================================================
 * 一、这个驱动解决什么问题
 * ==========================================================================
 * - 控制器：ST7789，当前默认 240x320 RGB565，也可编译期切换 240x240；
 * - 总线：SPI5 主设备 / TX-only / 8位 / 软件 NSS；
 * - CS：PH5 普通 GPIO，由驱动在“整个 CASET->RASET->RAMWR->像素”事务期间保持 LOW；
 * - 刷屏：SPI5 TX DMA，运行期不使用整帧 HAL_SPI_Transmit() 阻塞等待；
 * - 缓冲：两个完整帧缓冲，位于可缓存 SDRAM；
 * - 缓存：一帧被驱动接受时只写回一次，后续多个 DMA 分块不重复完整写回；
 * - IRQ：原生/诊断关闭快速链式时 HAL SPI 回调只发布 DONE/错误，由 LCD_Service() 推进；生产环境 LVGL 移植层自动启用已验证的 SPI-FAST EOT 有界续传。
 *
 * 因此应用层最重要的规则不是“会不会画线”，而是遵守帧缓冲所有权：
 * **谁拥有帧缓冲，谁才可以写它。**
 *
 * ==========================================================================
 * 二、使用前提与初始化顺序
 * ==========================================================================
 * LCD_Init() 依赖以下 CubeMX 外设已经初始化：
 *
 *   MX_GPIO_Init()      -> LCD_CS/LCD_DC/LCD_BL 等 GPIO 可用
 *   MX_DMA_Init()       -> SPI5 TX DMA/IRQ 可用
 *   MX_DMA2D_Init()     -> Chrom-ART 已启用；阶段-2 原生 LVGL 绘制 + 整屏线序桥接可用
 *   MX_SPI5_Init()      -> SPI5 句柄已初始化（80 Mbit/s 板级稳定合同）
 *   MX_FMC_Init()       -> 两个帧缓冲所在外部 SDRAM 已可访问
 *   LCD_Init()          -> 最后初始化 ST7789 控制器
 *
 * 工程当前由 App_Init() 调用 LCD_Init()，一般业务代码不需要再次初始化 LCD。
 * LCD_Init() 内部上电寄存器配置会使用少量阻塞式 SPI 和 HAL_Delay()，这只发生在启动阶段；
 * 当前板卡没有独立 LCD_RST GPIO，因此初始化第一条面板命令固定为 ST7789 SWRESET(0x01)，
 * 避免 MCU-only/warm 复位继承仍带电面板的旧 MADCTL/窗口/sleep 状态。
 * **运行期整帧刷新仍然是非阻塞 DMA。**
 *
 * @code
 * // 仅示意初始化依赖；正常工程由 CubeMX main.c + App_Init() 完成。
 * MX_GPIO_Init();
 * MX_DMA_Init();
 * MX_DMA2D_Init();
 * MX_SPI5_Init();
 * MX_FMC_Init();
 * LCD_Init();
 * if (!LCD_IsInitialized()) {
 *     // 可读取 LCD_GetLastError()/LCD_GetErrorCount() 记录启动故障。
 * }
 * @endcode
 *
 * ==========================================================================
 * 三、双帧缓冲所有权：必须先理解这一段
 * ==========================================================================
 * 两块帧缓冲都由 LCD_GetFrameBuffer(0/1) 返回，但“拿到指针”不等于“现在可以写”。
 * 推荐把每块缓冲区理解为下面四个阶段：
 *
 *   空闲    ：LCD_IsFrameBufferInUse(索引)==0，CPU 可以开始绘制；
 *   绘制中  ：CPU 正在修改，仍归 CPU；
 *   已准备  ：CPU 已画完但 LCD 目前忙，内容保持不变，等待重试提交；
 *   传输中  ：LCD_TryPresentFrameBuffer() 返回1，所有权转给 LCD/SPI DMA，CPU禁止再写；
 *             整帧完成或错误终止后，LCD_IsFrameBufferInUse(索引) 再次变0，回到空闲。
 *
 * 一个常见错误是：LCD 正忙时 LCD_TryPresentFrameBuffer() 返回0，随后每轮主循环又重新画一次
 * 已完成的帧缓冲。虽然通常不越界，但会白白浪费 CPU。推荐像应用层当前实现一样增加
 * 已准备标志：画一次、失败则原样保留、以后只重试提交。
 *
 * ==========================================================================
 * 四、推荐的“可直接复制”动画/实时页面写法
 * ==========================================================================
 * @code
 * uint8_t draw_index = 0U;
 * uint8_t prepared = 0U;
 *
 * LCD_Init();
 *
 * for (;;) {
 *     LCD_Service();  // 必须高频调用：消费 DMA DONE/错误并启动下一阶段。
 *
 *     // 只有当前绘制缓冲区不属于 DMA，且还没有准备好待提交帧时才重新绘制。
 *     if (!prepared && !LCD_IsFrameBufferInUse(draw_index)) {
 *         uint16_t *fb = LCD_GetFrameBuffer(draw_index);
 *         if (fb != NULL) {
 *             uint16_t black = LCD_RGB888To565(LCD_BLACK);
 *             uint16_t cyan  = LCD_RGB888To565(LCD_CYAN);
 *
 *             LCD_FrameClear(fb, black);
 *             LCD_FrameDrawText(fb, 6, 6, "HELLO", cyan, black, 0U);
 *             LCD_FrameDrawLineAA(fb, 10, 60, 220, 120, cyan);
 *             prepared = 1U;
 *         }
 *     }
 *
 *     // 提交失败通常只表示另一帧还在发送；不要改动 prepared 缓冲区，下一轮继续重试。
 *     if (prepared && LCD_TryPresentFrameBuffer(draw_index)) {
 *         prepared = 0U;
 *         draw_index ^= 1U;  // 下一帧改画另一块缓冲区。
 *     }
 *
 *     // 这里仍可运行 UART/DSP/其他短小非阻塞服务。
 * }
 * @endcode
 *
 * ==========================================================================
 * 五、静态页面只想显示一次怎么办
 * ==========================================================================
 * 静态页面也应遵守同样所有权，只是“画好并成功提交一次”后就不再生成新帧；仍要继续调用
 * LCD_Service()，直到 LCD_IsBusy()==0。不要用 HAL_Delay() 等待整帧发送。
 *
 * @code
 * uint8_t rendered = 0U;
 * uint8_t submitted = 0U;
 *
 * for (;;) {
 *     LCD_Service();
 *
 *     if (!rendered && !LCD_IsFrameBufferInUse(0U)) {
 *         uint16_t *fb = LCD_GetFrameBuffer(0U);
 *         if (fb != NULL) {
 *             LCD_FrameClear(fb, LCD_RGB888To565(LCD_BLACK));
 *             LCD_FrameDrawText(fb, 10, 10, "STATIC PAGE",
 *                               LCD_RGB888To565(LCD_WHITE),
 *                               LCD_RGB888To565(LCD_BLACK), 1U);
 *             rendered = 1U;
 *         }
 *     }
 *
 *     if (rendered && !submitted && LCD_TryPresentFrameBuffer(0U)) {
 *         submitted = 1U;
 *     }
 *
 *     Other_Service(); // 不专门 while 等 LCD；继续维持协作式超级循环。
 * }
 * @endcode
 *
 * ==========================================================================
 * 六、颜色、坐标与帧缓冲内部格式
 * ==========================================================================
 * 1) LCD_WHITE/LCD_RED/... 是 0xRRGGBB 的 RGB888 常量，传给绘图函数前必须调用
 *    LCD_RGB888To565()；也可以直接传合法的逻辑 RGB565，例如 0xF800=红、0x07E0=绿。
 * 2) 所有 LCD_Frame* 接口接收的 color565 都是**逻辑 RGB565**。
 * 3)帧缓冲内部为了 SPI5 8位直接 DMA，实际保存的是预先字节-交换后的线序。
 *    因此业务层**不要直接写帧[y*LCD_WIDTH+x]=color565**；请使用 LCD_FramePutPixel()/
 *    `LCD_FrameFillRect()`/`LCD_FrameDrawLine()`/`LCD_FrameDrawText()` 等接口，否则颜色高低字节可能颠倒。
 * 4) 逻辑坐标原点为左上角：(0,0)，X 向右，Y 向下；有效范围分别为
 *    [0,LCD_GetWidth()-1]、[0,LCD_GetHeight()-1]。绘图接口对越界部分会裁剪/忽略。
 *
 * ==========================================================================
 * 七、缓存与 DMA 所有权交接为什么调用者不用自己执行写回
 * ==========================================================================
 * 帧缓冲位于可缓存 SDRAM。CPU 画完后，最新像素可能只在 Cortex-M7 D-缓存中；
 * SPI DMA 直接读物理 SDRAM，看不到脏缓存行。LCD_TryPresentFrameBuffer() 接受帧后会
 * 调用 BSP_Memory_PrepareDmaTx() 对**整帧只写回一次**，再启动 DMA。因此：
 *
 * - 使用本驱动提交帧缓冲时，应用层不要重复完整-帧写回；
 * - 提交成功后禁止继续改这块缓冲区，否则会破坏“写回后内容稳定”的假设；
 * - 命令/窗口 DMA 小缓冲本身位于不可缓存 SDRAM，不需要每阶段做写回。
 *
 * ==========================================================================
 * 八、LCD_Service() 为什么必须高频调用
 * ==========================================================================
 * 一个完整帧不是单个 DMA，而是多阶段事务：
 *
 *   CASET cmd -> CASET 数据 -> RASET cmd -> RASET 数据 -> RAMWR cmd -> 像素分块(s)
 *
 * 默认路径中 DMA IRQ 只把“上一阶段完成”记成事件；如果主循环很久不调用 LCD_Service()，下一阶段就不会
 * 及时开始，SPI 总线会出现空档。生产环境 LVGL 移植层默认启用阶段-15 起验证的 SPI-FAST，在 HAL EOT 回调内有界续接下一 DMA 阶段，
 * 但错误/超时恢复仍依赖 LCD_Service()，所以主循环仍必须高频调用它。
 *
 * ==========================================================================
 * 九、错误与恢复
 * ==========================================================================
 * LCD_GetLastError() 给出最近错误类型，LCD_GetErrorCount() 是累计次数。
 * DMA/SPI 错误或阶段超时时驱动会终止当前事务、拉高 CS、释放帧缓冲，
 * 不在 ISR 里重新初始化 HAL；上层之后仍可尝试提交下一帧。若错误持续增长，应先检查
 * SPI/DMA/IRQ/供电/接线，而不是在回调中强行 HAL_SPI_Init()/HAL_DMA_Init()。
 *
 * ==========================================================================
 * 十、明确禁止的用法
 * ==========================================================================
 * - 不要在运行期反复切 SPI 8/16位；
 * - 不要反复切 DMA 字节/halfword；
 * - 不要使用硬件 NSS pulse 驱动 ST7789 CS；
 * - 不要在 HAL_SPI_TxCpltCallback() 中加入渲染、缓存、大复制、阻塞等待或 HAL re-初始化；阶段-15 仅允许既定阶段的有界 DMA 续接；
 * - 不要修改 LCD_IsFrameBufferInUse()==1 的帧缓冲；
 * - 不要把帧缓冲改成单缓冲，除非重新设计 CPU/DMA 所有权；
 * - 不要直接假设帧缓冲uint16_t 内存值就是逻辑 RGB565；
 * - 不要为了“等屏幕”在主循环阻塞等待 DMA 完成。
 */

/**
 * @section lcd_compile_time_contract 面板尺寸/方向属于“整工程编译期合同”
 * `LCD_PANEL_TYPE`、`LCD_WIDTH/LCD_HEIGHT`、帧缓冲大小、摄像头采集/裁剪/ROT90 策略以及应用层绘图边界
 * 是一条编译期依赖链。修改面板型号或方向宏后应 **`Rebuild All`**，不要只增量编译 lcd.c；否则某些翻译单元
 * 仍可能按旧尺寸计算数组长度或坐标范围。
 *
 * 当前方向由编译期 `LCD_DEFAULT_DIRECTION` 决定，不提供运行期 `LCD_SetDirection()`；修改方向后必须
 * `Rebuild All`，让逻辑宽高、帧缓冲、LVGL/摄像头映射一起重新推导。当前抗撕裂约束要求 RAMWR 的
 * 地址方向与面板刷新方向一致；新增方向枚举时必须同时审计 MX/MY 与 MH/ML，不能只为了
 * “画面看起来转正”改 MX/MY 而忽略扫描方向。
 */

/* ========================================================================== */
/*                          面板型号与逻辑尺寸                                 */
/* ========================================================================== */
#define LCD_PANEL_ST7789_240X240    0U  /**< 240x240 裁切面板。 */
#define LCD_PANEL_ST7789_240X320    1U  /**< 完整 240x320 ST7789 面板。 */

/**
 * @brief 编译期选择 ST7789 面板尺寸。
 *
 * @details 当前工程默认 240x320。切换 240x240 时**只允许改这一处 `LCD_PANEL_TYPE`**，
 * 然后执行 Keil `Rebuild All`。`LCD_WIDTH/LCD_HEIGHT/LCD_PIXELS`、LCD 双帧缓冲、
 * SPI DMA 字节数、LVGL resolution/绘制缓冲、DSP/Cube 绘图区以及 OV2640 采集/裁剪/ROT90
 * 会全部自动从该选择推导。业务层不要再手写 `240/320/115200/153600` 等尺寸常量。
 * ST7789 控制器无法可靠识别外接玻璃到底是 240x240 还是 240x320，因此“自动适配”是
 * **单一编译期开关 + 全工程自动推导**，不是上电后自动探测物理面板。
 *
 * @par 示例
 * @code
 * #define LCD_PANEL_TYPE LCD_PANEL_ST7789_240X320
 * @endcode
 *
 * @warning 不同厂家 ST7789 模组即使分辨率相同，GRAM 偏移/MADCTL 方向也可能不同；换屏后应
 *          真机核对旋转与边界，不能只改这个宏就默认所有面板机械偏移完全一致。
 */
#ifndef LCD_PANEL_TYPE
#define LCD_PANEL_TYPE              LCD_PANEL_ST7789_240X320
#endif

/** ST7789 内部 GRAM 的物理尺寸。240x240 面板只是对 240x320 GRAM 的窗口裁切。 */
#define LCD_CONTROLLER_GRAM_WIDTH   240U
#define LCD_CONTROLLER_GRAM_HEIGHT  320U

/*
 * 240x240 ST7789 模组通常只是 240x320 GRAM 的裁切窗口。下面这组默认偏移采用
 * 常见 240x240 旋转 table：0x00=(0,0)、0x60=(0,0)、0xC0=(0,80)、
 * 0xA0=(80,0)。如果某个具体模组的玻璃裁切位置不同，只覆盖这些偏移宏，
 * 不要改帧缓冲/LVGL/摄像头的尺寸代码。
 */
#ifndef LCD_240X240_OFFSET_H_X
#define LCD_240X240_OFFSET_H_X       0U
#endif
#ifndef LCD_240X240_OFFSET_H_Y
#define LCD_240X240_OFFSET_H_Y       0U
#endif
#ifndef LCD_240X240_OFFSET_H_FLIP_X
#define LCD_240X240_OFFSET_H_FLIP_X  80U
#endif
#ifndef LCD_240X240_OFFSET_H_FLIP_Y
#define LCD_240X240_OFFSET_H_FLIP_Y  0U
#endif
#ifndef LCD_240X240_OFFSET_V_X
#define LCD_240X240_OFFSET_V_X       0U
#endif
#ifndef LCD_240X240_OFFSET_V_Y
#define LCD_240X240_OFFSET_V_Y       0U
#endif
#ifndef LCD_240X240_OFFSET_V_FLIP_X
#define LCD_240X240_OFFSET_V_FLIP_X  0U
#endif
#ifndef LCD_240X240_OFFSET_V_FLIP_Y
#define LCD_240X240_OFFSET_V_FLIP_Y  80U
#endif

#if (LCD_PANEL_TYPE == LCD_PANEL_ST7789_240X240)
#define LCD_PANEL_WIDTH             240U
#define LCD_PANEL_HEIGHT            240U
#define LCD_PANEL_NAME              "ST7789 240x240"
#define LCD_OFFSET_H_X              LCD_240X240_OFFSET_H_X
#define LCD_OFFSET_H_Y              LCD_240X240_OFFSET_H_Y
#define LCD_OFFSET_H_FLIP_X         LCD_240X240_OFFSET_H_FLIP_X
#define LCD_OFFSET_H_FLIP_Y         LCD_240X240_OFFSET_H_FLIP_Y
#define LCD_OFFSET_V_X              LCD_240X240_OFFSET_V_X
#define LCD_OFFSET_V_Y              LCD_240X240_OFFSET_V_Y
#define LCD_OFFSET_V_FLIP_X         LCD_240X240_OFFSET_V_FLIP_X
#define LCD_OFFSET_V_FLIP_Y         LCD_240X240_OFFSET_V_FLIP_Y
#elif (LCD_PANEL_TYPE == LCD_PANEL_ST7789_240X320)
#define LCD_PANEL_WIDTH             240U
#define LCD_PANEL_HEIGHT            320U
#define LCD_PANEL_NAME              "ST7789 240x320"
#define LCD_OFFSET_H_X              0U
#define LCD_OFFSET_H_Y              0U
#define LCD_OFFSET_H_FLIP_X         0U
#define LCD_OFFSET_H_FLIP_Y         0U
#define LCD_OFFSET_V_X              0U
#define LCD_OFFSET_V_Y              0U
#define LCD_OFFSET_V_FLIP_X         0U
#define LCD_OFFSET_V_FLIP_Y         0U
#else
#error "Unsupported LCD_PANEL_TYPE."
#endif

/* 逻辑方向。H/H_Flip 会交换逻辑宽高；V/V_Flip 保持面板原始宽高。 */
#define Direction_H                 0U
#define Direction_H_Flip            1U
#define Direction_V                 2U
#define Direction_V_Flip            3U
#define LCD_DEFAULT_DIRECTION       Direction_V_Flip

#if (LCD_DEFAULT_DIRECTION != Direction_H) && \
    (LCD_DEFAULT_DIRECTION != Direction_H_Flip) && \
    (LCD_DEFAULT_DIRECTION != Direction_V) && \
    (LCD_DEFAULT_DIRECTION != Direction_V_Flip)
#error "Unsupported LCD_DEFAULT_DIRECTION."
#endif

/*
 * 编译期检查 ST7789 GRAM 窗口边界。MV=0(V/V_Flip) 时逻辑 X/Y 分别受 240/320
 * 物理容量约束；MV=1(H/H_Flip) 时行列交换，逻辑 X 可用 320、逻辑 Y 可用 240。
 * 这些检查只验证地址窗口是否越界，不替代具体模组的真机偏移校准。
 */
#if ((LCD_OFFSET_V_X + LCD_PANEL_WIDTH) > LCD_CONTROLLER_GRAM_WIDTH) || \
    ((LCD_OFFSET_V_Y + LCD_PANEL_HEIGHT) > LCD_CONTROLLER_GRAM_HEIGHT)
#error "ST7789 Direction_V window exceeds controller GRAM."
#endif
#if ((LCD_OFFSET_V_FLIP_X + LCD_PANEL_WIDTH) > LCD_CONTROLLER_GRAM_WIDTH) || \
    ((LCD_OFFSET_V_FLIP_Y + LCD_PANEL_HEIGHT) > LCD_CONTROLLER_GRAM_HEIGHT)
#error "ST7789 Direction_V_Flip window exceeds controller GRAM."
#endif
#if ((LCD_OFFSET_H_X + LCD_PANEL_HEIGHT) > LCD_CONTROLLER_GRAM_HEIGHT) || \
    ((LCD_OFFSET_H_Y + LCD_PANEL_WIDTH) > LCD_CONTROLLER_GRAM_WIDTH)
#error "ST7789 Direction_H window exceeds controller GRAM after MV swap."
#endif
#if ((LCD_OFFSET_H_FLIP_X + LCD_PANEL_HEIGHT) > LCD_CONTROLLER_GRAM_HEIGHT) || \
    ((LCD_OFFSET_H_FLIP_Y + LCD_PANEL_WIDTH) > LCD_CONTROLLER_GRAM_WIDTH)
#error "ST7789 Direction_H_Flip window exceeds controller GRAM after MV swap."
#endif

/**
 * @brief 让 ST7789 的 LCD 刷新扫描方向跟随 RAMWR 的帧-内存地址方向。
 * @details
 * MY/MX 控制 RAMWR 写入帧内存的行/列方向，ML/MH 控制面板从 GRAM 刷新到 TFT 的
 * 行/列扫描方向。默认开启后，驱动会令 ML=MY、MH=MX；这不改变最终图像方向，只避免在
 * 无 TE 同步的 SPI 视频场景里让“写指针”和“面板读指针”迎头运动，从而显著减轻高速画面撕裂。
 *
 * @warning 这只是无 TE 线硬件上的软件缓解，不等价于真正的 TE/VBlank 同步。若模组引出了
 *          ST7789 TE 引脚，严格零撕裂仍应使用 TE 边沿来同步 RAMWR。
 */
#ifndef LCD_REFRESH_FOLLOWS_RAMWR
#define LCD_REFRESH_FOLLOWS_RAMWR  1U
#endif

#if (LCD_DEFAULT_DIRECTION == Direction_H) || (LCD_DEFAULT_DIRECTION == Direction_H_Flip)
#define LCD_WIDTH                   LCD_PANEL_HEIGHT
#define LCD_HEIGHT                  LCD_PANEL_WIDTH
#else
#define LCD_WIDTH                   LCD_PANEL_WIDTH
#define LCD_HEIGHT                  LCD_PANEL_HEIGHT
#endif

/** RGB565 像素总数。帧缓冲字节数 = LCD_PIXELS * 2。 */
#define LCD_PIXELS                  ((uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT)

#if (LCD_PANEL_WIDTH > LCD_CONTROLLER_GRAM_WIDTH) || (LCD_PANEL_HEIGHT > LCD_CONTROLLER_GRAM_HEIGHT)
#error "Configured ST7789 panel dimensions exceed controller GRAM."
#endif

/* ========================================================================== */
/*                          RGB888 便捷颜色常量                                */
/* ========================================================================== */
/* 下列常量是 0xRRGGBB，不是 RGB565；传给绘图函数前用 LCD_RGB888To565() 转换。 */
#define LCD_WHITE       0xFFFFFFUL
#define LCD_BLACK       0x000000UL
#define LCD_BLUE        0x0000FFUL
#define LCD_GREEN       0x00FF00UL
#define LCD_RED         0xFF0000UL
#define LCD_CYAN        0x00FFFFUL
#define LCD_MAGENTA     0xFF00FFUL
#define LCD_YELLOW      0xFFFF00UL
#define LCD_GREY        0x2C2C2CUL

/** LCD 驱动最近一次错误类型。错误计数可通过 LCD_GetErrorCount() 获取。 */
typedef enum {
    LCD_ERROR_NONE = 0,                 /**< 无错误。 */
    LCD_ERROR_BAD_ARGUMENT,             /**< 参数/索引/指针非法。 */
    LCD_ERROR_DMA_UNREACHABLE_BUFFER,   /**< DMA 不能访问指定缓冲区。 */
    LCD_ERROR_DMA_START,                /**< HAL_SPI_Transmit_DMA 启动失败。 */
    LCD_ERROR_TIMEOUT,                  /**< SPI DMA/显示状态机等待超时。 */
    LCD_ERROR_SPI,                      /**< SPI HAL 报错。 */
    LCD_ERROR_DMA2D,                    /**< DMA2D RGB565->ST7789 线序桥接失败/超时。 */
    LCD_ERROR_SPI_CLOCK                 /**< 保留历史编号；阶段-17 起不由 BSP 运行时时钟自恢复路径设置。 */
} LCD_Error;

/*
 * ---------------------------------------------------------------------------
 * 维护者速查：什么时候调用哪个接口
 * ---------------------------------------------------------------------------
 * 1) 初始化阶段：LCD_Init()；
 * 2) 每轮超级循环：LCD_Service()，频率越高越能减少 DMA 阶段之间的空档；
 * 3) 绘图前：LCD_IsFrameBufferInUse(索引)==0；
 * 4) 绘图：只调用 LCD_Frame* 软件接口；
 * 5) 提交：LCD_TryPresentFrameBuffer(索引)，成功后不要再写该缓冲区；
 * 6) DMA 完成后驱动自动释放，应用层可再次取得所有权。
 *
 * 阶段-2 中 DMA2D 由显示链**分时共享**：LVGL 9.5 原生绘制单元在渲染阶段同步处理符合条件的
 * 填充/图像/混合，刷新提交阶段再由 `LCD_TryPresentRGB565FrameDma2D()` 写一块空闲 LCD 帧缓冲。
 * 两阶段都必须遵守各自的缓存/所有者合同；其它 DMA2D/MDMA 用例不得并发抢占这条显示链。
 */

/* ========================================================================== */
/*                             初始化与状态                                    */
/* ========================================================================== */
/**
 * @brief 初始化 ST7789 面板、清空两块帧缓冲，并建立 LCD 驱动初始状态。
 *
 * @details
 * 启动阶段会用阻塞式 SPI 发送 ST7789 寄存器配置、Sleep Out/Display On 等命令，并执行
 * 面板要求的毫秒级延时；成功后仅表示“面板已经初始化”，后续整帧刷新仍走非阻塞 DMA。
 * 两块帧缓冲会被显式清成黑色，第一帧真正完整发送成功后才打开背光，避免显示随机 GRAM。
 *
 * @pre MX_GPIO_Init()、MX_DMA_Init()、MX_DMA2D_Init()、MX_SPI5_Init()、MX_FMC_Init() 已完成。
 * @post 成功时 LCD_IsInitialized()==1；失败时保持0，可读取 LCD_GetLastError()。
 * @warning 正常只在启动阶段调用一次，不要把它当运行期错误恢复函数反复调用。
 */

void LCD_Init(void);
/**
 * @brief 查询 ST7789 上电初始化是否成功完成。
 * @return 1=LCD_Init() 已完成全部初始化命令；0=尚未初始化或初始化途中失败。
 * @note 它不代表 DMA 是否空闲；运行期忙状态请看 LCD_IsBusy()。
 */

uint8_t LCD_IsInitialized(void);
/**
 * @brief 返回当前逻辑坐标系宽度。
 * @return 可绘制 X 坐标数量；合法 X 为 0..宽度-1。
 * @note 逻辑宽高由 LCD_PANEL_TYPE + LCD_DEFAULT_DIRECTION 编译期决定，旋转方向可能交换宽高。
 */

uint16_t LCD_GetWidth(void);
/**
 * @brief 返回当前逻辑坐标系高度。
 * @return 可绘制 Y 坐标数量；合法 Y 为 0..高度-1。
 */

uint16_t LCD_GetHeight(void);
/**
 * @brief 把常见 0xRRGGBB 颜色压缩为绘图接口使用的逻辑 RGB565。
 * @param rgb888 低24位为 0xRRGGBB，例如 LCD_RED/LCD_WHITE。
 * @return 逻辑 RGB565；可直接传给所有 LCD_Frame* 绘图函数。
 *
 * @note 返回值不是帧缓冲的线序原始值。驱动绘图接口会在写入帧缓冲时
 *       自动处理 SPI8 所需字节交换；业务层不要再自行交换字节。
 * @par 示例
 * @code
 * uint16_t orange = LCD_RGB888To565(0xFF8000UL);
 * LCD_FrameFillRect(fb, 0, 0, 20, 20, orange);
 * @endcode
 */

uint16_t LCD_RGB888To565(uint32_t rgb888);

/* ========================================================================== */
/*                       双帧缓冲/ DMA 提交接口                         */
/* ========================================================================== */
/**
 * @brief 取得双帧缓冲中第 0/1 块的基地址。
 * @param index 只能为0或1。
 * @return 成功返回帧缓冲指针；非法索引返回 NULL，并记录 LCD_ERROR_BAD_ARGUMENT。
 *
 * @warning **取得指针不代表获得写权限。** 写之前必须确认 LCD_IsFrameBufferInUse(索引)==0；
 *          一旦 LCD_TryPresentFrameBuffer(索引) 返回1，这个指针仍然有效，但在驱动释放之前
 *          CPU 禁止再通过它修改任何像素。
 * @note 帧缓冲位于可缓存 SDRAM，并采用内部线序；推荐只通过 LCD_Frame* 接口写入。
 */

uint16_t *LCD_GetFrameBuffer(uint8_t index);

/**
 * @brief 尝试把一块已经绘制完成的帧缓冲非阻塞提交给 ST7789。
 * @param index 待提交帧缓冲索引，只能为0或1。
 * @return 1=本帧已经被驱动接受，所有权立即转给 LCD/SPI DMA；0=本次未接受。
 *
 * @details
 * 返回1时驱动会完成一次整帧 D-缓存写回、准备完整-屏幕 CASET/RASET 窗口、拉低 CS，
 * 并只启动第一个 DMA 阶段，然后立即返回。默认模式的后续阶段由 LCD_Service() 消费 DONE 后推进；
 * 阶段-15/17 SPI-FAST 模式允许 HAL EOT 回调仅做有界阶段推进 + 下一笔非阻塞 DMA 启动，
 * 错误/超时/统一恢复仍由 LCD_Service() 负责。
 *
 * 返回0常见原因：
 * - 另一帧仍在事务中，LCD 忙；
 * - LCD 尚未初始化；
 * - 索引非法；
 * - DMA 无法访问缓冲区或 DMA 启动失败（会记录错误）。
 *
 * @warning 返回1以后绝对不要再修改该缓冲区，直到 LCD_IsFrameBufferInUse(索引)==0。
 * @warning 返回0时，如果你已经画好该帧，推荐保持内容不变并在后续超级循环重试；不要
 *          为每次忙都重新绘制一遍复杂 DSP 页面。
 */

uint8_t LCD_TryPresentFrameBuffer(uint8_t index);

/**
 * @brief 非阻塞直出一整屏外部 RGB565 线序缓冲。
 * @param wire_pixels 高字节在低地址的 ST7789 线上字节序；摄像头 NC 缓冲区可直接传入。
 * @param bytes 必须等于 LCD_WIDTH*LCD_HEIGHT*2。
 * @return 1=驱动接受并取得该缓冲只读所有权；0=LCD忙/参数错误。
 * @warning 返回1后调用者必须保持缓冲内容不变，直到 LCD_IsBusy()==0。
 * @note 若 wire_pixels 恰好等于 LCD_GetFrameBuffer(0/1)，驱动会保留真实帧缓冲所有者，
 *       因而 LCD_IsFrameBufferInUse(索引) 在 DMA 期间仍必须返回1；任何只与内部双缓冲区
 *       部分重叠而非精确等于某一整帧基址的范围都会被拒绝。
 * @note 与 LCD_TryPresentFrameBuffer() 相比，本接口不要求先复制到内部可缓存帧缓冲，
 *       适合 DCMI/网络等已经产生完整线序帧的零拷贝数据源。
 * @pre 当前阶段-17 `.ioc` 为 DMA MSIZE=WORD + MBURST=INC4，因此外部整帧源首地址必须至少
 *      16-字节对齐；项目摄像头/SDRAM 区域默认 32-字节对齐，已满足。驱动会运行时拒绝不满足者。
 */
uint8_t LCD_TryPresentWireRGB565Frame(const void *wire_pixels, uint32_t bytes);

/**
 * @brief 用 DMA2D 把一整屏标准 RGB565 转成 ST7789 线序并立即交给 SPI5 DMA。
 * @param rgb565_pixels 标准逻辑 RGB565 像素；在 Cortex-M7 小端内存中无需预先交换高低字节。
 * @param bytes 必须严格等于 `LCD_WIDTH*LCD_HEIGHT*2`。
 * @return 1=DMA2D 全屏转换成功且 LCD 已接受转换后的内部帧缓冲；0=忙/退避/参数或 DMA2D 错误。
 *
 * @details
 * 阶段-2 仍保留这个函数作为 `LVGL -> LCD` 的最终线序桥接：DMA2D 以 M2M_PFC 模式读取标准 RGB565，
 * 利用 H743 输出字节交换将每个 16-位像素变成 ST7789 高字节先发的内存线序，目标直接复用
 * LCD BSP 现有的可缓存-SDRAM 双帧缓冲，随后仍由 `LCD_TryPresentFrameBuffer()` 启动 80 Mbit/s
 * SPI5 DMA。不会新增第三块帧缓冲，也不会占用 DTCM/AXI SRAM。
 *
 * @pre CubeMX 生成的 `MX_DMA2D_Init()` 已执行；DMA2D 采用“LVGL 渲染 / LCD 刷新提交”阶段互斥共享，
 *      调用本接口时 LVGL 原生绘制必须已同步完成，DMA2D 启动必须为0。
 * @pre `rgb565_pixels` 必须是完整 32-字节缓存-行对齐的独占整帧范围；LVGL 移植层的整屏
 *      SDRAM 绘制缓冲区已满足该条件。
 * @warning 该接口会覆盖一块 LCD 内建帧缓冲，因此不要与手工 `LCD_GetFrameBuffer()` 绘图并发使用；
 *          项目页面调度本身保证 LVGL 与其它 LCD 页面互斥。
 * @note 返回1后，调用者的 **源 RGB565 缓冲区已经可以立即重用**；SPI5 DMA 只读取 DMA2D 生成的
 *       LCD 内部帧缓冲。这一点允许 LVGL 下一帧 CPU 渲染与当前帧 SPI 传输重叠。
 */
uint8_t LCD_TryPresentRGB565FrameDma2D(const void *rgb565_pixels, uint32_t bytes);

/**
 * @brief 阶段-14：当 SPI5 正在发送一块内部线序帧缓冲时，允许 DMA2D 同时把下一帧转换到另一块空闲帧缓冲。
 * @param rgb565_pixels 标准 RGB565 源整帧首地址；必须满足与 `LCD_TryPresentRGB565FrameDma2D()` 相同的对齐/缓存所有权合同。
 * @param bytes 源整帧字节数，必须严格等于 `LCD_WIDTH * LCD_HEIGHT * 2`。
 * @return 返回 1 表示源图像已经完整转换进内部帧缓冲，源缓冲可立即释放；转换后的帧要么已立即启动，
 *         要么已经排在当前 SPI 事务之后。返回 0 表示单深度队列已满、当前策略拒绝接收或发生错误。
 * @note 队列深度严格为 1，因为 LCD BSP 总共只拥有两块整屏内部帧缓冲：一块最多在发送，另一块最多在等待。
 */
uint8_t LCD_TryQueueRGB565FrameDma2D(const void *rgb565_pixels, uint32_t bytes);

/** @return 已排队线序帧在前一帧完成后成功接力启动的累计次数。 */
uint32_t LCD_GetWirePipelineQueuedStartCount(void);
/** @return 生产者尝试排队下一帧时发现单深度队列已满的累计次数。 */
uint32_t LCD_GetWirePipelineQueueFullCount(void);
/** @return 线序流水线因错误/所有权异常而丢弃已准备帧的累计次数。 */
uint32_t LCD_GetWirePipelineDropCount(void);
/** @return 1=当前存在一块已转换完成、等待前一帧退休后启动的线序帧缓冲；0=队列空。 */
uint8_t LCD_IsWirePipelineQueued(void);

/**
 * @def LCD_INTERNAL_DIAGNOSTICS
 * @brief 仅供 LCD 实现、LVGL 移植层、基准测试与应用层状态诊断使用。
 * @details 普通 LCD/LVGL 集成不要定义；这样 IDE 不会把历史 SPI-FAST 调优设置接口当成需要手工配置的正常 API。
 */
#if defined(LCD_INTERNAL_DIAGNOSTICS)

/** 阶段-15/17 SPI 分阶段链式续传诊断接口；生产环境 LVGL 由移植层自动拥有该策略。 */
typedef struct {
    uint8_t enabled; /**< 1=对应功能/优化当前启用；0=关闭。 */
    uint8_t active; /**< 1=该状态机/任务当前正在运行；0=空闲。 */
    uint16_t reserved; /**< 保留字节/字，用于结构体对齐和后续兼容；当前必须视为无业务语义。 */
    uint32_t phase_chains; /**< SPI EOT IRQ 在同一次中断中直接接续下一阶段的累计次数。 */
    uint32_t frames_completed; /**< FAST 路径完整发送并退休的帧数。 */
    uint32_t queued_handoffs; /**< 最终 EOT IRQ 直接把已排队帧缓冲接力为活动帧缓冲的次数。 */
    uint32_t errors; /**< FAST 路径观察到的 SPI/DMA/状态机错误次数。 */
    uint64_t frame_cycles_total; /**< 所有 FAST SPI 帧事务的累计 DWT 周期。 */
    uint32_t frame_cycles_max; /**< 单帧 FAST SPI 事务的最大 DWT 周期。 */
    uint64_t command_cycles_total; /**< 所有命令阶段的累计 DWT 周期。 */
    uint64_t pixel_cycles_total; /**< 所有像素阶段的累计 DWT 周期。 */
    uint32_t command_phases_completed; /**< 已完成的 CASET/RASET/RAMWR 等命令阶段数量。 */
    uint32_t pixel_chunks_completed; /**< 已完成的像素 DMA 数据块数量。 */
} LCD_FastSpiStats;

/**
 * @brief 启用或关闭阶段-15 的有界 SPI 完成中断阶段链；切换时不会重新初始化 SPI 或 DMA。
 * @param enabled 非 0=开启受限 EOT 中断续传；0=恢复由主循环服务推进每个 SPI 阶段。
 * @note 普通 LVGL 集成不要调用；`LVGL_Port_Init()` 已把该策略作为生产环境默认值统一拥有。
 *       本设置接口仅保留给历史基准测试 A/B 与底层诊断。
 */
void LCD_SetFastSpiChainEnabled(uint8_t enabled);
/** @return 1=受限 SPI EOT 中断续传当前开启；0=关闭。 */
uint8_t LCD_IsFastSpiChainEnabled(void);
/** @param out_stats 输出 FAST SPI 统计快照；为 NULL 时安全返回。 */
void LCD_GetFastSpiStats(LCD_FastSpiStats *out_stats);
/**
 * @brief 清零 FAST SPI 当前统计窗口的帧/阶段周期计数，不改变 SPI/DMA 配置或链式续传开关。
 * @note 仅供内部基准测试建立新的测量基线；普通业务页面不需要调用。
 */
void LCD_ResetFastSpiWindowStats(void);

#endif /* LCD_INTERNAL_DIAGNOSTICS：内部诊断接口结束。 */

/** 阶段-17: SPI45 + SPI/DMA 供数真实遥测。只读运行期 RCC/HAL/寄存器，不在 BSP 重配 CubeMX 硬件。 */
typedef struct {
    uint32_t kernel_hz;              /**< HAL_RCCEx_GetPeriphCLKFreq(RCC_PERIPHCLK_SPI45) 的实际内核。 */
    uint32_t baud_hz;                /**< SPI5 内核时钟除以 `hspi5.Init.BaudRatePrescaler` 后得到的实际 SCK 频率。 */
    uint32_t spi_fifo_threshold_data;/**< SPI CFG1.FTHLV 解码后的 packet 数据数。 */
    uint32_t dma_mem_data_bytes;     /**< SPI5 TX DMA 内存端访问宽度，单位为字节；合法值为 1、2 或 4。 */
    uint32_t dma_periph_data_bytes;  /**< SPI5 TX DMA 对 SPI TXDR 的访问宽度：1/2/4 字节。 */
    uint32_t dma_packing_factor;     /**< 每次 TXDR DMA 访问打包的 8-位 SPI 帧数；PSIZE=WORD 时为4。 */
    uint32_t dma_fifo_enabled;       /**< DMA1 Stream2 FIFO 模式实际初始化值是否开启。 */
    uint32_t dma_fifo_threshold;     /**< HAL DMA FIFO 阈值原始枚举值。 */
    uint32_t dma_mem_burst;          /**< 内存突发长度：1/4/8/16。 */
    uint32_t dma_periph_burst;       /**< peripheral 突发长度：1/4/8/16。 */
    uint32_t hal_error_count;        /**< SPI5 HAL 错误回调累计次数。 */
    uint32_t hal_error_last;         /**< 最近一次 hspi5.ErrorCode 原始位图。 */
    uint32_t dma_error_count;        /**< SPI5 TX DMA 在 HAL SPI 错误回调中观察到非零 DMA ErrorCode 的次数。 */
    uint32_t dma_error_last;         /**< 最近一次 SPI5 TX DMA ErrorCode 原始位图，用于区分 FE/TE/DME 等。 */
} LCD_SpiBusStats;

/** 读取阶段-17 SPI5 真实总线/供数统计；可在基准测试前后做窗口差值。 */
/** @param out_stats 输出 SPI5 时钟、FIFO、DMA 宽度/突发与错误遥测快照；为 NULL 时安全返回。 */
void LCD_GetSpiBusStats(LCD_SpiBusStats *out_stats);
/**
 * @brief 查询是否存在一个完整 LCD 事务正在进行。
 * @return 1=从 CS LOW 到最终像素完成之间仍有事务；0=没有活动事务。
 * @note 0 只表示“不忙”；若 LCD 尚未初始化，LCD_TryPresentFrameBuffer() 仍会拒绝提交。
 * @note 这里的“忙”覆盖所有 CASET/RASET/RAMWR/像素阶段，不只是某一个 DMA 分块。
 */

uint8_t LCD_IsBusy(void);

/**
 * @brief 查询当前活动事务是否已经进入像素数据阶段。
 * @return 1=SPI5 DMA 正在发送帧缓冲像素分块；0=空闲或仍处于 CASET/RASET/RAMWR短命令阶段。
 * @details 应用层可用它避免在短命令阶段尚未推进完时立刻开始重型 DSP 绘图：先让超级循环
 *          快速多转几轮把事务推进到像素，再让 CPU 绘下一帧，可提高 CPU绘图与SPI像素DMA的重叠度。
 * @warning 这是调度提示，不是帧缓冲所有权接口；能否写某个缓冲区仍以
 *          LCD_IsFrameBufferInUse(索引) 为准。
 */
uint8_t LCD_IsPixelTransferActive(void);
/**
 * @brief 判断指定帧缓冲当前是否被 LCD 事务持有。
 * @param index 0或1；非法索引返回0。
 * @return 1=CPU 暂时禁止写；0=该缓冲区未被 DMA 事务占用。
 *
 * @note 这是应用层决定“能不能开始画这一块”的首要所有权检查。它只表示 LCD 驱动是否持有，
 *       如果应用自己还有已准备状态，也要避免在等待提交期间无意义重画。
 */

uint8_t LCD_IsFrameBufferInUse(uint8_t index);
/**
 * @brief 在主循环中消费 SPI DMA DONE/错误，并推进 LCD 多阶段非阻塞状态机。
 *
 * @details
 * 原生/诊断关闭快速链式时 HAL SPI/DMA 回调只发布 DONE/错误，本函数负责推进下一阶段。阶段-15/17 SPI-FAST 是
 * 生产环境默认启用的受限例外：HAL EOT 已收尾且 SPI 句柄就绪后，回调可有界推进阶段并启动下一笔非阻塞 DMA；
 * 本函数仍负责：
 * - 消费默认路径的 DONE/所有路径的错误；
 * - 默认路径的 CASET/RASET/RAMWR/像素阶段跳转；
 * - 默认路径启动下一段 DMA；
 * - 检查单阶段超时；
 * - 整帧完成后释放帧缓冲、CS，并累计已显示帧；
 * - 第一帧成功后打开背光。
 *
 * @note 空闲时函数会很快返回，建议每轮超级循环调用一次，甚至放在耗时业务之前。
 * @note 纯 LCD+LVGL 独立使用在 R6 起只调用 `LVGL_Port_Service()`；该公开入口会内部调用本函数，
 *       因此 LVGL 集成不要再额外重复 `LCD_Service()`。直接使用 LCD 帧缓冲的非 LVGL 渲染器
 *       仍必须按本 BSP 合同显式调用本函数。
 * @warning 即使 SPI-FAST 能在 EOT 回调连续发完整帧，也不能让 LCD 状态机失去协作式服务；
 *          错误/超时恢复、默认模式和其它协作式所有者仍依赖本函数被持续推进。
 */

void LCD_Service(void);

/* ========================================================================== */
/*                              软件绘图接口                                   */
/* ========================================================================== */
/**
 * @brief 用一种逻辑 RGB565 颜色填满整个帧缓冲。
 * @param frame 必须是 CPU 当前拥有的帧缓冲；NULL 时直接返回。
 * @param color565 逻辑 RGB565，例如 LCD_RGB888To565(LCD_BLACK)。
 * @note 这是纯 CPU 内存操作，不会自动提交、不启动 DMA；调用后仍需 LCD_TryPresentFrameBuffer()。
 * @warning 不要对 LCD_IsFrameBufferInUse()==1 的帧调用。
 */

void LCD_FrameClear(uint16_t *frame, uint16_t color565);
/**
 * @brief 在逻辑坐标 (x,y) 写一个像素。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param x 横坐标，向右增加。
 * @param y 纵坐标，向下增加。
 * @param color565 逻辑 RGB565。
 * @details 越界坐标会被安全忽略；内部自动转换为 SPI 线序。
 */

void LCD_FramePutPixel(uint16_t *frame, int32_t x, int32_t y, uint16_t color565);
/**
 * @brief 将一个逻辑 RGB565 前景色按透明度混合到已有帧缓冲像素。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param x 逻辑横坐标；越界安全忽略。
 * @param y 逻辑纵坐标；越界安全忽略。
 * @param color565 前景逻辑 RGB565。
 * @param alpha 0=完全保留背景；255=完全覆盖；中间值按 R5/G6/B5 整数混合。
 *
 * @details 帧缓冲内部是线序，本函数会“读出 -> 还原逻辑 RGB565 -> 混合 -> 重新交换写回”。
 * 主要用于 AA 曲线/半透明高亮。大量全屏透明度混合比普通写像素更耗 CPU，不适合无目的滥用。
 */

void LCD_FrameBlendPixel(uint16_t *frame, int32_t x, int32_t y,
                         uint16_t color565, uint8_t alpha);
/**
 * @brief 填充一个矩形区域。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param x 左上角横坐标。
 * @param y 左上角纵坐标。
 * @param width 矩形宽度；<=0 时不绘制。
 * @param height 矩形高度；<=0 时不绘制。
 * @param color565 逻辑 RGB565。
 * @details 矩形可部分位于屏外，实现会裁剪到当前逻辑宽高，适合做背景块、图例、进度条。
 */

void LCD_FrameFillRect(uint16_t *frame, int32_t x, int32_t y,
                       int32_t width, int32_t height, uint16_t color565);

/**
 * @brief 把“已经是 SPI 线序的 RGB565”图像块拷入 CPU-owned 帧缓冲。
 * @param frame 目标 LCD 帧缓冲；必须当前不在 DMA 使用中。
 * @param dst_x 目标图像块左上角 X 坐标，单位为逻辑像素；允许为负值，函数会在复制前裁剪。
 * @param dst_y 目标图像块左上角 Y 坐标，单位为逻辑像素；允许为负值，函数会在复制前裁剪。
 * @param wire_pixels 源像素首地址。每个像素在内存中的两个字节必须已经按 ST7789 SPI
 *        发送顺序排列（高字节在前）。OV2640 DCMI RGB565 原始帧正好属于此类数据。
 * @param src_width 源图像有效宽度，单位为像素；与 src_stride_pixels 一起决定每行源地址步进。
 * @param src_height 源图像有效高度，单位为像素；复制过程最多读取这么多源行。
 * @param src_stride_pixels 相邻两行起点之间的像素数；紧密图像传 src_width。
 *
 * @details 该接口 **不会进行 RGB565 字节交换 / 颜色转换**，仅做线序字节的安全拷贝。
 *          源/目标都 4-字节对齐时使用 alias-safe 的定长 pair 复制；不能同时对齐时保持 16-位
 *          访问，避免对 FMC SDRAM 产生非对齐宽访问，也不通过 `uint32_t *` 强转 `uint16_t *`。
 *          它是摄像头/图片解码器与当前“预交换帧缓冲”之间的桥梁，不启动 SPI DMA，拷完后
 *          仍需 LCD_TryPresentFrameBuffer()。
 *
 * @warning `wire_pixels` 必须至少 2-字节对齐；摄像头 DMA 缓冲区当前为 32-字节对齐。奇地址会安全返回。
 * @warning 源图像实际覆盖区间不得与目标整屏帧缓冲重叠；该接口不支持原地位块搬运，检测到重叠会直接返回。
 * @warning 普通逻辑 RGB565 数组不能直接传入；普通颜色/图元请继续使用 LCD_Frame* 绘图接口。
 */
void LCD_FrameBlitWireRGB565(uint16_t *frame, int32_t dst_x, int32_t dst_y,
                             const void *wire_pixels, uint16_t src_width, uint16_t src_height,
                             uint16_t src_stride_pixels);
/**
 * @brief 把一帧线序 RGB565 顺时针旋转90度写入整个逻辑帧缓冲。
 * @param frame 目标 LCD 帧缓冲。
 * @param wire_pixels 摄像头/DCMI 线序 RGB565 源。
 * @param src_width 源宽度。
 * @param src_height 源高度。
 * @param src_stride_pixels 源每行像素跨度。
 *
 * @details 仅当 `src_height==LCD_WIDTH && src_width==LCD_HEIGHT` 时执行。内部使用 8x8 分块式
 *          transpose：先顺序读取摄像头 NC SDRAM 小块，再按连续短行写可缓存 LCD 帧缓冲，
 *          避免朴素逐像素旋转同时产生源/目标双向大跨度访问。颜色值保持线序，不做字节交换。
 * @warning `wire_pixels` 必须至少 2-字节对齐；奇地址输入会直接返回。
 * @warning 源图像内存不得与目标 `frame` 的整帧范围重叠；本接口不是原地 rotate，重叠输入会被拒绝。
 */
void LCD_FrameBlitWireRGB565Rotate90CW(uint16_t *frame, const void *wire_pixels,
                                       uint16_t src_width, uint16_t src_height,
                                       uint16_t src_stride_pixels);

/**
 * @brief 绘制普通 1-像素整数线段。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param x0 起点横坐标。
 * @param y0 起点纵坐标。
 * @param x1 终点横坐标。
 * @param y1 终点纵坐标。
 * @param color565 逻辑 RGB565。
 *
 * @details 使用整数 Bresenham 类算法，适合网格、坐标轴、矩形边框等无需抗锯齿的图元；
 * 部分越界线段不会越界写帧缓冲。需要平滑信号轨迹时优先 LCD_FrameDrawLineAA()。
 */

void LCD_FrameDrawLine(uint16_t *frame, int32_t x0, int32_t y0,
                       int32_t x1, int32_t y1, uint16_t color565);
/**
 * @brief 绘制带 RGB565 透明度 coverage 的抗锯齿线段。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param x0 起点横坐标。
 * @param y0 起点纵坐标。
 * @param x1 终点横坐标。
 * @param y1 终点纵坐标。
 * @param color565 逻辑 RGB565。
 *
 * @details 使用 16.16 定点沿主轴插值，把覆盖率分配给相邻两个像素，再调用
 * LCD_FrameBlendPixel() 混合。适合 Sine/FM/扫频/频谱曲线/李萨如 XY 等连续轨迹。
 *
 * @note 它明显比 LCD_FrameDrawLine() 更耗 CPU；网格和水平/垂直装饰线仍建议用普通线。
 * @note 允许端点部分落在屏外，最终像素写入有边界保护；极端坐标超出 int16 范围时直接忽略。
 */

void LCD_FrameDrawLineAA(uint16_t *frame, int32_t x0, int32_t y0,
                         int32_t x1, int32_t y1, uint16_t color565);
/**
 * @brief 用内置 6x12 ASCII 字库绘制字符串。
 * @param frame CPU 当前拥有的帧缓冲。
 * @param x 第一个字符左上角横坐标。
 * @param y 第一个字符左上角纵坐标。
 * @param text 以 '\\0' 结尾的字符串；NULL 时不绘制。
 * @param foreground565 字形颜色，逻辑 RGB565。
 * @param background565 背景颜色，仅不透明!=0 时使用。
 * @param opaque 0=透明背景，只写字形像素；非0=同时覆盖每个字符的背景像素。
 *
 * @details 字符单元宽6、高12；支持 ASCII 0x20..0x7E，其他字节显示为 '?'。当需要覆盖旧数值
 * 文本时用不透明=1；在已经清屏的静态标题上可用不透明=0 减少写入。
 */

void LCD_FrameDrawText(uint16_t *frame, int32_t x, int32_t y,
                       const char *text, uint16_t foreground565,
                       uint16_t background565, uint8_t opaque);

/* ========================================================================== */
/*                               诊断接口                                      */
/* ========================================================================== */
/**
 * @brief 返回最近一次 LCD 驱动错误。
 * @return LCD_Error；读取不会清零，初始为 LCD_ERROR_NONE。
 * @note 若只看“最近错误”无法判断是否持续发生，请同时记录 LCD_GetErrorCount() 的变化。
 */

LCD_Error LCD_GetLastError(void);
/**
 * @brief 返回从 LCD_Init() 起累计的驱动错误次数。
 * @return 32位计数，允许自然回绕；适合状态/长期运行诊断。
 */

uint32_t LCD_GetErrorCount(void);
/**
 * @brief 返回已经完整发送到 ST7789 的成功帧数。
 * @return 只有从 CASET 到最后像素分块全部完成的帧才计数；中途中止/超时不计数。
 * @note 可用它估算实际呈现帧率，也可判断 DMA 状态机是否持续前进。
 */

uint32_t LCD_GetPresentedFrameCount(void);

#ifdef __cplusplus
}
#endif

#endif /* LCD_H：头文件保护结束。 */
