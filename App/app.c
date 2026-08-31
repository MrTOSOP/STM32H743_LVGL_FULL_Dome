/**
 * @file app.c
 * @brief 应用层页面调度、CMSIS-DSP/信号展示、UART 命令和协作式主循环实现。
 *
 * @details
 * 这版只扩展应用层/LCD 软件绘图层，不改变已经稳定的 FMC140、MPU、SPI5 DMA、USART1 DMA
 * 或 IRQ 关系。页面分成七组：系统信息、基础信号、DSP处理、李萨如XY、三维立方体、LVGL GUI、OV2640摄像头。
 *
 * 动画使用 HAL_GetTick() 的绝对时间作为相位来源，不使用“每成功一帧阶段++”。因此当
 * SPI DMA、CPU 绘图或页面复杂度让 FPS 变化时，动画速度仍保持一致；双帧缓冲只决定
 * 当前平台实际能够完成的最高帧率，不会反过来改变动画的物理速度，也不人为锁定 25/30 FPS。
 */

/**
 * @section app_c_reading_guide 维护者阅读 app.c 的推荐顺序
 * 先看 `s_draw_index + s_prepared`：它们共同描述应用层对双帧缓冲的 CPU 侧所有权；再看
 * `app_display_service()` 如何执行“准备一帧 -> 尝试提交 -> 提交成功后切换绘制缓冲”。页面选择、
 * 自动轮播和 UART 命令都只控制这条显示流水线，不应绕开 LCD_TryPresentFrameBuffer() 直接操作 SPI/DMA。
 */

/**
 * @section app_runtime_model 应用层运行模型与维护要点
 *
 * 1. 本文件本身不拥有任何外设寄存器。所有 SPI/UART/FMC/DMA 操作都必须经过 BSP；
 *    这样可以把 CubeMX 生成层和业务层长期隔离。
 *
 * 2. 页面渲染采用“准备帧 -> 尝试提交 -> 提交成功后切换缓冲”的两阶段所有权模型：
 *      - s_prepared=0：当前绘制缓冲仍归 CPU 所有，可以重新绘制；
 *      - s_prepared=1：当前绘制缓冲已经完成渲染但尚未被 LCD 接受，此时禁止覆盖；
 *      - LCD_TryPresentFrameBuffer() 返回 1 后，缓冲所有权交给 LCD 驱动，再切换 s_draw_index。
 *    这个顺序是双帧缓冲避免“CPU 改写正在提交帧”的关键，不要改成“画完立即切换索引”。
 *
 * 3. 系统信息页是静态页，为避免毫无意义地反复刷新，使用
 *    s_static_page_sent/s_static_page_inflight 记录“一帧只发一次”的生命周期；信号/DSP/XY/三维立方体
 *    页面是动画页，会在 DMA 允许的情况下持续生成下一帧。
 *
 * 4. 自动轮播与动画均由 HAL_GetTick() 的时间差驱动。uint32_t 无符号减法天然处理 Tick
 *    回绕，因此不要为了“防溢出”改成带符号绝对时间比较。
 *
 * 5. App_Run() 必须保持协作式、非阻塞。以后增加 DSP、按键、采样或协议功能时，
 *    推荐新增 xxx_Service() 并让它每次只推进一步，不要在这里等待 DMA、等待串口或长延时。
 *
 * @par 新增页面的推荐步骤
 * @code
 * // 1) 信号/DSP/XY页面：在 dsp_demo.h 增加枚举，并在 dsp_demo.c 增加标题和渲染器；
 * // 2) 独立页面：像 cube_demo.c 一样提供独立渲染接口，并在本文件页面枚举中分配页号；
 * // 3) APP_PAGE_COUNT 必须始终以最后一个页面符号推导，禁止手填魔数；
 * // 4) 页面切换、page N、自动轮播统一通过 app_select_page()/页面描述逻辑接入。
 * @endcode
 */

#define LVGL_DEMO_INTERNAL_DIAGNOSTICS 1
#define LVGL_PORT_INTERNAL_DIAGNOSTICS 1
#include "app.h"

#include "bsp_memory.h"
#include "board_assets.h"
#include "app_assets.h"
#include "app_fonts.h"
#include "cube_demo.h"
#include "bsp_uart.h"
#include "dsp_demo.h"
#include "dcmi_ov2640.h"
#include "fault_diag.h"
#define LCD_INTERNAL_DIAGNOSTICS 1
#include "lcd.h"
#undef LCD_INTERNAL_DIAGNOSTICS
#include "lvgl_port.h"
#include "app_lvgl.h"
#include "app_lvgl_internal.h"
#include "lvgl_demo.h"
#include "lvgl_benchmark.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    APP_PAGE_INFO = 0,
    APP_PAGE_SIGNAL_FIRST = 1,
    APP_PAGE_DSP_FIRST = APP_PAGE_SIGNAL_FIRST + DSP_SIGNAL_COUNT,
    APP_PAGE_XY_FIRST = APP_PAGE_DSP_FIRST + DSP_PROCESS_COUNT,
    APP_PAGE_CUBE = APP_PAGE_XY_FIRST + DSP_LISSAJOUS_COUNT,
    APP_PAGE_LVGL = APP_PAGE_CUBE + 1U,
    APP_PAGE_CAMERA = APP_PAGE_LVGL + 1U,
    APP_PAGE_COUNT = APP_PAGE_CAMERA + 1U
};

#define APP_INFO_PAGE_MS            4000U
#define APP_DEMO_PAGE_MS            3000U
#define APP_COMMAND_BUFFER_SIZE     96U
#define APP_CAMERA_PAGE_MS          5000U

/* 长稳守护：IWDG 名义超时约 8 秒；运行期只检查固定 red-zone，不周期遍历 TLSF 链表。 */
#define APP_RUNTIME_GUARD_POOL_CHECK_MS 1000U
#define APP_RUNTIME_GUARD_FAIL_STACK    (1UL << 0)
#define APP_RUNTIME_GUARD_FAIL_LVGL_HEAP (1UL << 1)
#define APP_RUNTIME_GUARD_FAIL_LVGL_LIFECYCLE (1UL << 2)

/* 协作式 TFT 自检。各视觉阶段故意保持足够长时间，便于人工观察颜色、几何和文字是否正确；
 * 压力阶段则按照正式双帧缓冲流水线所能达到的最高速度连续运行，因此能够真实覆盖
 * 多分块 SPI DMA、缓存维护以及帧缓冲所有权切换。 */
#define APP_LCD_TEST_DWELL_MS              600U
#define APP_LCD_TEST_BANNER_MS            1200U
#define APP_LCD_TEST_SUMMARY_MS           1800U
#define APP_LCD_TEST_FRAME_TIMEOUT_MS      1500U
#define APP_LCD_TEST_DEFAULT_STRESS_FRAMES   64U
#define APP_LCD_TEST_MAX_STRESS_FRAMES     1000U
#define APP_LCD_TEST_DEFAULT_FPS_SECONDS      6U
#define APP_LCD_TEST_MAX_FPS_SECONDS        120U
#define APP_LCD_TEST_FPS_SAMPLE_MS          500U
#define APP_LCD_TEST_FRAME_BYTES ((uint32_t)LCD_WIDTH * (uint32_t)LCD_HEIGHT * (uint32_t)sizeof(uint16_t))

/* 应用层的健康码直接复用移植层层定义的通用生产环境健康位；仅把高位留给演示专属策略。
 * 这样 FTH4、15 ms 节拍、线序流水线、SPI-FAST 等通用合同只有移植层一处真值，应用层不复制第二份判断逻辑。 */
enum {
    APP_LVGL_PROD_FAIL_DEMO_NOT_INITIALIZED = (1UL << 16),
    APP_LVGL_PROD_FAIL_DEMO_POLICY          = (1UL << 17),
    APP_LVGL_PROD_FAIL_FONT_POLICY          = (1UL << 18)
};

/* 旧版自检只能通过 UART 命令触发，普通烧录上电后外观看起来与旧固件完全相同，容易漏掉实板验证。
 * 因此默认开启上电自动运行，让每次真实烧录都能肉眼看到显示链被执行。量产固件若要求立即进入业务页，
 * 可把该宏改为 0；即使关闭上电自检，UART 的 `lcd test` / `lcd fps` 命令仍然保留。 */
#ifndef APP_LCD_TEST_AUTORUN_ON_BOOT
#define APP_LCD_TEST_AUTORUN_ON_BOOT          1U
#endif

/*
 * --------------------------- 应用层状态变量所有权 ---------------------------
 * 下面变量只在应用主循环上下文访问，不在 DMA/UART/LCD IRQ 中直接修改，因此不需要
 * volatile/锁。真正跨 ISR 的状态由 BSP_UART/BSP_Display 各自封装。
 *
 * s_command                : UART 文本命令的临时输出缓冲；
 * s_page                   : 当前逻辑页号；
 * s_auto_pages             : 自动轮播开关；手动页面命令会关闭它；
 * s_draw_index             : CPU 下一次准备绘制的帧缓冲编号；
 * s_prepared               : 当前绘制缓冲已画完但尚未成功提交；
 * s_static_page_*          : 系统信息静态页的一次性发送状态；
 * s_page_started_ms        : 当前页开始显示的 Tick，用于自动轮播；
 * s_demo_frames            : 成功提交的动画帧计数，仅用于诊断，不参与动画相位计算。
 */

static char s_command[APP_COMMAND_BUFFER_SIZE] MEM_SDRAM_CACHED; /**< UART 控制台命令处理时的临时字符串/格式化工作区；仅主循环访问。 */

static uint8_t s_page; /**< 当前应用层逻辑页面编号；页面切换统一经 `app_select_page()` 更新。 */

static uint8_t s_auto_pages = 1U; /**< 应用层层页面自动轮播开关；人工 page/next/prev 命令会关闭它。 */

static uint8_t s_draw_index; /**< 当前由 CPU 准备下一帧的 LCD 帧缓冲编号 0/1；只有确认该缓冲区不在 LCD 所有权下才可写。 */

static uint8_t s_prepared; /**< 当前 `s_draw_index` 帧缓冲是否已经完成绘制但尚未被 LCD 接受；为 1 时主循环只能重试提交，不能重画覆盖。 */

static uint8_t s_static_page_sent; /**< 当前静态页面是否已经成功提交过一次，避免每轮主循环重复绘制/发送完全相同内容。 */

static uint8_t s_static_page_inflight; /**< 静态页面那一帧是否已经提交、但还在等待 LCD 已呈现完成。 */

static uint32_t s_static_submit_frame_count; /**< 提交静态页时记录的 LCD 已呈现-帧基线，用于判断该帧何时真正完成。 */

static uint32_t s_page_started_ms; /**< 当前页面开始显示的 HAL tick，单位 ms；用于应用层自动轮播和页面相位基准。 */

static uint32_t s_demo_frames; /**< 应用层动画/摄像头成功提交给 LCD 的帧累计数；仅诊断，不参与动画速度计算。 */

static uint32_t app_lvgl_production_health_mask(void);

static uint32_t s_render_cycles_last; /**< 最近一次 CPU 页面渲染的 DWT 周期。 */

static uint32_t s_render_cycles_max; /**< 启动以来观察到的单次 CPU 页面渲染最大 DWT 周期。 */

static uint32_t s_fps_x10; /**< 最近应用层显示提交/完成采样得到的 FPS×10。 */

static uint32_t s_fps_sample_ms; /**< 当前应用层 FPS 统计窗口开始 tick。 */

static uint32_t s_fps_sample_frames; /**< FPS 窗口开始时的帧基线。 */
static uint32_t s_runtime_guard_last_heap_check_ms; /**< 上一次 LVGL allocator red-zone / lifecycle 长稳检查时刻，单位毫秒。 */
static uint32_t s_runtime_guard_fail_mask; /**< 长稳守护致命失败锁存；非 0 后故意停止喂 IWDG，等待受控硬件复位。 */

static uint8_t s_camera_ready; /**< 摄像头子系统是否通过初始化并允许页面调度进入摄像头页。 */

typedef enum {
    APP_CAMERA_MAP_DIRECT = 0,
    APP_CAMERA_MAP_ROTATE_90_CW = 1
} AppCameraMap;

static AppCameraMap s_camera_map; /**< 摄像头输出到 LCD 的方向映射；根据 LCD 宽高自动选择直接或顺时针旋转 90°。 */

/* LCD 是整个工程唯一的显示尺寸源。当前摄像头自动适配要求宽高均按 4 像素对齐，并且
 * LCD 逻辑矩形能直接或旋转90度后落进 OV2640 320x240 DSP 输出。两种官方面板配置均满足。 */
MEM_STATIC_ASSERT(((LCD_WIDTH & 3U) == 0U) && ((LCD_HEIGHT & 3U) == 0U), camera_lcd_dimensions_must_be_multiple_of_4);
MEM_STATIC_ASSERT((((LCD_WIDTH <= OV2640_SENSOR_WIDTH) && (LCD_HEIGHT <= OV2640_SENSOR_HEIGHT)) ||
                   ((LCD_HEIGHT <= OV2640_SENSOR_WIDTH) && (LCD_WIDTH <= OV2640_SENSOR_HEIGHT))),
                  camera_lcd_dimensions_must_fit_sensor_direct_or_rotated);
/* 页脚格式固定为 Pxx/yy；页面数超过 100 时必须先升级页脚格式化逻辑，不能静默写出非数字字符。 */
MEM_STATIC_ASSERT(APP_PAGE_COUNT <= 100U, app_page_footer_two_digit_capacity);

/**
 * @brief 摄像头采集自检状态。
 *
 * `cam test N` 并不做阻塞等待，而是复用正常摄像头实时预览使用的连续 CIRC/DBM 双帧链路。
 * `N` 明确表示 **DCMI 完整采集帧目标**；同时记录摄像头页成功交给 LCD BSP 的提交数，
 * 因而 PASS 不再把“采集到了 N 帧”误说成“显示了 N 帧”。测试期间 UART、LCD、DSP 的
 * 协作式服务仍持续运行，更接近真实系统负载。
 */
typedef struct {
    uint8_t active;                       /**< 自检是否正在运行；为 0 时服务不推进测试状态。 */
    uint32_t target_frames;               /**< 用户要求等待的 DCMI 完整采集帧目标数。 */
    uint32_t base_frames;                 /**< 测试开始时摄像头 `frames` 基线，用差值判断采集目标。 */
    uint32_t base_display_submitted;       /**< `s_demo_frames` 的测试窗口基线；测试锁在摄像头页，因此增量就是摄像头成功提交给 LCD 的帧数。 */
    uint32_t first_submit_presented_base; /**< 第一帧摄像头数据被 LCD BSP 接受时记录的已呈现基线，用于证明至少一帧真正完成。 */
    uint32_t base_lcd_errors;             /**< LCD 错误计数基线；摄像头自检不能只检查 DCMI 而忽略显示事务失败。 */
    uint8_t first_submit_seen;             /**< 是否已经观察到至少一次摄像头帧被 LCD BSP 接受。 */

    uint32_t base_errors;                  /**< 摄像头驱动错误计数基线。 */
    uint32_t base_start_fail;              /**< 摄像头启动失败计数基线。 */
    uint32_t base_restarts;                /**< 摄像头自动重启计数基线。 */
    uint32_t base_timeouts;                /**< 摄像头看门狗超时计数基线。 */
    uint32_t base_consumer_late;           /**< 摄像头消费者滞后计数基线，用于发现显示/消费者长期占槽。 */
    uint32_t started_ms;                   /**< 自检开始 HAL tick，单位 ms，用于整体超时和耗时输出。 */
} AppCameraTestState;

static AppCameraTestState s_camera_test MEM_SDRAM_CACHED; /**< 当前 `cam test N` 非阻塞自检状态；测试期间复用正常摄像头/LCD 服务链而不是建立第二套阻塞采集逻辑。 */

typedef enum {
    APP_LCD_TEST_STAGE_BANNER = 0,
    APP_LCD_TEST_STAGE_BLACK,
    APP_LCD_TEST_STAGE_WHITE,
    APP_LCD_TEST_STAGE_RED,
    APP_LCD_TEST_STAGE_GREEN,
    APP_LCD_TEST_STAGE_BLUE,
    APP_LCD_TEST_STAGE_COLOR_BARS,
    APP_LCD_TEST_STAGE_RGB_RAMPS,
    APP_LCD_TEST_STAGE_GEOMETRY,
    APP_LCD_TEST_STAGE_CHECKER_1PX,
    APP_LCD_TEST_STAGE_TEXT_AA,
    APP_LCD_TEST_STAGE_WIRE_OWNER,
    APP_LCD_TEST_STAGE_ANIMATION_FPS,
    APP_LCD_TEST_STAGE_STRESS,
    APP_LCD_TEST_STAGE_SUMMARY,
    APP_LCD_TEST_STAGE_COUNT
} AppLcdTestStage;

/** TFT 自检只在主循环上下文推进。`s_prepared` 仍是唯一的“CPU 已准备帧”标志，
 * 因而测试不会另造一套绕过正式双帧缓冲所有权协议的发送链。 */
typedef struct {
    uint8_t active;               /**< LCD 自检是否正在运行。 */
    uint8_t armed;                /**< 启动命令是否已完成前置准备、允许状态机开始第一个阶段。 */
    uint8_t ending;               /**< 已进入收尾阶段，等待最后正在传输帧完成后再恢复正常页面。 */
    uint8_t stage;                /**< 当前 `AppLcdTestStage` 枚举值。 */
    uint8_t stage_announced;      /**< 当前阶段的 UART 提示是否已经输出，防止主循环重复打印。 */
    uint8_t waiting_completion;   /**< 已提交本阶段帧，正在等待 LCD 已呈现计数确认完成。 */
    uint8_t stage_visible;        /**< 当前测试图案是否已经真正已呈现，可开始计算可见停留时间。 */
    uint8_t camera_was_streaming; /**< 启动 LCD 自检前摄像头是否在连续采集；结束时按此状态恢复。 */
    uint8_t fps_only;             /**< 1 表示只执行 FPS 专项阶段，不跑完整颜色/几何/压力测试序列。 */
    uint32_t target_stress_frames;/**< 压力阶段目标提交/完成帧数。 */
    uint32_t target_fps_ms;       /**< FPS 测试目标持续时间，单位 ms。 */
    uint32_t stress_submitted;    /**< 压力阶段成功提交给 LCD BSP 的帧数。 */
    uint32_t stress_completed;    /**< 压力阶段真正已呈现完成的帧数。 */
    uint32_t fps_submitted;       /**< FPS 阶段成功提交帧数。 */
    uint32_t fps_completed;       /**< FPS 阶段真正完成显示的帧数。 */
    uint32_t fps_started_ms;      /**< FPS 阶段开始 tick。 */
    uint32_t fps_sample_ms;       /**< 最近一个 FPS 子采样窗口的开始 tick。 */
    uint32_t fps_sample_frames;   /**< 最近子窗口开始时的 completed 帧基线。 */
    uint32_t fps_current_x10;     /**< 最近一个 FPS 子窗口结果×10。 */
    uint32_t fps_avg_x10;         /**< 所有有效 FPS 子样本的平均值×10。 */
    uint32_t fps_min_x10;         /**< 有效 FPS 子样本最小值×10。 */
    uint32_t fps_max_x10;         /**< 有效 FPS 子样本最大值×10。 */
    uint32_t fps_samples;         /**< 已纳入最小/最大/avg 的有效 FPS 子样本数量。 */
    uint32_t base_errors;         /**< LCD 驱动错误计数基线；测试期间任何新增错误都会反映到最终结论。 */
    uint32_t base_presented;      /**< 整个 LCD 自检开始时的已呈现帧基线。 */
    uint32_t submit_presented;    /**< 当前阶段帧提交瞬间的已呈现基线，用于等待“这一帧真的完成”。 */
    uint32_t submitted_frames;    /**< 整个自检期间成功提交的总帧数。 */
    uint32_t started_ms;          /**< 整个 LCD 自检开始 tick。 */
    uint32_t submit_ms;           /**< 当前阶段帧成功提交的 tick。 */
    uint32_t visible_since_ms;    /**< 当前阶段第一次确认 visible 的 tick，用于控制图案最短展示时间。 */
} AppLcdTestState;

static AppLcdTestState s_lcd_test MEM_SDRAM_CACHED; /**< TFT/LCD 非阻塞分阶段自检状态机；所有阶段仍遵守正式双帧缓冲所有权和 LCD 提交协议。 */

/**
 * @brief 前向声明统一页面切换入口，供位于其完整定义之前的摄像头自检启动逻辑调用。
 * @param page 目标应用页面编号；必须小于 APP_PAGE_COUNT，页面号由本文件顶部枚举统一推导。
 * @param manual 非零表示由人工命令触发并关闭自动轮播；为零表示自动轮播内部切页。
 * @note 这里只是前向声明；实际定义负责同步摄像头启停、LCD 静态页状态和页面起始 Tick。
 */
static void app_select_page(uint8_t page, uint8_t manual);
static void app_runtime_service_point(void);

/** 只有通用生产环境移植层已健康、且演示已完成初始化时，应用层才把 LVGL 页面视为可用页面。 */
static uint8_t app_lvgl_page_available(void)
{
    return (uint8_t)(LVGL_Port_IsProductionReady() && LVGL_Demo_IsInitialized());
}

/**
 * @brief 判断指定页面当前是否具备进入条件。
 * @details 页面编号始终保持稳定；自动轮播和串口命令通过本函数跳过尚未初始化或已进入故障状态的可选子系统。
 * @param page 应用页面编号，取值属于 `AppPage` 枚举范围。
 * @return 1 表示页面当前可进入；0 表示页面编号无效或其依赖的子系统尚未就绪。
 */
static uint8_t app_page_available(uint8_t page)
{
    if (page >= APP_PAGE_COUNT) return 0U;
    if (page == APP_PAGE_LVGL) return app_lvgl_page_available();
    return 1U;
}

/**
 * @brief 从指定页面开始，沿给定方向寻找第一个当前可进入的页面。
 * @param start 搜索起始页面编号；函数首先检查该页面本身。
 * @param direction 页面搜索方向；正值向后循环，负值向前循环。
 * @return 找到的可用页面编号；最多检查 APP_PAGE_COUNT 个页面，保证有限退出。
 */
static uint8_t app_find_available_page(uint8_t start, int8_t direction)
{
    /* 局部变量：`candidate`：当前正在探测的页面编号；从起始页按方向循环递增/递减，直到找到可用页面或尝试满一圈。 */
    uint8_t candidate = start;
    /* 局部变量：`attempts`：已经尝试过的页面数量；上限为 `APP_PAGE_COUNT`，用于保证所有页面不可用时也能有限退出。 */
    uint32_t attempts;

    for (attempts = 0U; attempts < (uint32_t)APP_PAGE_COUNT; ++attempts) {
        if (app_page_available(candidate)) return candidate;
        if (direction < 0)
            candidate = (candidate == 0U) ? (uint8_t)(APP_PAGE_COUNT - 1U) : (uint8_t)(candidate - 1U);
        else
            candidate = (uint8_t)(((uint32_t)candidate + 1U) % (uint32_t)APP_PAGE_COUNT);
    }
    return s_page;
}

/** 初始化/读取 DWT CYCCNT。它只做性能诊断，不参与功能时序。 */
/**
 * @brief 将 DWT CPU 周期换算为微秒。
 *
 * @details 使用 64 位中间值避免先做 `SystemCoreClock / 1 MHz` 带来的截断误差；
 *          `SystemCoreClock==0` 仅可能出现在时钟状态异常/尚未同步时，此时返回 0，
 *          避免状态打印路径发生除零。
 * @param cycles 待换算或统计的 DWT CPU 周期数。
 */
static uint32_t app_cycles_to_us(uint32_t cycles)
{
    if (SystemCoreClock == 0U) return 0U;
    return (uint32_t)((((uint64_t)cycles * 1000000ULL) + ((uint64_t)SystemCoreClock / 2ULL)) /
                      (uint64_t)SystemCoreClock);
}

/**
 * @brief 初始化应用层 FPS/DWT 性能统计基线，并保证后续差值从干净窗口开始。
 */
static void app_perf_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    s_render_cycles_last = 0U;
    s_render_cycles_max = 0U;
    s_fps_x10 = 0U;
    s_fps_sample_ms = HAL_GetTick();
    s_fps_sample_frames = LCD_GetPresentedFrameCount();
}

/** 每约1秒从真正已显示帧计数计算 x10 FPS，避免用“提交成功”冒充已显示。 */
static void app_perf_service(void)
{
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now = HAL_GetTick();
    /* 局部变量：`elapsed`：应用级真实 FPS 采样窗口持续时间，单位毫秒；由 HAL Tick 无符号差值计算。 */
    uint32_t elapsed = now - s_fps_sample_ms;
    if (elapsed >= 1000U) {
        /* 局部变量：`frames`：当前 LCD 累计已呈现帧数快照；只用来计算过去约 1 秒真实上屏帧数增量。 */
        uint32_t frames = LCD_GetPresentedFrameCount();
            /* 局部变量：`delta`：本次应用级 FPS 窗口新增的 LCD 已呈现-帧数量。 */
        uint32_t delta = frames - s_fps_sample_frames;
        s_fps_x10 = (uint32_t)(((uint64_t)delta * 10000ULL + elapsed / 2U) / elapsed);
        s_fps_sample_ms = now;
        s_fps_sample_frames = frames;
    }
}

/**
 * @brief 低频执行不会扰动正常渲染热路径的长稳完整性检查。
 * @details
 * 栈底 guard 每轮仅扫描固定 256B；LVGL 每 1 秒只检查固定地址的 pool red-zone，不进入 TLSF free-list。
 * 深度 `lv_mem_test()` 仍保留给初始化/人工诊断，但不再让长期运行守护去遍历一个可能已经损坏的链表。
 * 任何致命失败都会锁存 `s_runtime_guard_fail_mask`，从此 App_Run() 不再
 * 刷新 IWDG，使已经无法证明安全的系统在约 8 秒内受控复位，而不是继续跑到随机内存破坏。
 */
static void app_runtime_guard_service(void)
{
    uint32_t now = HAL_GetTick();

    /* 栈 guard 是最优先的可信度门禁。一旦已经被踩坏，不再继续调用 allocator/复杂业务；
     * 直接进入不依赖普通 UART TX ring/DMA 的 FaultDiag 致命输出路径。 */
    if (!FaultDiag_IsStackGuardOk()) {
        s_runtime_guard_fail_mask |= APP_RUNTIME_GUARD_FAIL_STACK;
        FaultDiag_GuardPanic(s_runtime_guard_fail_mask, APP_RUNTIME_GUARD_FAIL_STACK);
    }

    if (LVGL_Port_IsInitialized() &&
        (uint32_t)(now - s_runtime_guard_last_heap_check_ms) >= APP_RUNTIME_GUARD_POOL_CHECK_MS) {
        LVGL_DemoStats demo_guard;
        AppLVGL_Stats app_lvgl_guard;

        s_runtime_guard_last_heap_check_ms = now;
        if (!LVGL_Port_TestAllocatorPoolGuards()) {
            s_runtime_guard_fail_mask |= APP_RUNTIME_GUARD_FAIL_LVGL_HEAP;
            FaultDiag_GuardPanic(s_runtime_guard_fail_mask, APP_RUNTIME_GUARD_FAIL_LVGL_HEAP);
        }

        /* `demo_build_scene()` 在释放旧对象树前会证明所有 animation var 引用已经解除。
         * 如果这个后置条件失败，Demo 会拒绝 `lv_obj_clean()` 并冻结旧树；这里把这种“已无法证明生命周期安全”
         * 升格成长稳致命门禁，停止继续运行/喂狗，避免冻结页面后仍在未知状态长期执行。 */
        LVGL_Demo_GetStats(&demo_guard);
        AppLVGL_GetStats(&app_lvgl_guard);
        if (demo_guard.scene_teardown_blocked_cleanups != 0U ||
            demo_guard.scene_teardown_verify_failures != 0U ||
            demo_guard.scene_teardown_tree_depth_failures != 0U ||
            app_lvgl_guard.lifecycle_failures != 0U ||
            app_lvgl_guard.teardown_verify_failures != 0U ||
            app_lvgl_guard.tree_depth_failures != 0U) {
            s_runtime_guard_fail_mask |= APP_RUNTIME_GUARD_FAIL_LVGL_LIFECYCLE;
            FaultDiag_GuardPanic(s_runtime_guard_fail_mask, APP_RUNTIME_GUARD_FAIL_LVGL_LIFECYCLE);
        }
    }
}


/** 不用 snprintf 的固定两位页号格式，减少每个动画帧一次 libc 格式化。
 * @param line 固定 7 字节输出缓冲，结果格式为 `Pxx/yy` 并以 NUL 结尾。
 * @param page 应用全局页面号，合法范围为 `0..APP_PAGE_COUNT-1`。
 */
static void app_format_page_label(char line[7], uint8_t page)
{
    /* 局部变量：`last`：最后一个合法页面编号 `APP_PAGE_COUNT-1`；用于格式化页面范围/边界信息。 */
    uint8_t last = (uint8_t)(APP_PAGE_COUNT - 1U);
    line[0] = 'P';
    line[1] = (char)('0' + (page / 10U));
    line[2] = (char)('0' + (page % 10U));
    line[3] = '/';
    line[4] = (char)('0' + (last / 10U));
    line[5] = (char)('0' + (last % 10U));
    line[6] = '\0';
}

/**
 * @brief 页面底部统一显示页号与进度条。
 * @details 页面数扩展到二十多个后，旧版“每页一个8像素短条”会超过240px宽，因此改成
 * Pxx/yy + 单条比例进度条。这个变化只属于应用层界面，不影响 LCD DMA 事务。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param page 应用全局页面号，合法范围为 `0..APP_PAGE_COUNT-1`。
 */
static void render_page_footer(uint16_t *fb, uint8_t page)
{
    /* 局部变量：`width`：当前区域/图像宽度；图形路径中单位通常为像素。 */
    int32_t width = (int32_t)LCD_GetWidth();
    /* 局部变量：`height`：当前区域/图像高度；图形路径中单位通常为像素。 */
    int32_t height = (int32_t)LCD_GetHeight();
    /* 局部变量：`bar_width`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
    int32_t bar_width = width - 62;
    /* 局部变量：`filled`：页脚已占用的水平像素/字符宽度累计值；后续内容从该位置继续排布，避免互相覆盖。 */
    int32_t filled;
    /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
    char line[7];

    if (bar_width < 20) bar_width = 20;
    filled = (int32_t)(((uint32_t)(page + 1U) * (uint32_t)bar_width) / (uint32_t)APP_PAGE_COUNT);
    app_format_page_label(line, page);
    LCD_FrameDrawText(fb, 3, height - 14, line, 0xBDF7U, 0x0000U, 1U);
    LCD_FrameFillRect(fb, 57, height - 10, bar_width, 3, 0x2104U);
    LCD_FrameFillRect(fb, 57, height - 10, filled, 3, 0x07E0U);
}

/**
 * @brief 绘制静态系统信息页/FMC 总览页。
 *
 * @details 该页只读取已经存在的编译期/运行状态并写入 CPU 当前拥有的帧缓冲，
 * 不进行任何 SDRAM 逐地址、基准测试、FMC 重配置或 DMA 探测。这样它可以长期作为
 * “当前固件配置名片”，而不会因为打开状态页本身改变系统负载或破坏运行数据。
 *
 * 页面完成后仍由 app_display_service() 负责非阻塞提交；本函数不直接碰 SPI/DMA。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 */
static void render_info_page(uint16_t *fb)
{
    /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
    char line[48];

    LCD_FrameClear(fb, 0x0000U);
    LCD_FrameDrawText(fb, 4, 4, "STM32H743 DSP LAB", 0xFFFFU, 0x0000U, 1U);
    LCD_FrameFillRect(fb, 4, 22, (int32_t)LCD_GetWidth() - 8, 2, 0x07E0U);
    LCD_FrameDrawText(fb, 4, 33, "W9825G6KH 32MiB", 0x07FFU, 0x0000U, 1U);

    (void)snprintf(line, sizeof(line), "FMC %lu / SDCLK %lu MHz",
                   (unsigned long)(BSP_SDRAM_FMC_KERNEL_HZ / 1000000UL),
                   (unsigned long)(BSP_SDRAM_SDCLK_HZ / 1000000UL));
    LCD_FrameDrawText(fb, 4, 51, line, 0xFFFFU, 0x0000U, 1U);
    LCD_FrameDrawText(fb, 4, 69, "CAS3 BL2 RPIPE1", 0xFFFFU, 0x0000U, 1U);
    LCD_FrameDrawText(fb, 4, 91, "LCD SPI5 DMA / DBUF", 0x07E0U, 0x0000U, 1U);
    LCD_FrameDrawText(fb, 4, 109, "UART1 2Mbps DMA", 0x07E0U, 0x0000U, 1U);
    (void)snprintf(line, sizeof(line), "%s READY=%u", DSP_Demo_GetBackendName(), DSP_Demo_IsReady());
    LCD_FrameDrawText(fb, 4, 131, line, 0xFFE0U, 0x0000U, 1U);
    (void)snprintf(line, sizeof(line), "SIGNAL %u  DSP %u  XY %u",
                   (unsigned int)DSP_SIGNAL_COUNT,
                   (unsigned int)DSP_PROCESS_COUNT,
                   (unsigned int)DSP_LISSAJOUS_COUNT);
    LCD_FrameDrawText(fb, 4, 153, line, 0xFFFFU, 0x0000U, 1U);
    LCD_FrameDrawText(fb, 4, 171, "LVGL 9.5 CMSIS-PACK", 0x07FFU, 0x0000U, 1U);
    (void)snprintf(line, sizeof(line), "OV2640 DCMI %s", s_camera_ready ? "READY" : "OFFLINE");
    LCD_FrameDrawText(fb, 4, 187, line, s_camera_ready ? 0x07E0U : 0xF800U, 0x0000U, 1U);
    LCD_FrameDrawText(fb, 4, 203, "AA TRACE / TIME-DRIVEN", 0xBDF7U, 0x0000U, 1U);
    render_page_footer(fb, APP_PAGE_INFO);
}

/**
 * @brief 把全局页面号映射到信号 / DSP / 李萨如三类渲染器。
 *
 * @details 页面号只在应用层层做一次连续区间映射，具体算法页只接收本组内的局部索引。
 * 这样新增页面时不会让 dsp_demo.c 依赖应用层的全局页号，也避免到处散落魔数。
 * 最后统一追加页脚，保证所有动态页的页码/进度样式一致。

 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param page 应用全局页面号，合法范围为 `0..APP_PAGE_COUNT-1`。
 * @param now_ms 本次调用读取的系统毫秒Tick快照；用于动画相位、超时或年龄计算，允许32位自然回绕。
 */
static void render_demo_page(uint16_t *fb, uint8_t page, uint32_t now_ms)
{
    if (page >= APP_PAGE_SIGNAL_FIRST && page < APP_PAGE_DSP_FIRST) {
        DSP_Demo_RenderSignal(fb, (uint8_t)(page - APP_PAGE_SIGNAL_FIRST), now_ms);
    } else if (page >= APP_PAGE_DSP_FIRST && page < APP_PAGE_XY_FIRST) {
        DSP_Demo_RenderProcess(fb, (uint8_t)(page - APP_PAGE_DSP_FIRST), now_ms);
    } else if (page < APP_PAGE_CUBE) {
        DSP_Demo_RenderLissajous(fb, (uint8_t)(page - APP_PAGE_XY_FIRST), now_ms);
    } else if (page == APP_PAGE_CUBE) {
        Cube_Demo_Render(fb, now_ms);
    }
    render_page_footer(fb, page);
}

/** 摄像头 RGB565 已是 LCD 线序；连续 DCMI 模式下先快速拷进 LCD 自己的双帧缓冲，
 * 这样 SPI5 DMA 与摄像头循环环形缓冲完全解耦，不会持有即将被 DCMI 下一轮覆盖的槽位。
 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 */
static uint8_t app_render_camera_frame(uint16_t *fb)
{
    /* 局部变量：`frame`：摄像头 BSP 交给应用层的最新稳定帧描述符；获取后只读像素，使用结束必须按摄像头所有权合同释放。 */
    const OV2640_Frame *frame;

    if (!s_camera_ready) {
        /* 局部变量：`mid_y`：LCD 逻辑画面的垂直中心 Y 坐标，单位像素；摄像头离线提示围绕该中心上下排版。 */
        int32_t mid_y = (int32_t)LCD_GetHeight() / 2;
        LCD_FrameClear(fb, 0x0000U);
        LCD_FrameDrawText(fb, 10, mid_y - 20, "OV2640 OFFLINE", 0xF800U, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 10, mid_y + 2, "CHECK SCCB/DCMI", 0xFFFFU, 0x0000U, 1U);
        render_page_footer(fb, APP_PAGE_CAMERA);
        return 1U;
    }

    frame = OV2640_TryAcquireFrame();
    if (frame == NULL) return 0U;

    if (s_camera_map == APP_CAMERA_MAP_ROTATE_90_CW) {
        /* 典型竖屏：LCD=240x320，摄像头=320x240。分块式旋转后正好整屏，无黑边/拉伸。 */
        LCD_FrameBlitWireRGB565Rotate90CW(fb, frame->data, frame->width, frame->height, frame->width);
    } else {
        /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
        int32_t x = ((int32_t)LCD_GetWidth() - (int32_t)frame->width) / 2;
        /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
        int32_t y = ((int32_t)LCD_GetHeight() - (int32_t)frame->height) / 2;
        if (frame->width != LCD_GetWidth() || frame->height != LCD_GetHeight()) LCD_FrameClear(fb, 0x0000U);
        LCD_FrameBlitWireRGB565(fb, x, y, frame->data, frame->width, frame->height, frame->width);
    }

    /* 连续 DMA 自动回卷。复制/旋转后再次核对序号；若 CPU 极端被拖慢到 DMA 已追上，
     * 直接丢弃刚生成的 LCD 帧缓冲，不把一半新一半旧的画面提交给屏幕。 */
    if (!OV2640_FrameIsValid(frame)) {
        OV2640_ReleaseFrame(frame);
        return 0U;
    }
    OV2640_ReleaseFrame(frame);
    return 1U;
}

/** 安全地在停止采集状态修改传感器寄存器，之后按页面状态恢复连续采集。
 * @param mirror 非零修改水平镜像，0 修改垂直翻转。
 * @param value 目标开关/等级值；具体范围由对应 OV2640 设置接口约束。
 */
static int8_t app_camera_set_orientation(uint8_t mirror, uint8_t value)
{
    /* 局部变量：`restart`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t restart = (uint8_t)(OV2640_IsStreaming() ? 1U : 0U);
    /* 局部变量：`rc`：本次子步骤返回结果/状态码；仅用于决定后续成功、回退或错误分支。 */
    int8_t rc;
    if (!s_camera_ready) return OV2640_STATUS_ERROR;
    if (restart) OV2640_StopStreaming();
    rc = mirror ? OV2640_SetHorizontalMirror(value) : OV2640_SetVerticalFlip(value);
    if (restart && OV2640_StartStreaming() != OV2640_STATUS_OK) {
        /* 参数写入可能已经成功，但恢复连续采集失败时不能向上层报告“成功”。
         * StartStreaming 会保留连续采集请求并让 OV2640_Service() 继续退避恢复。 */
        return OV2640_STATUS_ERROR;
    }
    return rc;
}

typedef int8_t (*AppCameraLevelSetter)(int8_t level);

/** 摄像头运行期调参统一走“停止采集 -> SCCB 写寄存器 -> 重新启动”，避免把半更新寄存器落在当前帧中间。
 * @param setter 要调用的 OV2640 等级设置函数，必须接受 `-2..+2`。
 * @param value 目标开关/等级值；具体范围由对应 OV2640 设置接口约束。
 */
static int8_t app_camera_set_level(AppCameraLevelSetter setter, int8_t value)
{
    /* 局部变量：`restart`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t restart = (uint8_t)(OV2640_IsStreaming() ? 1U : 0U);
    /* 局部变量：`rc`：本次子步骤返回结果/状态码；仅用于决定后续成功、回退或错误分支。 */
    int8_t rc;
    if (!s_camera_ready || setter == NULL) return OV2640_STATUS_ERROR;
    if (restart) OV2640_StopStreaming();
    rc = setter(value);
    if (restart && OV2640_StartStreaming() != OV2640_STATUS_OK) {
        /* 不吞掉恢复采集失败：即使寄存器设置成功，运行期命令也应返回错误。 */
        return OV2640_STATUS_ERROR;
    }
    return rc;
}

/**
 * @brief 在保持应用层摄像头连续采集生命周期一致的前提下切换 OV2640 颜色特效。
 * @param effect 目标 `OV2640_Effect`。
 * @return 摄像头 BSP 状态码。
 * @details 若当前正在连续采集，先停止连续采集、修改传感器DSP参数，再重新请求连续采集，避免在帧中途改变颜色处理导致半帧旧配置/半帧新配置。
 */
static int8_t app_camera_set_effect(OV2640_Effect effect)
{
    /* 局部变量：`restart`：当前条件/状态的布尔快照；非 0 表示对应条件成立，0 表示不成立。 */
    uint8_t restart = (uint8_t)(OV2640_IsStreaming() ? 1U : 0U);
    /* 局部变量：`rc`：本次子步骤返回结果/状态码；仅用于决定后续成功、回退或错误分支。 */
    int8_t rc;
    if (!s_camera_ready) return OV2640_STATUS_ERROR;
    if (restart) OV2640_StopStreaming();
    rc = OV2640_SetEffect(effect);
    if (restart && OV2640_StartStreaming() != OV2640_STATUS_OK) {
        /* 参数切换完成后若连续采集未能立即恢复，命令必须明确返回错误；
         * 摄像头 BSP 仍会按既有退避机制在 `OV2640_Service()` 中继续尝试恢复。 */
        return OV2640_STATUS_ERROR;
    }
    return rc;
}

/**
 * @brief 启动非阻塞摄像头帧稳定性自检。
 * @param frames 目标完整帧数，建议 32；范围由命令解析限制为 1..1000。
 *
 * 通过真实摄像头页测试 DCMI + DMA2 + NC SDRAM + CPU 复制 + LCD BSP 路径，
 * 不建立“测试专用”旁路。`frames` 只约束 DCMI 完整帧数；另外要求测试窗口内至少有
 * 1 帧摄像头画面在 LCD BSP 中真正完成显示事务，避免仅采集正常或仅 TryPresent 被接受就误报整条链 PASS。
 * - DCMI / Start_DMA / 重启 / 看门狗 / 消费者滞后增加 -> FAIL
 * - 达到采集目标但始终没有摄像头帧完整显示 -> 继续等待，最终按 test-超时 FAIL
 * - 达到采集目标 + 至少一次摄像头帧完整显示 + 摄像头/LCD 均无上述错误 -> PASS
 */
static void app_camera_test_start(uint32_t frames)
{
    /* 局部变量：`before`：启动摄像头自检前的驱动统计基线；后续用错误/启动/超时等计数增量判定本次测试是否引入故障。 */
    OV2640_Stats before;
    /* 局部变量：`c`：进入摄像头页面并尝试启动采集后的统计快照；用于建立“本次测试从哪一帧开始计数”的帧序号基线。 */
    OV2640_Stats c;

    if (!s_camera_ready) {
        BSP_Printf("[CAMTEST] FAIL sensor offline\r\n");
        return;
    }

    /* 先记下错误计数，再进入摄像头页。这样“进入页面时 Start_DMA 就失败”的事件不会被
     * 事后基线吞掉；帧基线则在页面切换后取，避免把旧页面之前的帧算进测试。 */
    OV2640_GetStats(&before);
    app_select_page(APP_PAGE_CAMERA, 1U);
    OV2640_GetStats(&c);

    s_camera_test.active = 1U;
    s_camera_test.target_frames = frames;
    s_camera_test.base_frames = c.frames;
    s_camera_test.base_display_submitted = s_demo_frames;
    s_camera_test.first_submit_presented_base = LCD_GetPresentedFrameCount();
    s_camera_test.base_lcd_errors = LCD_GetErrorCount();
    s_camera_test.first_submit_seen = 0U;
    s_camera_test.base_errors = before.errors;
    s_camera_test.base_start_fail = before.start_fail;
    s_camera_test.base_restarts = before.restarts;
    s_camera_test.base_timeouts = before.timeouts;
    s_camera_test.base_consumer_late = before.consumer_late;
    s_camera_test.started_ms = HAL_GetTick();

    BSP_Printf("[CAMTEST] START captureTarget=%lu id=%04X view=%ux%u\r\n",
               (unsigned long)frames, (unsigned int)c.sensor_id,
               (unsigned int)c.width, (unsigned int)c.height);
}

/** 每轮超级循环推进摄像头自检，不阻塞等待帧。 */
static void app_camera_test_service(void)
{
    /* 局部变量：`camera`：摄像头驱动统计快照；用于本轮测试计算 采集/丢帧/错误等增量，不回写驱动。 */
    OV2640_Stats camera;
    /* 局部变量：`captured`：摄像头测试开始以来新捕获帧数量，通过当前统计减去基线得到。 */
    uint32_t captured;
    /* 局部变量：`display_submitted`：摄像头测试开始以来送入 LCD 显示流水线的帧数量增量。 */
    uint32_t display_submitted;
    /* 局部变量：`display_presented`：摄像头测试开始以来真正完成显示的帧数量增量。 */
    uint32_t display_presented;
    /* 局部变量：`elapsed`：摄像头 smoke test 从开始到当前时刻的毫秒数，用于成功/超时判定。 */
    uint32_t elapsed;
    /* 局部变量：`timeout_ms`：时间量，单位毫秒；只在 `app_camera_test_service()` 本次调用内作为快照/计算中间值。 */
    uint32_t timeout_ms;

    if (!s_camera_test.active) return;

    OV2640_GetStats(&camera);
    captured = camera.frames - s_camera_test.base_frames;
    display_submitted = s_demo_frames - s_camera_test.base_display_submitted;
    elapsed = HAL_GetTick() - s_camera_test.started_ms;

    /* 摄像头页只有在 LCD BSP 接受整帧事务后才增加 s_demo_frames。记录“第一次摄像头提交之后”
     * 的已呈现基线，可排除切页前旧帧完成造成的假阳性；随后至少再增加 1 才证明摄像头帧
     * 真正走完 CASET/RASET/RAMWR/像素并被 LCD 驱动计为成功显示。 */
    if (!s_camera_test.first_submit_seen && display_submitted != 0U) {
        s_camera_test.first_submit_presented_base = LCD_GetPresentedFrameCount();
        s_camera_test.first_submit_seen = 1U;
    }
    display_presented = s_camera_test.first_submit_seen
        ? (LCD_GetPresentedFrameCount() - s_camera_test.first_submit_presented_base)
        : 0U;

    /* 这些计数任何一个在测试窗口内增长，都说明真实预览链曾发生恢复、丢失所有权
     * 或采集停滞。历史计数不参与判定，只比较启动时保存的基线。 */
    if (camera.errors != s_camera_test.base_errors ||
        camera.start_fail != s_camera_test.base_start_fail ||
        camera.restarts != s_camera_test.base_restarts ||
        camera.timeouts != s_camera_test.base_timeouts ||
        camera.consumer_late != s_camera_test.base_consumer_late ||
        LCD_GetErrorCount() != s_camera_test.base_lcd_errors) {
        BSP_Printf("[CAMTEST] FAIL captured=%lu/%lu displaySubmit/present=%lu/%lu camErr=%lu startFail=%lu restart=%lu timeout=%lu late=%lu lcdErr=%lu last=%08lX elapsed=%lums\r\n",
                   (unsigned long)captured, (unsigned long)s_camera_test.target_frames,
                   (unsigned long)display_submitted, (unsigned long)display_presented,
                   (unsigned long)(camera.errors - s_camera_test.base_errors),
                   (unsigned long)(camera.start_fail - s_camera_test.base_start_fail),
                   (unsigned long)(camera.restarts - s_camera_test.base_restarts),
                   (unsigned long)(camera.timeouts - s_camera_test.base_timeouts),
                   (unsigned long)(camera.consumer_late - s_camera_test.base_consumer_late),
                   (unsigned long)(LCD_GetErrorCount() - s_camera_test.base_lcd_errors),
                   (unsigned long)camera.last_error, (unsigned long)elapsed);
        s_camera_test.active = 0U;
        return;
    }

    /* N 是采集目标，不要求 LCD 也显示 N 帧：SPI 刷新率可能低于摄像头帧率。
     * 但至少一帧摄像头提交必须在 LCD BSP 中完整完成；“TryPresent 接受”本身还不是显示成功。 */
    if (captured >= s_camera_test.target_frames && display_presented != 0U) {
        uint32_t fps_x10 = (elapsed != 0U)
            ? (uint32_t)(((uint64_t)captured * 10000ULL + elapsed / 2U) / elapsed)
            : 0U;
        BSP_Printf("[CAMTEST] PASS captured=%lu displaySubmit/present=%lu/%lu elapsed=%lums captureAvg=%lu.%luFPS drop=%lu late=%lu restart=0 timeout=0 lcdErr=0\r\n",
                   (unsigned long)captured, (unsigned long)display_submitted, (unsigned long)display_presented,
                   (unsigned long)elapsed,
                   (unsigned long)(fps_x10 / 10U), (unsigned long)(fps_x10 % 10U),
                   (unsigned long)camera.dropped_ready, (unsigned long)camera.consumer_late);
        s_camera_test.active = 0U;
        return;
    }

    /* 允许传感器曝光/暗场降低帧率；32 帧默认超时约 16.4 秒。即便采集目标已到，
     * 如果摄像头帧从未在 LCD BSP 完整完成，这个超时仍会把显示链异常暴露出来。 */
    timeout_ms = 10000U + s_camera_test.target_frames * 200U;
    if (elapsed > timeout_ms) {
        BSP_Printf("[CAMTEST] FAIL test-timeout captured=%lu/%lu displaySubmit/present=%lu/%lu elapsed=%lums err=%lu startFail=%lu restart=%lu camTimeout=%lu\r\n",
                   (unsigned long)captured, (unsigned long)s_camera_test.target_frames,
                   (unsigned long)display_submitted, (unsigned long)display_presented, (unsigned long)elapsed,
                   (unsigned long)(camera.errors - s_camera_test.base_errors),
                   (unsigned long)(camera.start_fail - s_camera_test.base_start_fail),
                   (unsigned long)(camera.restarts - s_camera_test.base_restarts),
                   (unsigned long)(camera.timeouts - s_camera_test.base_timeouts));
        s_camera_test.active = 0U;
    }
}

/**
 * @brief 把 LCD 诊断状态机阶段编号转换成人类可读的短名称。
 * @param stage `AppLcdTestState.stage` 当前阶段值。
 * @return 指向只读静态字符串的指针；调用者不得修改或释放。
 */
static const char *app_lcd_test_stage_name(uint8_t stage)
{
    static const char *const names[APP_LCD_TEST_STAGE_COUNT] = {
        "START-BANNER", "BLACK", "WHITE", "RED", "GREEN", "BLUE", "COLOR-BARS", "RGB-RAMPS",
        "EDGE/CLIP", "1PX-CHECKER", "TEXT/AA", "WIRE-OWNER", "ANIMATION-FPS",
        "DMA/DBUF-STRESS", "SUMMARY"
    };
    return (stage < APP_LCD_TEST_STAGE_COUNT) ? names[stage] : "INVALID";
}

/** 以已显示帧为准更新动画 FPS；500ms 窗口兼顾响应速度与 1ms Tick 量化误差。
 * @param now 本次服务使用的当前系统Tick快照；同一函数内用它保持时间判断的一致视图。
 */
static void app_lcd_test_fps_sample(uint32_t now)
{
    /* 局部变量：`elapsed`：摄像头 smoke test 从开始到当前时刻的毫秒数，用于成功/超时判定。 */
    uint32_t elapsed;
    /* 局部变量：`sample_elapsed`：当前 LCD 测试 FPS 采样窗口已经过去的时间，单位毫秒；用于把帧计数换算成帧率。 */
    uint32_t sample_elapsed;
    /* 局部变量：`sample_frames`：本次 LCD 自检 FPS 子窗口内新增的真实已呈现帧数；用于计算窗口帧率。 */
    uint32_t sample_frames;

    elapsed = now - s_lcd_test.fps_started_ms;
    if (elapsed != 0U) {
        s_lcd_test.fps_avg_x10 = (uint32_t)(((uint64_t)s_lcd_test.fps_completed * 10000ULL +
                                             elapsed / 2U) / elapsed);
    }

    sample_elapsed = now - s_lcd_test.fps_sample_ms;
    if (sample_elapsed < APP_LCD_TEST_FPS_SAMPLE_MS) return;
    sample_frames = s_lcd_test.fps_completed - s_lcd_test.fps_sample_frames;
    s_lcd_test.fps_current_x10 = (uint32_t)(((uint64_t)sample_frames * 10000ULL +
                                             sample_elapsed / 2U) / sample_elapsed);
    if (s_lcd_test.fps_samples == 0U || s_lcd_test.fps_current_x10 < s_lcd_test.fps_min_x10)
        s_lcd_test.fps_min_x10 = s_lcd_test.fps_current_x10;
    if (s_lcd_test.fps_current_x10 > s_lcd_test.fps_max_x10)
        s_lcd_test.fps_max_x10 = s_lcd_test.fps_current_x10;
    ++s_lcd_test.fps_samples;
    s_lcd_test.fps_sample_ms = now;
    s_lcd_test.fps_sample_frames = s_lcd_test.fps_completed;
}

/** 绘制 TFT 自检的一帧。所有颜色参数保持逻辑 RGB565，线上字节交换仍只由 LCD BSP 负责。
 * @param fb 当前由CPU合法持有的LCD帧缓冲指针；不得指向仍被SPI DMA读取的缓冲区。
 * @param stage 当前 TFT 自检阶段，必须是 `AppLcdTestStage` 有效值。
 * @param sequence 该测试阶段的帧序号，仅用于生成随帧变化的可视图案。
 */
static void app_lcd_test_render(uint16_t *fb, uint8_t stage, uint32_t sequence)
{
    /* 局部变量：`w`：当前 LCD 逻辑宽度，单位像素；用于摄像头画面布局、裁剪和居中计算。 */
    int32_t w = (int32_t)LCD_GetWidth();
    /* 局部变量：`h`：当前 LCD 逻辑高度，单位像素；用于自检图案布局、裁剪和纵向动画计算。 */
    int32_t h = (int32_t)LCD_GetHeight();
    /* 局部变量：`x`：当前像素/对象的 X 坐标或横向索引；单位由所在函数的坐标系决定。 */
    int32_t x;
    /* 局部变量：`y`：当前像素/对象的 Y 坐标或纵向值；单位由所在函数的坐标系决定。 */
    int32_t y;

    /* 当前宽高由编译期面板宏保证非零，但这里仍保留运行期防御判断；若未来面板抽象改成动态尺寸，
     * 诊断图案也不会因为宽高为零或过小而出现除零、负尺寸或越界。 */
    if (fb == NULL || w <= 0 || h <= 0) return;

    switch ((AppLcdTestStage)stage) {
    case APP_LCD_TEST_STAGE_BANNER: {
        /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
        char line[40];
        LCD_FrameClear(fb, 0x0000U);
        LCD_FrameFillRect(fb, 0, 0, w, 6, 0x07E0U);
        LCD_FrameFillRect(fb, 0, h - 6, w, 6, 0x07FFU);
        LCD_FrameDrawText(fb, 12, 28, "TFT SELF TEST", 0xFFFFU, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 12, 52, "AUTO START ACTIVE", 0x07E0U, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 12, 76, "COLORS / EDGE / AA", 0xFFE0U, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 12, 100, "ANIMATION FPS", 0x07FFU, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 12, 124, "DBUF / SPI DMA", 0xF81FU, 0x0000U, 1U);
        (void)snprintf(line, sizeof(line), "%ux%u  ST7789",
                       (unsigned int)LCD_GetWidth(), (unsigned int)LCD_GetHeight());
        LCD_FrameDrawText(fb, 12, 154, line, 0xBDF7U, 0x0000U, 1U);
        break;
    }
    case APP_LCD_TEST_STAGE_BLACK:
        LCD_FrameClear(fb, 0x0000U);
        break;
    case APP_LCD_TEST_STAGE_WHITE:
        LCD_FrameClear(fb, 0xFFFFU);
        break;
    case APP_LCD_TEST_STAGE_RED:
        LCD_FrameClear(fb, 0xF800U);
        break;
    case APP_LCD_TEST_STAGE_GREEN:
        LCD_FrameClear(fb, 0x07E0U);
        break;
    case APP_LCD_TEST_STAGE_BLUE:
        LCD_FrameClear(fb, 0x001FU);
        break;
    case APP_LCD_TEST_STAGE_COLOR_BARS: {
        static const uint16_t bars[8] = {
            0xFFFFU, 0xFFE0U, 0x07FFU, 0x07E0U, 0xF81FU, 0xF800U, 0x001FU, 0x0000U
        };
        /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
        uint32_t i;
        for (i = 0U; i < 8U; ++i) {
            /* 局部变量：`x0`：当前彩条分段的左边界 X 坐标，单位像素。 */
            int32_t x0 = (int32_t)(((uint32_t)i * (uint32_t)w) / 8U);
            /* 局部变量：`x1`：当前彩条分段的右侧尾后 X 边界，`x1 - x0` 即本段宽度，单位像素。 */
            int32_t x1 = (int32_t)((((uint32_t)i + 1U) * (uint32_t)w) / 8U);
            LCD_FrameFillRect(fb, x0, 0, x1 - x0, h, bars[i]);
        }
        break;
    }
    case APP_LCD_TEST_STAGE_RGB_RAMPS:
        LCD_FrameClear(fb, 0x0000U);
        for (x = 0; x < w; ++x) {
            /* 局部变量：`v`：当前 X 坐标映射得到的 0..255 渐变强度，用于生成 LCD 灰阶/彩色渐变测试图。 */
            uint32_t v = (w > 1) ? ((uint32_t)x * 255U) / (uint32_t)(w - 1) : 0U;
            /* 局部变量：`y0`：RGB 渐变测试图第一条色带的顶部 Y 坐标，固定从屏幕顶端开始。 */
            int32_t y0 = 0;
            /* 局部变量：`y1`：RGB 渐变测试图第一、第二色带的分界 Y 坐标，即屏幕高度的 1/4。 */
            int32_t y1 = h / 4;
            /* 局部变量：`y2`：RGB 渐变测试图第二、第三色带的分界 Y 坐标，即屏幕高度的 1/2。 */
            int32_t y2 = h / 2;
            /* 局部变量：`y3`：LCD 测试画面高度的四分之三位置，单位像素；用于划分测试图案区域。 */
            int32_t y3 = (h * 3) / 4;
            LCD_FrameFillRect(fb, x, y0, 1, y1 - y0, LCD_RGB888To565(v << 16U));
            LCD_FrameFillRect(fb, x, y1, 1, y2 - y1, LCD_RGB888To565(v << 8U));
            LCD_FrameFillRect(fb, x, y2, 1, y3 - y2, LCD_RGB888To565(v));
            LCD_FrameFillRect(fb, x, y3, 1, h - y3, LCD_RGB888To565((v << 16U) | (v << 8U) | v));
        }
        break;
    case APP_LCD_TEST_STAGE_GEOMETRY:
        LCD_FrameClear(fb, 0x0000U);
        /* 精确贴住逻辑画布外沿的边框用于验证 ST7789 窗口偏移、裁切和逻辑尺寸是否完全一致。 */
        LCD_FrameFillRect(fb, 0, 0, w, 1, 0xFFFFU);
        LCD_FrameFillRect(fb, 0, h - 1, w, 1, 0xFFFFU);
        LCD_FrameFillRect(fb, 0, 0, 1, h, 0xFFFFU);
        LCD_FrameFillRect(fb, w - 1, 0, 1, h, 0xFFFFU);
        /* 四个角使用不同颜色，能够一眼暴露 MADCTL 方向、镜像或行列交换配置错误。 */
        LCD_FrameFillRect(fb, 1, 1, 16, 16, 0xF800U);          /* 左上角：红色。 */
        LCD_FrameFillRect(fb, w - 17, 1, 16, 16, 0x07E0U);     /* 右上角：绿色。 */
        LCD_FrameFillRect(fb, 1, h - 17, 16, 16, 0x001FU);     /* 左下角：蓝色。 */
        LCD_FrameFillRect(fb, w - 17, h - 17, 16, 16, 0xFFE0U);/* 右下角：黄色。 */
        LCD_FrameDrawText(fb, 22, 3, "TL RED / TR GREEN", 0xFFFFU, 0x0000U, 0U);
        LCD_FrameDrawText(fb, 22, h - 15, "BL BLUE / BR YEL", 0xFFFFU, 0x0000U, 0U);
        LCD_FrameDrawLineAA(fb, 2, 24, w - 3, h - 25, 0x07FFU);
        LCD_FrameDrawLineAA(fb, w - 3, 24, 2, h - 25, 0xF81FU);
        /* 故意绘制部分越界的图元，用来覆盖负坐标、右边界和下边界的裁剪路径。 */
        LCD_FrameFillRect(fb, -18, h / 2 - 3, 36, 6, 0xFFE0U);
        LCD_FrameFillRect(fb, w - 18, h / 2 - 3, 36, 6, 0x07FFU);
        LCD_FrameDrawLine(fb, -24, h / 3, w + 23, h / 3, 0xF800U);
        LCD_FrameDrawLine(fb, w / 3, -24, w / 3, h + 23, 0x07E0U);
        break;
    case APP_LCD_TEST_STAGE_CHECKER_1PX:
        for (y = 0; y < h; ++y) {
            for (x = 0; x < w; ++x) {
                LCD_FramePutPixel(fb, x, y, (((uint32_t)x ^ (uint32_t)y) & 1U) ? 0xFFFFU : 0x0000U);
            }
        }
        break;
    case APP_LCD_TEST_STAGE_TEXT_AA:
        LCD_FrameClear(fb, 0x0841U);
        LCD_FrameDrawText(fb, 4, 4, "TFT TEXT + AA", 0xFFFFU, 0x0841U, 1U);
        LCD_FrameDrawText(fb, 4, 24, "!\"#$%&'()*+,-./0123456789", 0xFFE0U, 0x0841U, 0U);
        LCD_FrameDrawText(fb, 4, 42, ":;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ", 0x07FFU, 0x0841U, 0U);
        LCD_FrameDrawText(fb, 4, 60, "[\\]^_`abcdefghijklmnopqrstuvwxyz", 0xF81FU, 0x0841U, 0U);
        LCD_FrameDrawText(fb, 4, 78, "{|}~ opaque/transparent", 0x07E0U, 0x0000U, 1U);
        for (y = 104; y < h - 16; y += 18) {
            LCD_FrameDrawLineAA(fb, 3, y, w - 4, y + ((y / 18) & 1 ? 13 : -13), 0xFFFFU);
        }
        LCD_FrameDrawLineAA(fb, 3, h - 4, w - 4, 100, 0xFFE0U);
        break;
    case APP_LCD_TEST_STAGE_WIRE_OWNER: {
        /* 局部变量：`bands`：LCD 色带测试使用的 6 个 RGB565 基准色常量；静态只读，覆盖红绿蓝青紫黄。 */
        static const uint16_t bands[6] = {0xF800U,0x07E0U,0x001FU,0x07FFU,0xF81FU,0xFFE0U};
        /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
        uint32_t i;
        for (i = 0U; i < 6U; ++i) {
            /* 局部变量：`y0`：当前线序所有权测试色带的顶部 Y 坐标，单位像素。 */
            int32_t y0 = (int32_t)(((uint32_t)i * (uint32_t)h) / 6U);
            /* 局部变量：`y1`：当前线序所有权测试色带的底部尾后 Y 边界，`y1 - y0` 即本色带高度。 */
            int32_t y1 = (int32_t)((((uint32_t)i + 1U) * (uint32_t)h) / 6U);
            LCD_FrameFillRect(fb, 0, y0, w, y1 - y0, bands[i]);
        }
        LCD_FrameFillRect(fb, 6, h / 2 - 15, w - 12, 30, 0x0000U);
        LCD_FrameDrawText(fb, 12, h / 2 - 9, "WIRE API / OWNER", 0xFFFFU, 0x0000U, 1U);
        break;
    }
    case APP_LCD_TEST_STAGE_ANIMATION_FPS: {
        /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
        char line[40];
        /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
        uint32_t now = HAL_GetTick();
        /* 局部变量：`t`：当前测试动画自 FPS 采样起点以来的经过时间，单位毫秒；用于驱动移动图形位置。 */
        uint32_t t = now - s_lcd_test.fps_started_ms;
        /* 局部变量：`box`：移动测试方块边长，单位像素；根据当前帧缓冲宽度选择适合的视觉尺寸。 */
        int32_t box = (w >= 200) ? 34 : 24;
        /* 局部变量：`span_x`：移动方块左上角在 X 方向允许往返的最大位移，单位像素。 */
        int32_t span_x = w - box - 4;
        /* 局部变量：`span_y`：移动方块左上角在 Y 方向允许往返的最大位移，单位像素。 */
        int32_t span_y = h - box - 70;
        /* 局部变量：`period_x`：X 方向三角波往返一个完整周期所需的位置步数，等于 `2 * span_x`。 */
        uint32_t period_x;
        /* 局部变量：`period_y`：Y 方向三角波往返一个完整周期所需的位置步数，等于 `2 * span_y`。 */
        uint32_t period_y;
        /* 局部变量：`px`：由时间 `t` 映射得到的 X 方向三角波位移，折返后范围为 `0..span_x`，单位像素。 */
        uint32_t px;
        /* 局部变量：`py`：由时间 `t` 映射得到的 Y 方向三角波位移，折返后范围为 `0..span_y`，单位像素。 */
        uint32_t py;
        /* 局部变量：`moving`：移动测试方块的 RGB565 颜色；按帧序号在两种高对比色之间交替，便于观察撕裂/丢帧。 */
        uint16_t moving = (sequence & 1U) ? 0x07FFU : 0xFFE0U;

        if (span_x < 1) span_x = 1;
        if (span_y < 1) span_y = 1;
        period_x = (uint32_t)span_x * 2U;
        period_y = (uint32_t)span_y * 2U;
        px = (t / 3U) % period_x;
        py = (t / 5U) % period_y;
        if (px > (uint32_t)span_x) px = period_x - px;
        if (py > (uint32_t)span_y) py = period_y - py;

        LCD_FrameClear(fb, 0x0000U);
        for (x = 0; x < w; x += 20) LCD_FrameDrawLine(fb, x, 40, x, h - 1, 0x1082U);
        for (y = 40; y < h; y += 20) LCD_FrameDrawLine(fb, 0, y, w - 1, y, 0x1082U);

        LCD_FrameFillRect(fb, 2 + (int32_t)px, 42 + (int32_t)py, box, box, moving);
        LCD_FrameFillRect(fb, 7 + (int32_t)((t / 7U) % (uint32_t)(w > 20 ? w - 20 : 1)),
                          h - 16, 12, 6, 0xF81FU);
        LCD_FrameDrawLineAA(fb, 0, 42 + (int32_t)((t / 4U) % (uint32_t)(h > 44 ? h - 44 : 1)),
                            w - 1, h - 1 - (int32_t)((t / 6U) % (uint32_t)(h > 1 ? h - 1 : 1)),
                            0x07E0U);

        LCD_FrameFillRect(fb, 0, 0, w, 38, 0x0000U);
        LCD_FrameDrawText(fb, 4, 3, "ANIMATION / FPS", 0xFFFFU, 0x0000U, 1U);
        (void)snprintf(line, sizeof(line), "NOW %lu.%lu  AVG %lu.%lu",
                       (unsigned long)(s_lcd_test.fps_current_x10 / 10U),
                       (unsigned long)(s_lcd_test.fps_current_x10 % 10U),
                       (unsigned long)(s_lcd_test.fps_avg_x10 / 10U),
                       (unsigned long)(s_lcd_test.fps_avg_x10 % 10U));
        LCD_FrameDrawText(fb, 4, 19, line, 0x07FFU, 0x0000U, 1U);
        break;
    }
    case APP_LCD_TEST_STAGE_STRESS: {
        /* 局部变量：`a`：棋盘格测试的第一种 RGB565 颜色；按帧序号交替颜色组合。 */
        uint16_t a = (sequence & 1U) ? 0xF800U : 0x001FU;
        /* 局部变量：`b`：棋盘格测试的第二种 RGB565 颜色；与 `a` 组合形成可辨识的运动图案。 */
        uint16_t b = (sequence & 1U) ? 0x07E0U : 0xFFFFU;
        /* 局部变量：`tile`：LCD 棋盘格测试的单格边长，单位像素。 */
        int32_t tile = 16;
        for (y = 0; y < h; y += tile) {
            for (x = 0; x < w; x += tile) {
                /* 局部变量：`c`：当前棋盘格单元实际采用的逻辑 RGB565 颜色；由格子坐标与帧序号奇偶交替选择 `a` 或 `b`。 */
                uint16_t c = ((((x / tile) + (y / tile) + (int32_t)sequence) & 1) != 0) ? a : b;
                LCD_FrameFillRect(fb, x, y, tile, tile, c);
            }
        }
        /* 每帧移动一个像素标记，使压力测试中的陈旧帧、重复帧或未更新帧能够被肉眼直接发现。 */
        x = (int32_t)((sequence * 7U) % (uint32_t)w);
        LCD_FrameFillRect(fb, x, 0, 1, h, 0x0000U);
        break;
    }
    case APP_LCD_TEST_STAGE_SUMMARY: {
        /* 局部变量：`line`：用于状态/标题格式化的本地字符缓冲区；函数返回后内容不再有效。 */
        char line[32];
        LCD_FrameClear(fb, 0x0000U);
        LCD_FrameDrawText(fb, 10, 18, "LCD TX/DMA PASS", 0x07E0U, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 10, 42, "VISUAL CHECK:", 0xFFFFU, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 10, 60, "COLORS / EDGES", 0xFFE0U, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 10, 78, "CHECKER / TEXT / AA", 0x07FFU, 0x0000U, 1U);
        (void)snprintf(line, sizeof(line), "FPS AVG %lu.%lu",
                       (unsigned long)(s_lcd_test.fps_avg_x10 / 10U),
                       (unsigned long)(s_lcd_test.fps_avg_x10 % 10U));
        LCD_FrameDrawText(fb, 10, 96, line, 0x07FFU, 0x0000U, 1U);
        (void)snprintf(line, sizeof(line), "STRESS %lu FRAMES", (unsigned long)s_lcd_test.stress_completed);
        LCD_FrameDrawText(fb, 10, 114, line, 0xF81FU, 0x0000U, 1U);
        LCD_FrameDrawText(fb, 10, 138, "UART: [LCDTEST] PASS", 0xBDF7U, 0x0000U, 1U);
        break;
    }
    default:
        LCD_FrameClear(fb, 0xF800U);
        break;
    }
}

/** 恢复被 TFT 测试暂停的页面/摄像头；只在 LCD 事务已完全释放后调用。 */
static void app_lcd_test_restore(void)
{
    /* 局部变量：`restart_camera`：进入 LCD 独占测试前摄像头是否正在连续采集的快照；测试退出后据此决定是否恢复摄像头。 */
    uint8_t restart_camera = s_lcd_test.camera_was_streaming;
    memset(&s_lcd_test, 0, sizeof(s_lcd_test));
    s_prepared = 0U;
    s_static_page_sent = 0U;
    s_static_page_inflight = 0U;
    s_static_submit_frame_count = 0U;
    s_page_started_ms = HAL_GetTick();
    if (restart_camera && s_camera_ready && s_page == APP_PAGE_CAMERA && !OV2640_IsStreaming())
        (void)OV2640_StartStreaming();
}

/** FAIL/CANCEL 先进入搬运状态；如果旧帧还在 DMA，绝不立即让普通页面重新写它。
 * @param failed 非零表示测试失败；0 表示主动取消/正常收尾。
 * @param reason UART 诊断原因字符串；只在本次调用中读取，不保存。
 */
static void app_lcd_test_end(uint8_t failed, const char *reason)
{
    if (!s_lcd_test.active || s_lcd_test.ending) return;
    s_lcd_test.ending = 1U;
    s_prepared = 0U;
    if (failed) {
        BSP_Printf("[LCDTEST] FAIL %s stage=%s stress=%lu/%lu last=%u errors=%lu\r\n",
                   reason, app_lcd_test_stage_name(s_lcd_test.stage),
                   (unsigned long)s_lcd_test.stress_completed,
                   (unsigned long)s_lcd_test.target_stress_frames,
                   (unsigned int)LCD_GetLastError(), (unsigned long)LCD_GetErrorCount());
    } else if (reason != NULL) {
        BSP_Printf("[LCDTEST] CANCEL %s\r\n", reason);
    }
    if (!LCD_IsBusy()) app_lcd_test_restore();
}

/**
 * @brief 取消当前协作式 TFT 自检，并复用统一结束路径恢复正常页面状态。
 * @param reason 可打印的取消原因；允许 NULL。
 * @details 只改变自检状态，不强制中止已经在途的 SPI DMA；真正帧缓冲释放仍由 LCD 驱动状态机负责。
 */
static void app_lcd_test_cancel(const char *reason)
{
    app_lcd_test_end(0U, reason);
}

/** 启动 TFT 测试公共入口；若已有旧页面 DMA，只搬运，不强制中止。
 * @param first_stage TFT 自检开始阶段，通常为 BANNER 或 ANIMATION_FPS。
 * @param stress_frames DMA/双缓冲压力阶段需要成功完成的整帧数量；0 表示跳过压力阶段。
 * @param fps_seconds 动画 FPS 测量窗口，单位秒。
 * @param fps_only 非零只运行 FPS+摘要阶段；0 运行完整 TFT 自检流程。
 */
static uint8_t app_lcd_test_begin(uint8_t first_stage, uint32_t stress_frames,
                                  uint32_t fps_seconds, uint8_t fps_only)
{
    if (!LCD_IsInitialized()) {
        BSP_Printf("[LCDTEST] FAIL LCD not initialized\r\n");
        return 0U;
    }
    if (s_lcd_test.active) {
        BSP_Printf("[LCDTEST] already active; use 'lcd test stop' or 'lcd fps stop' first\r\n");
        return 0U;
    }
    if (fps_seconds < 1U || fps_seconds > APP_LCD_TEST_MAX_FPS_SECONDS) {
        BSP_Printf("[LCDTEST] FPS seconds must be 1..%u\r\n", (unsigned int)APP_LCD_TEST_MAX_FPS_SECONDS);
        return 0U;
    }
    if (!fps_only && (stress_frames < 1U || stress_frames > APP_LCD_TEST_MAX_STRESS_FRAMES)) {
        BSP_Printf("[LCDTEST] usage: lcd test [1..%u]\r\n", (unsigned int)APP_LCD_TEST_MAX_STRESS_FRAMES);
        return 0U;
    }

    if (s_camera_test.active) {
        s_camera_test.active = 0U;
        BSP_Printf("[CAMTEST] CANCEL lcd test started\r\n");
    }
    if (LVGL_Benchmark_IsActive()) LVGL_Benchmark_Stop();
    memset(&s_lcd_test, 0, sizeof(s_lcd_test));
    s_lcd_test.active = 1U;
    s_lcd_test.stage = first_stage;
    s_lcd_test.target_stress_frames = stress_frames;
    s_lcd_test.target_fps_ms = fps_seconds * 1000U;
    s_lcd_test.fps_only = fps_only;
    s_lcd_test.camera_was_streaming = (uint8_t)(OV2640_IsStreaming() ? 1U : 0U);
    if (s_lcd_test.camera_was_streaming) OV2640_StopStreaming();

    /* 丢弃仍只属于 CPU、尚未提交的旧页面内容；已经被 LCD 驱动接受的 DMA 事务故意不强行中止，让其按所有权协议安全排空。 */
    s_prepared = 0U;
    s_static_page_sent = 0U;
    s_static_page_inflight = 0U;
    return 1U;
}

/** 启动完整 TFT 自检：视觉图案 + 动画 FPS + 双缓冲/DMA 压力。
 * @param stress_frames DMA/双缓冲压力阶段需要成功完成的整帧数量；0 表示跳过压力阶段。
 */
static void app_lcd_test_start(uint32_t stress_frames)
{
    if (!app_lcd_test_begin(APP_LCD_TEST_STAGE_BANNER, stress_frames,
                            APP_LCD_TEST_DEFAULT_FPS_SECONDS, 0U)) return;
    BSP_Printf("[LCDTEST] START visual+clip+orientation+wire-owner+FPS+DBUF/DMA stress=%lu fps=%us; Camera paused=%u\r\n",
               (unsigned long)stress_frames, (unsigned int)APP_LCD_TEST_DEFAULT_FPS_SECONDS,
               s_lcd_test.camera_was_streaming);
    BSP_Printf("[LCDTEST] NOTE panel is TX-only: transport/ownership/FPS are automatic; colors/edges/checker require visual inspection\r\n");
}

/** 独立动画/FPS 测试，可用于长时间观察实际已显示 FPS 与撕裂/卡顿。
 * @param seconds FPS 测量持续时间，单位秒，命令层已限制为 1..120。
 */
static void app_lcd_fps_test_start(uint32_t seconds)
{
    if (!app_lcd_test_begin(APP_LCD_TEST_STAGE_ANIMATION_FPS, 0U, seconds, 1U)) return;
    BSP_Printf("[LCDFPS] START duration=%lus resolution=%ux%u full-frame DBUF/DMA\r\n",
               (unsigned long)seconds, (unsigned int)LCD_GetWidth(), (unsigned int)LCD_GetHeight());
}

/** 把当前已准备测试帧通过正式 LCD 事务提交；线序-所有者阶段额外验证所有者可见性。 */
static void app_lcd_test_try_submit(void)
{
    /* 局部变量：`fb`：当前 LCD 自检准备提交的内部帧缓冲地址；由 `LCD_GetFrameBuffer(index)` 借用，所有权仍归 LCD 驱动。 */
    uint16_t *fb;
    /* 局部变量：`accepted`：当前提交/认领请求是否被底层驱动接受的布尔结果。 */
    uint8_t accepted;
    /* 局部变量：`via_wire`：本帧是否通过线序帧缓冲异步流水线提交的标志；用于区分不同提交路径的统计和重试语义。 */
    uint8_t via_wire;
    /* 局部变量：`index`：当前数组/帧/场景下标；进入数组前应已经过范围约束。 */
    uint8_t index;

    if (!s_lcd_test.active || s_lcd_test.ending || !s_prepared || LCD_IsBusy()) return;
    index = s_draw_index;
    fb = LCD_GetFrameBuffer(index);
    if (fb == NULL) {
        app_lcd_test_end(1U, "framebuffer-null");
        return;
    }

    via_wire = (uint8_t)(s_lcd_test.stage == APP_LCD_TEST_STAGE_WIRE_OWNER);
    s_lcd_test.submit_presented = LCD_GetPresentedFrameCount();
    if (via_wire)
        accepted = LCD_TryPresentWireRGB565Frame(fb, APP_LCD_TEST_FRAME_BYTES);
    else
        accepted = LCD_TryPresentFrameBuffer(index);

    if (!accepted) {
        if (LCD_GetErrorCount() != s_lcd_test.base_errors) app_lcd_test_end(1U, "submit-error");
        return;
    }

    /* 该断言专门回归旧版 0xFE 外部所有者与内部帧缓冲别名冲突问题，防止私有双缓冲被错误当成外部帧。 */
    if (via_wire && !LCD_IsFrameBufferInUse(index)) {
        app_lcd_test_end(1U, "wire-owner-alias");
        return;
    }

    s_lcd_test.waiting_completion = 1U;
    s_lcd_test.submit_ms = HAL_GetTick();
    ++s_lcd_test.submitted_frames;
    if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS) ++s_lcd_test.fps_submitted;
    if (s_lcd_test.stage == APP_LCD_TEST_STAGE_STRESS) ++s_lcd_test.stress_submitted;
    s_prepared = 0U;
    s_draw_index ^= 1U;
}

/**
 * @brief 非阻塞 TFT 自检状态机。
 * @details 静态图案逐帧显示；压力阶段会在当前像素 DMA 期间预画另一块帧缓冲，
 * 真实覆盖可缓存 SDRAM 写回、双缓冲区所有权、整帧 65504-字节分块传输与连续事务。
 */
static void app_lcd_test_display_service(void)
{
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now = HAL_GetTick();
    /* 局部变量：`presented`：本轮显示服务读取到的累计已呈现帧数量，用于判断上一提交是否已经真正上屏。 */
    uint32_t presented;
    /* 局部变量：`fb`：LCD 自检当前绘制目标帧缓冲；仅在确认该槽未被 SPI DMA 占用后借用，提交成功后立刻归还所有权。 */
    uint16_t *fb;

    if (!s_lcd_test.active) return;
    if (s_lcd_test.ending) {
        if (!LCD_IsBusy()) app_lcd_test_restore();
        return;
    }

    if (!s_lcd_test.armed) {
        if (LCD_IsBusy()) return;
        s_lcd_test.base_errors = LCD_GetErrorCount();
        s_lcd_test.base_presented = LCD_GetPresentedFrameCount();
        s_lcd_test.started_ms = now;
        s_lcd_test.armed = 1U;
        BSP_Printf("[LCDTEST] ARMED baseFrames=%lu baseErrors=%lu\r\n",
                   (unsigned long)s_lcd_test.base_presented, (unsigned long)s_lcd_test.base_errors);
    }

    if (LCD_GetErrorCount() != s_lcd_test.base_errors) {
        app_lcd_test_end(1U, "lcd-error-counter-changed");
        return;
    }

    if (s_lcd_test.waiting_completion) {
        presented = LCD_GetPresentedFrameCount();
        if (presented != s_lcd_test.submit_presented) {
            if ((uint32_t)(presented - s_lcd_test.submit_presented) != 1U) {
                app_lcd_test_end(1U, "present-counter-jump");
                return;
            }
            s_lcd_test.waiting_completion = 0U;

            if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS) {
                ++s_lcd_test.fps_completed;
                app_lcd_test_fps_sample(now);
                if ((now - s_lcd_test.fps_started_ms) >= s_lcd_test.target_fps_ms) {
                    /* 局部变量：`elapsed`：LCD 动画 FPS 阶段的实际总运行毫秒数，用于最终平均帧率计算。 */
                    uint32_t elapsed = now - s_lcd_test.fps_started_ms;
                    s_prepared = 0U; /* 丢弃仅在 CPU 侧预绘、尚未移交给 LCD 的动画帧。 */
                    if (elapsed != 0U) {
                        s_lcd_test.fps_avg_x10 =
                            (uint32_t)(((uint64_t)s_lcd_test.fps_completed * 10000ULL +
                                        elapsed / 2U) / elapsed);
                    }
                    BSP_Printf("[LCDFPS] RESULT frames=%lu elapsed=%lums avg=%lu.%lu current=%lu.%lu min=%lu.%lu max=%lu.%lu\r\n",
                               (unsigned long)s_lcd_test.fps_completed, (unsigned long)elapsed,
                               (unsigned long)(s_lcd_test.fps_avg_x10 / 10U),
                               (unsigned long)(s_lcd_test.fps_avg_x10 % 10U),
                               (unsigned long)(s_lcd_test.fps_current_x10 / 10U),
                               (unsigned long)(s_lcd_test.fps_current_x10 % 10U),
                               (unsigned long)(s_lcd_test.fps_min_x10 / 10U),
                               (unsigned long)(s_lcd_test.fps_min_x10 % 10U),
                               (unsigned long)(s_lcd_test.fps_max_x10 / 10U),
                               (unsigned long)(s_lcd_test.fps_max_x10 % 10U));
                    /* 切换到下一阶段前让最后一帧动画继续可见一小段时间，便于人工确认结束画面。 */
                    s_lcd_test.stage_visible = 1U;
                    s_lcd_test.visible_since_ms = now;
                }
            } else if (s_lcd_test.stage == APP_LCD_TEST_STAGE_STRESS) {
                ++s_lcd_test.stress_completed;
                if (s_lcd_test.stress_completed >= s_lcd_test.target_stress_frames) {
                    s_prepared = 0U;
                    s_lcd_test.stage = APP_LCD_TEST_STAGE_SUMMARY;
                    s_lcd_test.stage_announced = 0U;
                }
            } else {
                s_lcd_test.stage_visible = 1U;
                s_lcd_test.visible_since_ms = now;
            }
        } else {
            if (!LCD_IsBusy()) {
                app_lcd_test_end(1U, "transaction-ended-without-present");
                return;
            }
            if ((now - s_lcd_test.submit_ms) > APP_LCD_TEST_FRAME_TIMEOUT_MS) {
                app_lcd_test_end(1U, "frame-timeout");
                return;
            }

            /* FPS 与压力阶段都会在较长的像素 DMA 期间预先渲染另一块空闲帧缓冲。
             * 这正是正式产品使用的双缓冲所有权路径，因此测到的是“CPU 渲染 + D-缓存写回 + SPI DMA”
             * 的端到端真实吞吐，而不是脱离实际显示链的人造计时器结果。 */
            if (!s_prepared && LCD_IsPixelTransferActive() &&
                !LCD_IsFrameBufferInUse(s_draw_index)) {
                /* 局部变量：`may_prefetch`：当前时刻是否允许提前渲染下一帧的布尔条件；只有帧缓冲/队列所有权安全时才置 1。 */
                uint8_t may_prefetch = 0U;
                /* 局部变量：`sequence`：当前帧/事务的单调递增序号，用于判断新旧数据和调试丢帧。 */
                uint32_t sequence = 0U;
                if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS &&
                    (now - s_lcd_test.fps_started_ms) < s_lcd_test.target_fps_ms) {
                    may_prefetch = 1U;
                    sequence = s_lcd_test.fps_submitted;
                } else if (s_lcd_test.stage == APP_LCD_TEST_STAGE_STRESS &&
                           s_lcd_test.stress_submitted < s_lcd_test.target_stress_frames) {
                    may_prefetch = 1U;
                    sequence = s_lcd_test.stress_submitted;
                }
                if (may_prefetch) {
                    fb = LCD_GetFrameBuffer(s_draw_index);
                    if (fb != NULL) {
                        app_lcd_test_render(fb, s_lcd_test.stage, sequence);
                        s_prepared = 1U;
                    }
                }
            }
            return;
        }
    }

    if (s_lcd_test.stage_visible) {
        /* 局部变量：`dwell`：当前超时、驻留或运行时长，单位毫秒；用于本次状态机时间判断。 */
        uint32_t dwell;
        if (s_lcd_test.stage == APP_LCD_TEST_STAGE_SUMMARY) dwell = APP_LCD_TEST_SUMMARY_MS;
        else if (s_lcd_test.stage == APP_LCD_TEST_STAGE_BANNER) dwell = APP_LCD_TEST_BANNER_MS;
        else dwell = APP_LCD_TEST_DWELL_MS;
        if ((now - s_lcd_test.visible_since_ms) < dwell) return;
        s_lcd_test.stage_visible = 0U;
        if (s_lcd_test.stage == APP_LCD_TEST_STAGE_SUMMARY) {
            /* 局部变量：`delivered`：LCD 测试开始以来真正完成呈现的帧数增量，用于 FPS 和流水线闭环检查。 */
            uint32_t delivered = LCD_GetPresentedFrameCount() - s_lcd_test.base_presented;
            /* 局部变量：`elapsed`：整套 LCD 自检从启动到 summary 完成的总毫秒数，仅用于最终结果日志。 */
            uint32_t elapsed = now - s_lcd_test.started_ms;
            if (delivered != s_lcd_test.submitted_frames) {
                app_lcd_test_end(1U, "final-frame-count-mismatch");
                return;
            }
            BSP_Printf("[LCDTEST] PASS transport/ownership frames=%lu fps=%lu.%lu stress=%lu errors=0 elapsed=%lums; VISUAL CHECK REQUIRED\r\n",
                       (unsigned long)delivered,
                       (unsigned long)(s_lcd_test.fps_avg_x10 / 10U),
                       (unsigned long)(s_lcd_test.fps_avg_x10 % 10U),
                       (unsigned long)s_lcd_test.stress_completed,
                       (unsigned long)elapsed);
            /* 成功路径此处已经没有新的显示事务；摘要页保持可见后即可立即恢复测试前的摄像头/页面状态。 */
            app_lcd_test_restore();
            return;
        }
        if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS && s_lcd_test.fps_only)
            s_lcd_test.stage = APP_LCD_TEST_STAGE_SUMMARY;
        else
            ++s_lcd_test.stage;
        s_lcd_test.stage_announced = 0U;
    }

    if (s_lcd_test.stage >= APP_LCD_TEST_STAGE_COUNT) {
        app_lcd_test_end(1U, "invalid-stage");
        return;
    }

    if (!s_lcd_test.stage_announced) {
        BSP_Printf("[LCDTEST] STAGE %u/%u %s\r\n",
                   (unsigned int)(s_lcd_test.stage + 1U), (unsigned int)APP_LCD_TEST_STAGE_COUNT,
                   app_lcd_test_stage_name(s_lcd_test.stage));
        if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS) {
            s_lcd_test.fps_started_ms = now;
            s_lcd_test.fps_sample_ms = now;
            s_lcd_test.fps_sample_frames = 0U;
            s_lcd_test.fps_submitted = 0U;
            s_lcd_test.fps_completed = 0U;
            s_lcd_test.fps_current_x10 = 0U;
            s_lcd_test.fps_avg_x10 = 0U;
            s_lcd_test.fps_min_x10 = 0U;
            s_lcd_test.fps_max_x10 = 0U;
            s_lcd_test.fps_samples = 0U;
            BSP_Printf("[LCDFPS] measuring presented frames for %lums\r\n",
                       (unsigned long)s_lcd_test.target_fps_ms);
        }
        s_lcd_test.stage_announced = 1U;
    }

    /* 如果上一段像素 DMA 期间已经预绘好下一帧 FPS/压力图像，则此处优先提交，不重复渲染。 */
    if (s_prepared) {
        app_lcd_test_try_submit();
        return;
    }

    if (s_lcd_test.stage == APP_LCD_TEST_STAGE_STRESS &&
        s_lcd_test.stress_submitted >= s_lcd_test.target_stress_frames) return;
    if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS &&
        (now - s_lcd_test.fps_started_ms) >= s_lcd_test.target_fps_ms &&
        s_lcd_test.fps_completed != 0U) return;
    if (LCD_IsBusy()) return;
    if (LCD_IsFrameBufferInUse(s_draw_index)) return;

    fb = LCD_GetFrameBuffer(s_draw_index);
    if (fb == NULL) {
        app_lcd_test_end(1U, "framebuffer-null");
        return;
    }
    {
        /* 局部变量：`sequence`：当前帧/事务的单调递增序号，用于判断新旧数据和调试丢帧。 */
        uint32_t sequence = 0U;
        if (s_lcd_test.stage == APP_LCD_TEST_STAGE_ANIMATION_FPS)
            sequence = s_lcd_test.fps_submitted;
        else if (s_lcd_test.stage == APP_LCD_TEST_STAGE_STRESS)
            sequence = s_lcd_test.stress_submitted;
        app_lcd_test_render(fb, s_lcd_test.stage, sequence);
    }
    s_prepared = 1U;
    app_lcd_test_try_submit();
}

/**
 * @brief 切换逻辑页面，并重置“上一页尚未提交/尚未确认显示”的应用层侧状态。
 *
 * @details 页面切换只改变应用层的逻辑状态，不会强行中止正在由 LCD DMA 发送的旧帧。
 * `s_prepared` 被清零意味着旧页面在 CPU 侧画好但还没有交给驱动的结果可以直接丢弃；
 * 已经被 LCD 驱动接受的帧缓冲仍由其所有权状态机安全完成并释放。
 * manual!=0 时同时关闭自动轮播，符合串口 `page N` 命令的“人工接管”语义。

 * @param page 目标 `AppPage` 编号；越界请求被忽略。
 * @param manual 非零表示串口/人工选择并关闭自动轮播，0 表示内部自动切换。
 */
static void app_select_page(uint8_t page, uint8_t manual)
{
    /* 局部变量：`old_page`：修改前/上一轮状态快照，用于计算差值或在失败路径恢复。 */
    uint8_t old_page = s_page;
    if (page >= APP_PAGE_COUNT) return;
    if (!app_page_available(page)) return;
    if (LVGL_Benchmark_IsActive() && page != APP_PAGE_LVGL) LVGL_Benchmark_Stop();
    if (s_lcd_test.active) {
        /* 如果正在离开摄像头页，自检收尾阶段不得在新页面选择过程中重新启动采集；
         * 若仍停留在同一摄像头页或用户手动重新选择该页，则允许在旧显示事务排空后恢复采集。 */
        if (old_page == APP_PAGE_CAMERA && page != APP_PAGE_CAMERA) s_lcd_test.camera_was_streaming = 0U;
        app_lcd_test_cancel("page changed");
    }
    if (old_page == APP_PAGE_CAMERA && page != APP_PAGE_CAMERA) {
        if (OV2640_IsStreaming()) OV2640_StopStreaming();
        if (s_camera_test.active) {
            s_camera_test.active = 0U;
            BSP_Printf("[CAMTEST] CANCEL page changed\r\n");
        }
    }
    s_page = page;
    s_page_started_ms = HAL_GetTick();
    s_prepared = 0U;
    s_static_page_sent = 0U;
    s_static_page_inflight = 0U;
    if (page == APP_PAGE_CAMERA && old_page != APP_PAGE_CAMERA && s_camera_ready) {
        (void)OV2640_StartStreaming();
    }
    if (manual) s_auto_pages = 0U;
}

/**
 * @brief 根据 HAL_GetTick() 推进自动页面轮播，不把动画速度绑定到实际 FPS。
 *
 * @details 系统信息页页停留时间和演示页停留时间独立配置。比较使用 unsigned 32位差值，
 * 因而 HAL tick 自然回绕时仍能正确工作。自动轮播到最后一页后回到第一张信号页，
 * 而不是反复显示系统信息页页，从而让演示循环更连续。
 */
static void app_page_timer_service(void)
{
    /* 局部变量：`now`：本轮读取的系统 Tick/时间快照；同一逻辑阶段复用该值避免前后读数漂移。 */
    uint32_t now = HAL_GetTick();
    /* 局部变量：`dwell`：当前超时、驻留或运行时长，单位毫秒；用于本次状态机时间判断。 */
    uint32_t dwell;
    /* 局部变量：`next`：状态机/链表/队列下一位置或下一对象临时值。 */
    uint8_t next;

    if (!s_auto_pages) return;
    if (s_page == APP_PAGE_INFO) dwell = APP_INFO_PAGE_MS;
    else if (s_page == APP_PAGE_CAMERA) dwell = APP_CAMERA_PAGE_MS;
    else dwell = APP_DEMO_PAGE_MS;
    if ((now - s_page_started_ms) < dwell) return;

    /* 保留历史轮播行为：从 CAMERA 回卷时直接进入第一个信号页、跳过 INFO；同时若 LVGL 子系统不可用，
     * 自动越过 LVGL 页而不是停在无法刷新、看起来像“黑屏/空白”的页面。 */
    if ((uint32_t)s_page + 1U >= (uint32_t)APP_PAGE_COUNT)
        next = APP_PAGE_SIGNAL_FIRST;
    else
        next = (uint8_t)(s_page + 1U);
    next = app_find_available_page(next, 1);
    app_select_page(next, 0U);
}

/**
 * @brief 应用侧双帧缓冲调度器。
 * @details
 * - 绘图只发生在 LCD_IsFrameBufferInUse()==0 的缓冲区；
 * - LCD_TryPresentFrameBuffer() 接受后才翻转绘制缓冲索引；
 * - 系统信息静态页只传一帧；信号/DSP/XY/摄像头动态页在数据可用且 DMA 允许时尽可能快地产生下一帧；
 * - 页面动画相位来自 HAL_GetTick()，不是 s_demo_frames，因此不锁 FPS。
 */
static void app_display_service(void)
{
    /* 局部变量：`fb`：普通非 LVGL 页面本轮可写的 LCD 内部帧缓冲；页面绘制期间由应用层借用，提交给 LCD 后不得继续写。 */
    uint16_t *fb;

    if (!LCD_IsInitialized()) return;

    /* TFT 自检活动期间独占应用层侧显示调度器，包括失败/取消后的排空阶段；
     * 这样普通页面不会抢先覆盖仍被 SPI DMA 读取的帧缓冲。 */
    if (s_lcd_test.active) {
        app_lcd_test_display_service();
        return;
    }

    if (s_page == APP_PAGE_INFO && s_static_page_inflight) {
        if (LCD_GetPresentedFrameCount() != s_static_submit_frame_count) {
            s_static_page_inflight = 0U;
            s_static_page_sent = 1U;
        } else if (!LCD_IsBusy()) {
            s_static_page_inflight = 0U;
            s_static_page_sent = 0U;
        }
    }

    app_page_timer_service();

    /* LVGL 页面使用自己位于 WT SDRAM 的两块整屏绘制缓冲，不使用 LCD 内建帧缓冲。
     * 页面定时器仍在上面正常推进；真正的 LVGL 渲染/刷新由 LVGL_Port_Service() 负责。 */
    if (s_page == APP_PAGE_LVGL) return;

    if (s_prepared) {
        if (LCD_TryPresentFrameBuffer(s_draw_index)) {
            s_prepared = 0U;
            if (s_page == APP_PAGE_INFO) {
                s_static_submit_frame_count = LCD_GetPresentedFrameCount();
                s_static_page_inflight = 1U;
            } else {
                ++s_demo_frames;
            }
            s_draw_index ^= 1U;
        }
        return;
    }

    if (s_page == APP_PAGE_INFO && (s_static_page_sent || s_static_page_inflight)) return;
    if (LCD_IsFrameBufferInUse(s_draw_index)) return;

    /* 如果上一帧刚提交且SPI仍在1/4-字节短命令阶段，先不要启动重型DSP绘图。让超级循环
     * 快速推进到像素阶段后再绘制，可使 CPU 渲染与真正占时最大的像素 DMA 最大程度重叠。 */
    if (LCD_IsBusy() && !LCD_IsPixelTransferActive()) return;

    fb = LCD_GetFrameBuffer(s_draw_index);
    if (fb == NULL) return;
    {
        /* 局部变量：`start_cycles`：本次计时区间起点的 DWT CYCCNT 快照。 */
        uint32_t start_cycles = DWT->CYCCNT;
        if (s_page == APP_PAGE_INFO) render_info_page(fb);
        else if (s_page == APP_PAGE_CAMERA) {
            if (!app_render_camera_frame(fb)) return;
        } else render_demo_page(fb, s_page, HAL_GetTick());
        s_render_cycles_last = DWT->CYCCNT - start_cycles;
        if (s_render_cycles_last > s_render_cycles_max) s_render_cycles_max = s_render_cycles_last;
    }
    s_prepared = 1U;
}

/**
 * @brief 把应用层全局页面号转换为状态输出所需的分组 / 组内索引 / 标题。
 *
 * @details 该函数只做只读映射，不改变当前页面。输出标题指向静态字符串，调用者不释放。
 * 将这层映射集中在一个函数里，可保证 LCD 页面标题和 UART `status` 对页面编号的理解一致。

 * @param group 输出当前页面所属分组的静态字符串指针；调用者不释放。
 * @param index 输出当前分组内的页面索引；SYSTEM 页为 0，其余由当前全局页号减去分组起始页得到。
 * @param title 输出当前页面标题的静态字符串指针；调用者不释放。
 */
static void app_page_description(const char **group, uint8_t *index, const char **title)
{
    if (s_page == APP_PAGE_INFO) {
        *group = "SYSTEM"; *index = 0U; *title = "FMC";
    } else if (s_page < APP_PAGE_DSP_FIRST) {
        /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
        uint8_t i = (uint8_t)(s_page - APP_PAGE_SIGNAL_FIRST);
        *group = "SIGNAL"; *index = i; *title = DSP_Demo_GetSignalTitle(i);
    } else if (s_page < APP_PAGE_XY_FIRST) {
        /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
        uint8_t i = (uint8_t)(s_page - APP_PAGE_DSP_FIRST);
        *group = "DSP"; *index = i; *title = DSP_Demo_GetProcessTitle(i);
    } else if (s_page < APP_PAGE_CUBE) {
        /* 局部变量：`i`：当前循环下标；只在本函数/代码块内递增，不跨调用保存。 */
        uint8_t i = (uint8_t)(s_page - APP_PAGE_XY_FIRST);
        *group = "XY"; *index = i; *title = DSP_Demo_GetLissajousTitle(i);
    } else if (s_page == APP_PAGE_CUBE) {
        *group = "3D"; *index = 0U; *title = Cube_Demo_GetTitle();
    } else if (s_page == APP_PAGE_LVGL) {
        *group = "GUI"; *index = LVGL_Demo_GetScene(); *title = LVGL_Demo_GetSceneName(*index);
    } else {
        *group = "CAM"; *index = 0U; *title = "OV2640 LIVE";
    }
}

/**
 * @brief 通过非阻塞 UART 日志输出当前应用层/LCD/UART/DSP/FMC 运行状态。
 *
 * @details 使用 BSP_UART_GetDiagnostics() 取得低开销 UART 诊断快照，并同时报告当前页、
 * 自动轮播、LCD 帧/错误、DSP 后端和固定 FMC 配置档。诊断字段允许跨一个 ISR 事件，
 * 不为了状态输出屏蔽 2Mbps UART 中断。该命令只读状态，不会重新初始化
 * 外设或修改 DMA/MPU/FMC，因此可以在长期运行时反复执行。
 */
static void app_print_status(void)
{
    /* 局部变量：`u`：UART BSP 在本次 `status` 命令中的只读诊断快照，包含 RX/TX DMA、环形缓冲、错误恢复与丢弃统计；本函数只打印，不回写 BSP 状态。 */
    BSP_UART_Diagnostics u;
    /* 局部变量：`group`：当前页面所属类别的只读短字符串，例如 `SIG/DSP/XY/GUI/CAM`；由 `app_page_description()` 返回静态字符串，不需要释放。 */
    const char *group;
    /* 局部变量：`title`：当前页面标题的只读 C 字符串；来自各演示的静态标题表，仅用于状态打印，不是 LVGL 对象指针。 */
    const char *title;
    /* 局部变量：`group_index`：当前页面在所属类别内部的子页编号；只用于把 `group[index]=title` 打印到状态行。 */
    uint8_t group_index;

    BSP_UART_GetDiagnostics(&u);
    app_page_description(&group, &group_index, &title);

    BSP_Printf("[STATUS] FMC=%luMHz SDCLK=%luMHz CAS3 BL2 RPIPE1 refresh=%lu\r\n",
               (unsigned long)(BSP_SDRAM_FMC_KERNEL_HZ / 1000000UL),
               (unsigned long)(BSP_SDRAM_SDCLK_HZ / 1000000UL),
               (unsigned long)BSP_SDRAM_REFRESH_COUNT);
    BSP_Printf("[STATUS] SDRAM LVGL-WT=8MiB WB=20MiB DMA-NC=4MiB; BDMA SRAM4-NC; I/D/MPU=%u/%u/%u\r\n",
               BSP_Memory_IsICacheEnabled(), BSP_Memory_IsDCacheEnabled(), BSP_Memory_IsMpuEnabled());
    {
        BoardAssets_Stats assets;
        BSP_W25Q64_Stats qspi;
        AppAssets_Stats app_assets;
        AppFonts_Stats app_fonts;
        BoardAssets_GetStats(&assets);
        BSP_W25Q64_GetStats(&qspi);
        AppAssets_GetStats(&app_assets);
        AppFonts_GetStats(&app_fonts);
        BSP_Printf("[STATUS] QSPI ready=%u JEDEC=%06lX bus=%luHz geom/contract=%u/%u SR1/2/3=%02X/%02X/%02X sr3Pol/Sup/Val=%u/%u/%u prot/wps=%u/%u rd/wr/erase=%lu/%lu/%lu err/to/reset=%lu/%lu/%lu\r\n",
                   (unsigned int)qspi.ready, (unsigned long)qspi.jedec_id, (unsigned long)qspi.bus_hz,
                   (unsigned int)qspi.geometry_valid, (unsigned int)qspi.contract_valid, (unsigned int)qspi.last_status1,
                   (unsigned int)qspi.last_status2, (unsigned int)qspi.last_status3,
                   (unsigned int)qspi.status3_policy, (unsigned int)qspi.status3_supported,
                   (unsigned int)qspi.status3_valid,
                   (unsigned int)qspi.array_protected, (unsigned int)qspi.individual_block_protect,
                   (unsigned long)qspi.reads,
                   (unsigned long)qspi.writes, (unsigned long)qspi.sector_erases,
                   (unsigned long)qspi.errors, (unsigned long)qspi.timeouts, (unsigned long)qspi.peripheral_resets);
        BSP_Printf("[STATUS] QSPI OWNER active=%u reentry/context=%lu/%lu\r\n",
                   (unsigned int)qspi.operation_active, (unsigned long)qspi.reentry_rejects,
                   (unsigned long)qspi.context_rejects);
        BSP_Printf("[STATUS] QSPI SAFE programCheck/conflict/checkedWr/checkedErase=%lu/%lu/%lu/%lu\r\n",
                   (unsigned long)qspi.program_checks, (unsigned long)qspi.program_conflicts,
                   (unsigned long)qspi.checked_writes, (unsigned long)qspi.checked_erases);
        BSP_Printf("[STATUS] QSPI op=%s status=%s lastErr=%s off/len=%08lX/%lu HAL=%lu polls=%lu verify=%lu/%lu eraseChk=%lu assetErr=%u(%s) pkg/legacy/font=%u/%u/%u ver=%lu crc=%08lX/%08lX\r\n",
                   BSP_W25Q64_GetOperationName(qspi.last_operation), BSP_W25Q64_GetStatusName(qspi.last_status),
                   BSP_W25Q64_GetStatusName(qspi.last_error), (unsigned long)qspi.last_offset,
                   (unsigned long)qspi.last_length, (unsigned long)qspi.last_hal_status,
                   (unsigned long)qspi.busy_polls, (unsigned long)qspi.verify_calls,
                   (unsigned long)qspi.verify_failures, (unsigned long)qspi.erase_checks,
                   (unsigned int)assets.last_error, BoardAssets_GetStatusName(assets.last_error),
                   (unsigned int)assets.package_ready, (unsigned int)assets.legacy_v1,
                   (unsigned int)assets.font_ready, (unsigned long)assets.asset_version,
                   (unsigned long)assets.actual_font_crc32, (unsigned long)assets.expected_font_crc32);
        BSP_Printf("[STATUS] ASSET entries=%u bytes/plan/free=%lu/%lu/%lu manifest=%08lX rot/tile=%u/%u reads/crcFail=%lu/%lu factory=%u/%u verifyMismatch/eraseResidue=%08lX/%08lX\r\n",
                   (unsigned int)assets.entry_count, (unsigned long)assets.package_bytes,
                   (unsigned long)assets.planned_package_bytes, (unsigned long)assets.free_bytes,
                   (unsigned long)assets.manifest_crc32, (unsigned int)assets.rot_atlas_present,
                   (unsigned int)assets.tile_atlas_present, (unsigned long)assets.asset_reads,
                   (unsigned long)assets.asset_crc_failures, (unsigned int)assets.factory_support,
                   (unsigned int)assets.factory_provisioned,
                   (unsigned long)assets.factory_first_mismatch_offset,
                   (unsigned long)assets.factory_first_programmed_offset);
        BSP_Printf("[STATUS] APP-ASSET gen=%lu load/cache/hit/stale/fail=%lu/%lu/%lu/%lu/%lu last=%u(%s)\r\n",
                   (unsigned long)assets.generation, (unsigned long)app_assets.loads,
                   (unsigned long)app_assets.cache_prepares, (unsigned long)app_assets.cache_hits,
                   (unsigned long)app_assets.cache_stale, (unsigned long)app_assets.failures,
                   (unsigned int)app_assets.last_error, BoardAssets_GetStatusName(app_assets.last_error));
        BSP_Printf("[STATUS] APP-ASSET SELFTEST run/fail=%lu/%lu last=%s qspi=%s off=%08lX boot=%u\r\n",
                   (unsigned long)app_assets.storage_selftests,
                   (unsigned long)app_assets.storage_selftest_failures,
                   AppAssets_GetStorageTestStatusName(app_assets.last_storage_test),
                   BSP_W25Q64_GetStatusName(app_assets.last_storage_qspi_status),
                   (unsigned long)app_assets.last_storage_problem_offset,
                   (unsigned int)APP_ASSETS_BOOT_STORAGE_SELFTEST);
        BSP_Printf("[STATUS] APP-FONT ready=%u/%u all=%u init/pub/fail/fmt/stale=%lu/%lu/%lu/%lu/%lu last=%u UI14/18/24=%u/%u/%u\r\n",
                   (unsigned int)app_fonts.ready_count, (unsigned int)APP_FONT_COUNT,
                   (unsigned int)app_fonts.all_ready, (unsigned long)app_fonts.init_calls,
                   (unsigned long)app_fonts.publishes, (unsigned long)app_fonts.load_failures,
                   (unsigned long)app_fonts.format_failures, (unsigned long)app_fonts.stale_rejects,
                   (unsigned int)app_fonts.last_error, (unsigned int)AppFonts_IsReady(APP_FONT_UI_14),
                   (unsigned int)AppFonts_IsReady(APP_FONT_UI_18), (unsigned int)AppFonts_IsReady(APP_FONT_UI_24));
    }
    BSP_Printf("[STATUS] DSP=%s ready=%u pages=%u signal/dsp/xy=%u/%u/%u rendered=%lu\r\n",
               DSP_Demo_GetBackendName(), DSP_Demo_IsReady(), (unsigned int)APP_PAGE_COUNT,
               (unsigned int)DSP_SIGNAL_COUNT, (unsigned int)DSP_PROCESS_COUNT,
               (unsigned int)DSP_LISSAJOUS_COUNT, (unsigned long)s_demo_frames);
    BSP_Printf("[STATUS] LCD init=%u busy=%u page=%u/%u %s[%u]=%s frames=%lu errors=%lu last=%u auto=%u\r\n",
               LCD_IsInitialized(), LCD_IsBusy(), (unsigned int)s_page,
               (unsigned int)(APP_PAGE_COUNT - 1U), group, (unsigned int)group_index, title,
               (unsigned long)LCD_GetPresentedFrameCount(),
               (unsigned long)LCD_GetErrorCount(), (unsigned int)LCD_GetLastError(), s_auto_pages);
    {
        /* 局部变量：`spi_bus`：当前 SPI 配置/状态读回临时值，用于运行时合同核对。 */
        LCD_SpiBusStats spi_bus;
        LCD_GetSpiBusStats(&spi_bus);
        BSP_Printf("[STATUS] LCD SPI5 kernel/baud=%lu/%luHz feed FTH=%lu DMA=%lu->%luB pack=%lux fifo=%lu fthRaw=0x%lX MB/PB=%lu/%lu HALerr/last=%lu/0x%08lX DMAerr/last=%lu/0x%08lX\r\n",
                   (unsigned long)spi_bus.kernel_hz, (unsigned long)spi_bus.baud_hz,
                   (unsigned long)spi_bus.spi_fifo_threshold_data,
                   (unsigned long)spi_bus.dma_mem_data_bytes, (unsigned long)spi_bus.dma_periph_data_bytes,
                   (unsigned long)spi_bus.dma_packing_factor, (unsigned long)spi_bus.dma_fifo_enabled,
                   (unsigned long)spi_bus.dma_fifo_threshold, (unsigned long)spi_bus.dma_mem_burst,
                   (unsigned long)spi_bus.dma_periph_burst,
                   (unsigned long)spi_bus.hal_error_count, (unsigned long)spi_bus.hal_error_last,
                   (unsigned long)spi_bus.dma_error_count, (unsigned long)spi_bus.dma_error_last);
    }
    {
        /* 局部变量：`lv`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
        LVGL_PortStats lv;
        /* 局部变量：`mem`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
        LVGL_PortMemoryInfo mem;
        /* 局部变量：`opt`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
        LVGL_PortDma2dOptimization opt;
        /* 局部变量：`demo`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
        LVGL_DemoStats demo;
        /* 局部变量：`prod_demo`：LVGL 演示的生产环境状态快照；用于 `status` 命令一次性打印当前场景和发布优化健康状态。 */
        LVGL_DemoProductionStatus prod_demo;
        /* 局部变量：`bench`：当前/最近一次 LVGL 基准测试结果快照；只用于串口状态报告。 */
        LVGL_BenchmarkResult bench;
        /* 局部变量：`fast_spi`：当前 SPI 配置/状态读回临时值，用于运行时合同核对。 */
        LCD_FastSpiStats fast_spi;
        /* 局部变量：`prod`：LVGL 移植层生产环境状态快照；用于展示自动性能策略是否全部生效。 */
        LVGL_PortProductionStatus prod;
        /* 局部变量：`prod_health`：应用层汇总后的 LVGL 生产环境健康位掩码；0 表示移植层+演示发布合同均正常。 */
        uint32_t prod_health;
        LVGL_Port_GetStats(&lv);
        LCD_GetFastSpiStats(&fast_spi);
        LVGL_Port_GetMemoryInfo(&mem);
        LVGL_Port_GetDma2dOptimization(&opt);
        LVGL_Demo_GetStats(&demo);
        LVGL_Demo_GetProductionStatus(&prod_demo);
        LVGL_Benchmark_GetResult(&bench);
        LVGL_Port_GetProductionStatus(&prod);
        prod_health = app_lvgl_production_health_mask();
        BSP_Printf("[STATUS] LVGL PROD ready=%u health=0x%08lX portHealth=0x%08lX applyFail=%lu generic stock/inv/gate/timer/wire/spi/feed/dwt=%u/%u/%u/%lu/%u/%u/%u/%u demo prod/stress/direct/cache/ultra/fallback=%u/%u/%u/%u/%u/%lu\r\n",
                   (unsigned int)(prod.configured && prod_health == 0U), (unsigned long)prod_health,
                   (unsigned long)prod.health_mask, (unsigned long)prod.apply_failures,
                   (unsigned int)prod.dma2d_stock, (unsigned int)prod.invalidation_batching,
                   (unsigned int)prod.timer_deadline_gating, (unsigned long)prod.timer_period_ms,
                   (unsigned int)prod.wire_pipeline, (unsigned int)prod.spi_fast_chain,
                   (unsigned int)prod.spi_feed_valid, (unsigned int)prod.dwt_cycle_counter,
                   (unsigned int)prod_demo.enabled,
                   (unsigned int)prod_demo.stress_optimized, (unsigned int)prod_demo.direct_ready,
                   (unsigned int)prod_demo.tile_cache_ready, (unsigned int)prod_demo.ultra_ready,
                   (unsigned long)prod_demo.fallbacks);
        BSP_Printf("[STATUS] LVGL COLD prepared=%u src rot/tile=%u/%u (1=W25Q64 2=generated-fallback 3=factory)\r\n",
                   (unsigned int)prod_demo.cold_assets_prepared,
                   (unsigned int)prod_demo.rot_cache_source, (unsigned int)prod_demo.tile_cache_source);
        {
            AppLVGL_Stats sdk;
            AppLVGL_GetStats(&sdk);
            BSP_Printf("[STATUS] LVGL SDK pages open/close/active=%lu/%lu/%lu defer=%lu timers new/del/cap=%lu/%lu/%lu anim=%lu reject=%lu extRoot=%lu life/depth/verify=%lu/%lu/%lu genEx=%lu last=%s\r\n",
                       (unsigned long)sdk.pages_opened, (unsigned long)sdk.pages_closed,
                       (unsigned long)sdk.pages_active, (unsigned long)sdk.close_deferred,
                       (unsigned long)sdk.timers_created, (unsigned long)sdk.timers_deleted,
                       (unsigned long)sdk.timer_capacity_rejects, (unsigned long)sdk.animations_started,
                       (unsigned long)sdk.animation_owner_rejects, (unsigned long)sdk.external_root_deletes,
                       (unsigned long)sdk.lifecycle_failures, (unsigned long)sdk.tree_depth_failures,
                       (unsigned long)sdk.teardown_verify_failures, (unsigned long)sdk.generation_exhaustions,
                       AppLVGL_GetStatusName(sdk.last_error));
        }
        /* `BSP_Printf()` 的固定临时缓冲为 512B。长稳计数增长到 10 位后，原先两条超长状态行可能被整条丢弃；
         * 拆成短行保证真正发生故障时诊断本身不会因为格式化长度而消失。 */
        BSP_Printf("[STATUS] LVGL MEM init/active=%u/%u stage=%u mpuWT=%u heap/free/big=%lu/%lu/%lu probe=0x%08lX extra=0x%08lX pools=%u/%u guards=%u bad=%u fail=%lu lim/chunk=%lu/%lu\r\n",
                   LVGL_Port_IsInitialized(), LVGL_Port_IsActive(),
                   (unsigned int)LVGL_Port_GetInitStatus(), (unsigned int)mem.wt_mpu_ready,
                   (unsigned long)mem.total_size, (unsigned long)mem.free_size,
                   (unsigned long)mem.free_biggest_size,
                   (unsigned long)mem.probe_address, (unsigned long)mem.extra_pool_address,
                   (unsigned int)mem.extra_pool_count, (unsigned int)mem.extra_pool_target_count,
                   (unsigned int)mem.pool_guard_count, (unsigned int)mem.pool_guard_last_bad,
                   (unsigned long)mem.pool_guard_failures,
                   (unsigned long)mem.tlsf_pool_limit, (unsigned long)mem.extra_pool_chunk_size);
        BSP_Printf("[STATUS] LVGL RUN timer=%lu last/max=%lu/%lu cyc native hit/err/busy=%lu/%lu/%lu flush req/sub/done/defer/err=%lu/%lu/%lu/%lu/%lu bridge calls/last/max=%lu/%lu/%lu cyc\r\n",
                   (unsigned long)lv.timer_handler_calls,
                   (unsigned long)lv.timer_handler_cycles_last, (unsigned long)lv.timer_handler_cycles_max,
                   (unsigned long)lv.native_dma2d_handler_hits, (unsigned long)lv.native_dma2d_error_hits,
                   (unsigned long)lv.native_dma2d_busy_conflicts,
                   (unsigned long)lv.flush_requests, (unsigned long)lv.flush_submitted,
                   (unsigned long)lv.flush_completed, (unsigned long)lv.flush_deferred,
                   (unsigned long)lv.flush_errors, (unsigned long)lv.dma2d_bridge_calls,
                   (unsigned long)lv.dma2d_bridge_cycles_last, (unsigned long)lv.dma2d_bridge_cycles_max);
        BSP_Printf("[STATUS] LVGL DMA2D Stage14 cfg flags=%u hook=%u residualProf=%u invBatch=%u immutable=%u minPix fill/img=%lu/%lu eligible=%lu reject f/i/p=%lu/%lu/%lu xfer=%lu precleanBypass=%lu skipWT/IMM=%lu/%lu fallback=%lu\r\n",
                   (unsigned int)opt.flags, (unsigned int)opt.hook_ready, (unsigned int)LVGL_Port_IsResidualProfiling(),
                   (unsigned int)LVGL_Port_IsAnimationInvalidationBatching(), (unsigned int)opt.immutable_range_count,
                   (unsigned long)opt.fill_min_pixels, (unsigned long)opt.image_min_pixels,
                   (unsigned long)lv.native_dma2d_tasks_eligible,
                   (unsigned long)lv.native_dma2d_threshold_reject_fill,
                   (unsigned long)lv.native_dma2d_threshold_reject_image,
                   (unsigned long)lv.native_dma2d_threshold_reject_pixels,
                   (unsigned long)lv.native_dma2d_transfers,
                   (unsigned long)lv.native_dma2d_clean_calls,
                   (unsigned long)lv.native_dma2d_clean_skipped_wt,
                   (unsigned long)lv.native_dma2d_clean_skipped_immutable,
                   (unsigned long)lv.native_dma2d_clean_forwarded);
        BSP_Printf("[STATUS] LVGL DMA2D Stage14 prof swDisp/tasks=%lu/%lu dmaDone/polls=%lu/%lu timerSplit a/r=%lu/%lu invBatch c/f/fb=%lu/%lu/%lu batch c/cl/bl/err=%lu/%lu/%lu/%lu\r\n",
                   (unsigned long)lv.sw_profile_dispatch_calls, (unsigned long)lv.sw_profile_tasks,
                   (unsigned long)lv.dma2d_profile_completed, (unsigned long)lv.dma2d_profile_busy_polls,
                   (unsigned long)lv.anim_timer_profile_calls, (unsigned long)lv.refr_timer_profile_calls,
                   (unsigned long)lv.anim_invalidation_batch_calls,
                   (unsigned long)lv.anim_invalidation_batch_full_invalidates,
                   (unsigned long)lv.anim_invalidation_batch_fallbacks,
                   (unsigned long)lv.batch_compose_calls,
                   (unsigned long)lv.batch_compose_clear_transfers,
                   (unsigned long)lv.batch_compose_blend_transfers,
                   (unsigned long)lv.batch_compose_errors);
        BSP_Printf("[STATUS] LVGL Stage12 direct=%u marker/blend/err/targetReject/safeOff=%lu/%lu/%lu/%lu/%lu fast=%u pass/armed/fb/seen=%lu/%lu/%lu/%lu timerGate=%u runs/skips/wait=%lu/%lu/%lums demoDirect=%u/%u highRate=%u/%lums\r\n",
                   (unsigned int)LVGL_Port_IsDirectRgb565BatchEnabled(),
                   (unsigned long)lv.direct_rgb565_marker_tasks,
                   (unsigned long)lv.direct_rgb565_blend_transfers,
                   (unsigned long)lv.direct_rgb565_errors,
                   (unsigned long)lv.direct_rgb565_target_rejects,
                   (unsigned long)lv.direct_rgb565_safe_disables,
                   (unsigned int)LVGL_Port_IsAnimationFastRestartEnabled(),
                   (unsigned long)lv.anim_fast_restart_passes,
                   (unsigned long)lv.anim_fast_restart_armed,
                   (unsigned long)lv.anim_fast_restart_fallbacks,
                   (unsigned long)lv.anim_fast_restart_seen,
                   (unsigned int)LVGL_Port_IsTimerDeadlineGating(),
                   (unsigned long)lv.timer_gate_runs,
                   (unsigned long)lv.timer_gate_skips,
                   (unsigned long)lv.timer_gate_last_wait_ms,
                   (unsigned int)LVGL_Demo_IsBenchmarkDirectCompositorEnabled(),
                   (unsigned int)LVGL_Demo_IsDirectCompositorReady(),
                   (unsigned int)LVGL_Port_IsHighRateTimersEnabled(),
                   (unsigned long)LVGL_Port_GetHighRateTimerPeriodMs());
        BSP_Printf("[STATUS] LVGL Stage13 ultra=%u ticks/reval/fb/runtimeAbort/seen=%lu/%lu/%lu/%lu/%lu contract=363-real-lv_anim\r\n",
                   (unsigned int)LVGL_Port_IsUltraAnimationEngineEnabled(),
                   (unsigned long)lv.anim_ultra_ticks,
                   (unsigned long)lv.anim_ultra_revalidations,
                   (unsigned long)lv.anim_ultra_fallbacks,
                   (unsigned long)lv.anim_ultra_runtime_aborts,
                   (unsigned long)lv.anim_ultra_seen);
        BSP_Printf("[STATUS] LVGL Stage14 wirePipe=%u accept busy/idle=%lu/%lu queuedStart/full/defer/drop=%lu/%lu/%lu/%lu queuedNow=%u\r\n",
                   (unsigned int)LVGL_Port_IsWirePresentPipelineEnabled(),
                   (unsigned long)lv.wire_pipeline_accept_busy,
                   (unsigned long)lv.wire_pipeline_accept_idle,
                   (unsigned long)lv.wire_pipeline_queued_starts,
                   (unsigned long)lv.wire_pipeline_queue_full,
                   (unsigned long)lv.wire_pipeline_deferred,
                   (unsigned long)lv.wire_pipeline_drops,
                   (unsigned int)LCD_IsWirePipelineQueued());
        BSP_Printf("[STATUS] LVGL Stage15 spiFast=%u active=%u phase/frame/handoff/err=%lu/%lu/%lu/%lu frameMax=%lu cyc HAL-EOT-chain=1\r\n",
                   (unsigned int)fast_spi.enabled, (unsigned int)fast_spi.active,
                   (unsigned long)fast_spi.phase_chains,
                   (unsigned long)fast_spi.frames_completed,
                   (unsigned long)fast_spi.queued_handoffs,
                   (unsigned long)fast_spi.errors,
                   (unsigned long)fast_spi.frame_cycles_max);
        BSP_Printf("[STATUS] LVGL Stage18 churnFast rebuild/bulk/start/inv/fallback=%lu/%lu/%lu/%lu/%lu phaseAvg del/clean/build=%lu/%lu/%luus mode=%u pass=%u\r\n",
                   (unsigned long)bench.churn_fast_rebuilds,
                   (unsigned long)bench.churn_fast_bulk_deletes,
                   (unsigned long)bench.churn_fast_scanless_starts,
                   (unsigned long)bench.churn_fast_invalidation_batches,
                   (unsigned long)bench.churn_fast_fallbacks,
                   (unsigned long)bench.churn_fast_bulk_delete_avg_us,
                   (unsigned long)bench.churn_fast_obj_clean_avg_us,
                   (unsigned long)bench.churn_fast_scene_build_avg_us,
                   (unsigned int)bench.optimization_mode,
                   (unsigned int)bench.passed);
        BSP_Printf("[STATUS] LVGL sceneLife bulk/tree/fallback/blocked/verify/depth=%lu/%lu/%lu/%lu/%lu/%lu last=%u->%u anim exp/run/rem=%u/%u/%u pre-clean-detach=1\r\n",
                   (unsigned long)demo.scene_teardown_bulk_anim_deletes,
                   (unsigned long)demo.scene_teardown_tree_anim_deletes,
                   (unsigned long)demo.scene_teardown_fallbacks,
                   (unsigned long)demo.scene_teardown_blocked_cleanups,
                   (unsigned long)demo.scene_teardown_verify_failures,
                   (unsigned long)demo.scene_teardown_tree_depth_failures,
                   (unsigned int)demo.scene_teardown_last_from,
                   (unsigned int)demo.scene_teardown_last_to,
                   (unsigned int)demo.scene_teardown_last_expected_anims,
                   (unsigned int)demo.scene_teardown_last_running_anims,
                   (unsigned int)demo.scene_teardown_last_remaining_anims);
        /* rootEvt=static+verified 是本轮实板 Fault 复测的可见固件标记：Demo root 的 event descriptor
         * 在 Init 时一次安装，并通过 count+identity 后置验证；自动轮播不再对持久 root 做 add/remove/realloc。 */
        BSP_Printf("[STATUS] LVGLDEMO init=%u scene=%u/%u %s auto=%u objects=%u anims=%u switches=%lu bench=%u rebuilds=%lu tileSprite=%u/%u batch=%u/%u rootEvt=static+verified\r\n",
                   demo.initialized, (unsigned int)demo.scene, (unsigned int)(LVGL_DEMO_SCENE_COUNT - 1U),
                   LVGL_Demo_GetSceneName(demo.scene), (unsigned int)demo.auto_scene,
                   (unsigned int)demo.object_count, (unsigned int)demo.animation_count, (unsigned long)demo.scene_switches,
                   demo.benchmark_mode, (unsigned long)demo.stress_rebuilds,
                   (unsigned int)LVGL_Demo_IsBenchmarkTileSpriteEnabled(),
                   (unsigned int)LVGL_Demo_IsTileSpriteCacheReady(),
                   (unsigned int)LVGL_Demo_IsBenchmarkBatchCompositorEnabled(),
                   (unsigned int)LVGL_Demo_IsBatchCompositorReady());
        BSP_Printf("[STATUS] LVGLBENCH active/profile=%u/%u fps avg/min/max=%lu.%lu/%lu.%lu/%lu.%lu dma2d avg/max=%lu/%luus churn avg/max=%lu/%luus pass=%u\r\n",
                   LVGL_Benchmark_IsActive(), LVGL_Benchmark_IsProfileActive(),
                   (unsigned long)(bench.fps_x10 / 10U), (unsigned long)(bench.fps_x10 % 10U),
                   (unsigned long)(bench.fps_min_x10 / 10U), (unsigned long)(bench.fps_min_x10 % 10U),
                   (unsigned long)(bench.fps_max_x10 / 10U), (unsigned long)(bench.fps_max_x10 % 10U),
                   (unsigned long)bench.dma2d_bridge_avg_us, (unsigned long)bench.dma2d_bridge_max_us,
                   (unsigned long)bench.churn_avg_us, (unsigned long)bench.churn_max_us, bench.passed);
    }
    BSP_Printf("[STATUS] LCDTEST active/armed/ending=%u/%u/%u stage=%s fps=%lu.%lu stress=%lu/%lu prepared=%u wait=%u\r\n",
               s_lcd_test.active, s_lcd_test.armed, s_lcd_test.ending,
               app_lcd_test_stage_name(s_lcd_test.stage),
               (unsigned long)(s_lcd_test.fps_avg_x10 / 10U),
               (unsigned long)(s_lcd_test.fps_avg_x10 % 10U),
               (unsigned long)s_lcd_test.stress_completed, (unsigned long)s_lcd_test.target_stress_frames,
               s_prepared, s_lcd_test.waiting_completion);
    {
        /* 局部变量：`c`：打印 `status` 时读取的一次摄像头统计快照；仅用于本次串口输出，不回写驱动状态。 */
        OV2640_Stats c;
        OV2640_GetStats(&c);
        BSP_Printf("[STATUS] CAM init/stream=%u/%u id=%04X LCD=%ux%u capture=%ux%u map=%s dma=%s fps=%lu.%lu frames=%lu ready=%u active=%u age=%lums HAL=%u/%u err=%lu startFail=%lu restart=%lu timeout=%lu drop=%lu late=%lu back=%lu last=%08lX\r\n",
                   c.initialized, c.streaming, (unsigned int)c.sensor_id,
                   (unsigned int)LCD_GetWidth(), (unsigned int)LCD_GetHeight(),
                   (unsigned int)c.width, (unsigned int)c.height,
                   (s_camera_map == APP_CAMERA_MAP_ROTATE_90_CW) ? "ROT90" : "DIRECT",
                   c.dma_strategy ? "DBM" : "CIRC",
                   (unsigned long)(c.fps_x10 / 10U), (unsigned long)(c.fps_x10 % 10U),
                   (unsigned long)c.frames, c.ready_count, c.capture_active,
                   (unsigned long)c.capture_age_ms, (unsigned int)c.dcmi_state, (unsigned int)c.dma_state,
                   (unsigned long)c.errors, (unsigned long)c.start_fail,
                   (unsigned long)c.restarts, (unsigned long)c.timeouts,
                   (unsigned long)c.dropped_ready, (unsigned long)c.consumer_late, (unsigned long)c.backpressure,
                   (unsigned long)c.last_error);
    }
    BSP_Printf("[STATUS] PERF fps=%lu.%lu render=%luus max=%luus pixelDMA=%u\r\n",
               (unsigned long)(s_fps_x10 / 10U), (unsigned long)(s_fps_x10 % 10U),
               (unsigned long)app_cycles_to_us(s_render_cycles_last),
               (unsigned long)app_cycles_to_us(s_render_cycles_max),
               LCD_IsPixelTransferActive());
    BSP_Printf("[STATUS] STACK size=%lu margin=%lu guard=%u MSP=%08lX\r\n",
               (unsigned long)FaultDiag_GetStackSizeBytes(),
               (unsigned long)FaultDiag_GetStackMarginBytes(),
               (unsigned int)FaultDiag_IsStackGuardOk(),
               (unsigned long)__get_MSP());
    BSP_Printf("[STATUS] WDG started/config=%u/%u bootIwdg=%u resetFlags=0x%08lX refresh=%lu guardMask=0x%08lX\r\n",
               (unsigned int)FaultDiag_WatchdogIsStarted(),
               (unsigned int)FaultDiag_IsWatchdogConfigConfirmed(),
               (unsigned int)FaultDiag_WasWatchdogReset(),
               (unsigned long)FaultDiag_GetBootResetFlags(),
               (unsigned long)FaultDiag_GetWatchdogRefreshCount(),
               (unsigned long)s_runtime_guard_fail_mask);
    BSP_Printf("[STATUS] UART rxDMA=%u avail=%u drop=%lu err=%lu PE=%lu FE=%lu NE=%lu ORE=%lu DMA=%lu restart=%lu fail=%lu\r\n",
               u.rx_dma_active, (unsigned int)u.rx_available,
               (unsigned long)u.rx_dropped_bytes, (unsigned long)u.error_events,
               (unsigned long)u.parity_errors, (unsigned long)u.framing_errors,
               (unsigned long)u.noise_errors, (unsigned long)u.overrun_errors,
               (unsigned long)u.dma_errors, (unsigned long)u.rx_restarts,
               (unsigned long)u.rx_restart_failures);
    BSP_Printf("[STATUS] UART rxEvt=%lu I/H/T=%lu/%lu/%lu staleH/T=%lu/%lu posMis=%lu bytes=%lu badTxt=%lu\r\n",
               (unsigned long)u.rx_dma_events,
               (unsigned long)u.rx_idle_events,
               (unsigned long)u.rx_ht_events,
               (unsigned long)u.rx_tc_events,
               (unsigned long)u.rx_stale_ht_events,
               (unsigned long)u.rx_stale_tc_events,
               (unsigned long)u.rx_position_mismatches,
               (unsigned long)u.rx_bytes_captured,
               (unsigned long)u.rx_console_invalid_bytes);
    BSP_Printf("[STATUS] UART txPending=%u start/cplt=%lu/%lu startFail=%lu dmaDrop=%lu stgVerify=%lu printfDrop=%lu/%luB\r\n",
               (unsigned int)u.tx_pending,
               (unsigned long)u.tx_dma_starts, (unsigned long)u.tx_dma_completions,
               (unsigned long)u.tx_start_failures,
               (unsigned long)u.tx_dma_dropped_bytes,
               (unsigned long)u.tx_stage_verify_failures,
               (unsigned long)u.tx_printf_dropped_messages,
               (unsigned long)u.tx_printf_dropped_bytes);
    BSP_Printf("[STATUS] UART txBusy=%u age=%lums timeout=%lu recover/fail=%lu/%lu\r\n",
               (unsigned int)u.tx_dma_busy, (unsigned long)u.tx_dma_inflight_ms,
               (unsigned long)u.tx_dma_timeouts,
               (unsigned long)u.tx_dma_recoveries, (unsigned long)u.tx_dma_recovery_failures);
}

/**
 * @brief 解析阶段-4..阶段-13 optimized 基准测试子模式。
 * @details 兼容历史 `lvgl bench opt [N]`；Stage18 `churnfast`、Stage19 `sat15` 保留历史 A/B；Stage20 `release`/`rc` 是发布候选总门禁。
 * @param command 命令行完整字符串；函数只解析，不修改其生命周期。
 * @param mode 输出基准测试优化模式；解析成功时由函数写入。
 * @param seconds 输出/输入基准测试持续时长，单位秒。
 */
static uint8_t app_parse_lvgl_opt_bench(const char *command,
                                        LVGL_BenchmarkOptimizationMode *mode,
                                        uint32_t *seconds)
{
    /* 局部变量：`p`：跳过固定命令前缀后的只读解析游标；随后依次识别优化模式关键字和可选秒数。 */
    const char *p;
    /* 局部变量：`end`：`strtoul()` 返回的尾后解析指针；必须最终指向字符串结尾才能接受该数字参数。 */
    char *end = NULL;
    /* 局部变量：`parsed`：命令行中暂存的无符号十进制数，完成范围检查后才收窄写入 `seconds`。 */
    unsigned long parsed;

    if (command == NULL || mode == NULL || seconds == NULL) return 0U;
    if (strncmp(command, "lvgl bench opt", 14U) != 0) return 0U;
    p = command + 14U;
    if (*p != '\0' && *p != ' ') return 0U;
    while (*p == ' ') ++p;

    *mode = LVGL_BENCHMARK_OPT_STAGE4_STOCK;
    *seconds = LVGL_BENCHMARK_DEFAULT_SECONDS;
    if (*p == '\0') return 1U;

    if (*p >= '0' && *p <= '9') {
        parsed = strtoul(p, &end, 10);
        if (end == p || *end != '\0' || parsed < 1UL || parsed > LVGL_BENCHMARK_MAX_SECONDS) return 0U;
        *seconds = (uint32_t)parsed;
        return 1U;
    }

    if (strncmp(p, "cache", 5U) == 0 && (p[5] == '\0' || p[5] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_CACHE_AWARE;
        p += 5U;
    } else if (strncmp(p, "threshold", 9U) == 0 && (p[9] == '\0' || p[9] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_SMALL_TASK_THRESHOLD;
        p += 9U;
    } else if (strncmp(p, "both", 4U) == 0 && (p[4] == '\0' || p[4] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_STAGE5_BOTH;
        p += 4U;
    } else if (strncmp(p, "residual", 8U) == 0 && (p[8] == '\0' || p[8] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_RESIDUAL_PROFILE;
        p += 8U;
    } else if (strncmp(p, "swprof", 6U) == 0 && (p[6] == '\0' || p[6] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_RESIDUAL_PROFILE;
        p += 6U;
    } else if (strncmp(p, "invbatch", 8U) == 0 && (p[8] == '\0' || p[8] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_ANIM_INV_BATCH;
        p += 8U;
    } else if (strncmp(p, "invprof", 7U) == 0 && (p[7] == '\0' || p[7] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_ANIM_INV_BATCH_PROFILE;
        p += 7U;
    } else if (strncmp(p, "tiles", 5U) == 0 && (p[5] == '\0' || p[5] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_TILE_SPRITE;
        p += 5U;
    } else if (strncmp(p, "tileprof", 8U) == 0 && (p[8] == '\0' || p[8] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_TILE_SPRITE_PROFILE;
        p += 8U;
    } else if (strncmp(p, "batchprof", 9U) == 0 && (p[9] == '\0' || p[9] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR_PROFILE;
        p += 9U;
    } else if (strncmp(p, "batch", 5U) == 0 && (p[5] == '\0' || p[5] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_BATCH_COMPOSITOR;
        p += 5U;
    } else if (strncmp(p, "directprof", 10U) == 0 && (p[10] == '\0' || p[10] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_DIRECT_RGB565_PROFILE;
        p += 10U;
    } else if (strncmp(p, "direct", 6U) == 0 && (p[6] == '\0' || p[6] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_DIRECT_RGB565;
        p += 6U;
    } else if (strncmp(p, "maxprof", 7U) == 0 && (p[7] == '\0' || p[7] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_MAX_PROFILE;
        p += 7U;
    } else if (strncmp(p, "max", 3U) == 0 && (p[3] == '\0' || p[3] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_MAX;
        p += 3U;
    } else if (strncmp(p, "release", 7U) == 0 && (p[7] == '\0' || p[7] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_RELEASE_RC;
        p += 7U;
    } else if (strncmp(p, "rc", 2U) == 0 && (p[2] == '\0' || p[2] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_RELEASE_RC;
        p += 2U;
    } else if (strncmp(p, "sat15", 5U) == 0 && (p[5] == '\0' || p[5] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_SATURATE_15;
        p += 5U;
    } else if (strncmp(p, "churnfast", 9U) == 0 && (p[9] == '\0' || p[9] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_CHURN_FAST;
        p += 9U;
    } else if (strncmp(p, "fastprof", 8U) == 0 && (p[8] == '\0' || p[8] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN_PROFILE;
        p += 8U;
    } else if (strncmp(p, "fastspi", 7U) == 0 && (p[7] == '\0' || p[7] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_SPI_FAST_CHAIN;
        p += 7U;
    } else if (strncmp(p, "pipeprof", 8U) == 0 && (p[8] == '\0' || p[8] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_WIRE_PIPE_PROFILE;
        p += 8U;
    } else if (strncmp(p, "pipe", 4U) == 0 && (p[4] == '\0' || p[4] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_WIRE_PIPE;
        p += 4U;
    } else if (strncmp(p, "ultraprof", 9U) == 0 && (p[9] == '\0' || p[9] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_ULTRA_PROFILE;
        p += 9U;
    } else if (strncmp(p, "ultra", 5U) == 0 && (p[5] == '\0' || p[5] == ' ')) {
        *mode = LVGL_BENCHMARK_OPT_ULTRA;
        p += 5U;
    } else {
        return 0U;
    }

    while (*p == ' ') ++p;
    if (*p == '\0') return 1U;
    parsed = strtoul(p, &end, 10);
    if (end == p || *end != '\0' || parsed < 1UL || parsed > LVGL_BENCHMARK_MAX_SECONDS) return 0U;
    *seconds = (uint32_t)parsed;
    return 1U;
}

/**
 * @brief 打印 W25Q64 自动资源目录，不读取 MiB 级 payload，因此可在长稳运行时安全查询。
 * @details 人类开发者只需要关注 Asset ID/name/size；offset 是 factory allocator 的结果，仅作为诊断显示，
 *          业务代码禁止把这里打印出的地址复制成硬编码常量。
 */
static void app_print_asset_list(void)
{
    BoardAssets_Stats stats;
    uint32_t i;
    BoardAssets_GetStats(&stats);
    BSP_Printf("[ASSET] pkg=%u legacy=%u err=%u(%s) ver=%lu entries=%u bytes=%lu planEnd/erase/free=%lu/%lu/%lu dataStart=%06lX selftest=%06lX\r\n",
               (unsigned int)stats.package_ready, (unsigned int)stats.legacy_v1,
               (unsigned int)stats.last_error, BoardAssets_GetStatusName(stats.last_error),
               (unsigned long)stats.asset_version, (unsigned int)stats.entry_count,
               (unsigned long)stats.package_bytes, (unsigned long)stats.planned_package_bytes,
               (unsigned long)stats.planned_erase_bytes, (unsigned long)stats.free_bytes,
               (unsigned long)BOARD_ASSETS_DATA_START, (unsigned long)BOARD_ASSETS_SELFTEST_SECTOR);
    for (i = 0U; i < BoardAssets_GetCatalogCount(); ++i) {
        BoardAssets_CatalogInfo spec;
        BoardAssets_Entry entry;
        BoardAssets_Entry planned;
        uint8_t present;
        uint8_t planned_ok;
        if (!BoardAssets_GetCatalogInfo(i, &spec)) continue;
        memset(&entry, 0, sizeof(entry));
        memset(&planned, 0, sizeof(planned));
        present = BoardAssets_GetEntry(spec.id, &entry);
        planned_ok = BoardAssets_GetPlannedEntry(spec.id, &planned);
        BSP_Printf("[ASSET] id=%lu name=%s present=%u fmt=%08lX off=%06lX plan=%06lX size=%lu align=%lu crc=%08lX flags=%02lX\r\n",
                   (unsigned long)spec.id, spec.name, (unsigned int)present,
                   (unsigned long)spec.format, (unsigned long)(present ? entry.offset : 0UL),
                   (unsigned long)(planned_ok ? planned.offset : 0UL),
                   (unsigned long)spec.size, (unsigned long)spec.alignment,
                   (unsigned long)(present ? entry.crc32 : 0UL), (unsigned long)spec.flags);
    }
}

/**
 * @brief 打印 UART 控制台帮助和有效页面范围。
 * @details 只使用 BSP_Printf() 入 TX 环形缓冲，不执行阻塞式 UART 发送；即使日志较长也不会
 *          阻塞 LCD/DSP 主循环，环形缓冲空间不足时由 UART BSP 自己统计 printf 丢弃次数。
 */
static void app_print_help(void)
{
    /* BSP_Printf() 的单条格式化上限是 511B；帮助信息按功能拆行，避免超长首行被整条丢弃并污染 printfDrop。 */
    BSP_Printf("commands: status | lcd test [1..1000] | lcd test stop | lcd fps [1..120] | lcd fps stop | page 0..%u | cube | lvgl | lvgl scene 0..%u|auto | next | prev | auto on|off | help\r\n",
               (unsigned int)(APP_PAGE_COUNT - 1U), (unsigned int)(LVGL_DEMO_SCENE_COUNT - 1U));
    BSP_Printf("commands(lvgl): lvgl bench [1..%u] | lvgl bench opt [cache|threshold|both|residual|invbatch|invprof|tiles|tileprof|batch|batchprof|direct|directprof|max|maxprof|ultra|ultraprof|pipe|pipeprof|fastspi|fastprof|churnfast|sat15|release] [1..%u] | lvgl bench profile [%u..%u] | lvgl bench stop\r\n",
               (unsigned int)LVGL_BENCHMARK_MAX_SECONDS,
               (unsigned int)LVGL_BENCHMARK_MAX_SECONDS,
               (unsigned int)LVGL_BENCHMARK_PROFILE_MIN_SECONDS,
               (unsigned int)LVGL_BENCHMARK_MAX_SECONDS);
    BSP_Printf("commands(camera): camera | cam test [1..1000] | cam mirror/flip on|off | cam sat/bright/contrast -2..2 | cam effect normal|negative|bw|bwneg | cam colorbar on|off\r\n");
    BSP_Printf("commands(asset): asset list (metadata/catalog only; no large payload read)\r\n");
    BSP_Printf("TFT: boot autorun=%u; lcd test includes visual patterns + %us animation FPS + DBUF/DMA stress\r\n",
               (unsigned int)APP_LCD_TEST_AUTORUN_ON_BOOT,
               (unsigned int)APP_LCD_TEST_DEFAULT_FPS_SECONDS);
    BSP_Printf("pages: 0=system; %u..%u=signal; %u..%u=DSP; %u..%u=Lissajous XY; %u=3D cube; %u=LVGL; %u=camera\r\n",
               (unsigned int)APP_PAGE_SIGNAL_FIRST, (unsigned int)(APP_PAGE_DSP_FIRST - 1U),
               (unsigned int)APP_PAGE_DSP_FIRST, (unsigned int)(APP_PAGE_XY_FIRST - 1U),
               (unsigned int)APP_PAGE_XY_FIRST, (unsigned int)(APP_PAGE_CUBE - 1U),
               (unsigned int)APP_PAGE_CUBE, (unsigned int)APP_PAGE_LVGL,
               (unsigned int)APP_PAGE_CAMERA);
    BSP_Printf("XY dynamic: phase sweep + 1:1/1:2/2:3/3:4/3:5/4:5 morphing + moving dot\r\n");
    BSP_Printf("LVGL Production: LVGL_Port_Init auto-enables stock DMA2D + FULL invalidation batching + deadline gate + 15ms timers + wire pipeline + SPI-FAST/FTH4; standard LVGL pages need no Stage flags. Scene 8 additionally uses validated 128-sprite Direct-RGB565 + exact-363 Ultra.\r\n");
    BSP_Printf("LVGL bench: historical modes remain unchanged for A/B; 'opt release N' (alias 'rc') is the Production release gate: 363 real animations + Direct-RGB565 + churn-fast + 15ms + wire-pipe + SPI-FAST/FTH4.\r\n");
    BSP_Printf("LVGL profile: 7 same-size no-churn phases (full/no-shadow/no-round/no-text/no-rotation/sprite-rot/dma2d-flat); diagnostic only, normal bench remains the unbiased FPS result.\r\n");
    BSP_Printf("LVGL scenes: 0=particles 1=equalizer 2=cards 3=text 4=bubbles 5=scanlines 6=comets 7=parallax 8=stress; manual scene locks selection, 'lvgl scene auto' resumes 6s rotation\r\n");
}

/**
 * @brief 非阻塞消费最多一条 UART 文本命令，并更新应用层控制面状态。
 *
 * @details `BSP_UART_ReadLine()` 返回0时立即退出，保证主循环不会等待用户输入；返回-1表示
 * 一条超长/非法文本已经被 UART BSP 安全丢弃，此处只打印提示。页面切换通过 app_select_page()
 * 统一执行，不直接操作 LCD DMA 事务。命令处理函数中禁止加入长时间同步算法。
 */
static void app_command_service(void)
{
    /* 局部变量：`line_status`：串口命令行读取结果；区分“无完整行”“读取到命令”“输入过长/错误”等状态。 */
    int line_status = BSP_UART_ReadLine(s_command, sizeof(s_command));
    if (line_status == 0) return;
    if (line_status < 0) {
        BSP_Printf("[UART] invalid/too-long command discarded\r\n");
        return;
    }

    if (strcmp(s_command, "status") == 0) {
        app_print_status();
    } else if (strcmp(s_command, "asset list") == 0) {
        app_print_asset_list();
    } else if (strcmp(s_command, "help") == 0) {
        app_print_help();
    } else if (strcmp(s_command, "lcd test stop") == 0 || strcmp(s_command, "lcd fps stop") == 0) {
        if (s_lcd_test.active) app_lcd_test_cancel("user");
        else BSP_Printf("[LCDTEST] not active\r\n");
    } else if (strcmp(s_command, "lcd fps") == 0 || strncmp(s_command, "lcd fps ", 8U) == 0) {
        /* 局部变量：`seconds`：当前超时、驻留或运行时长，单位秒；用于本次状态机时间判断。 */
        uint32_t seconds = APP_LCD_TEST_DEFAULT_FPS_SECONDS;
        if (s_command[7] != '\0') {
            /* 局部变量：`end`：本条数值命令调用 `strtoul()` 后的尾后解析指针；只有完整消费到字符串结尾才接受参数。 */
            char *end = NULL;
            unsigned long parsed = strtoul(&s_command[8], &end, 10);
            if (end == &s_command[8] || *end != '\0' || parsed < 1UL || parsed > APP_LCD_TEST_MAX_FPS_SECONDS) {
                BSP_Printf("[LCDFPS] usage: lcd fps [1..%u]\r\n", (unsigned int)APP_LCD_TEST_MAX_FPS_SECONDS);
                return;
            }
            seconds = (uint32_t)parsed;
        }
        app_lcd_fps_test_start(seconds);
    } else if (strcmp(s_command, "lcd test") == 0 || strncmp(s_command, "lcd test ", 9U) == 0) {
        /* 局部变量：`frames`：LCD 压力自检计划提交的目标帧数；可由命令参数覆盖，范围在解析后校验。 */
        uint32_t frames = APP_LCD_TEST_DEFAULT_STRESS_FRAMES;
        if (s_command[8] != '\0') {
            /* 局部变量：`end`：本条数值命令调用 `strtoul()` 后的尾后解析指针；只有完整消费到字符串结尾才接受参数。 */
            char *end = NULL;
            unsigned long parsed = strtoul(&s_command[9], &end, 10);
            if (end == &s_command[9] || *end != '\0' || parsed < 1UL || parsed > APP_LCD_TEST_MAX_STRESS_FRAMES) {
                BSP_Printf("[LCDTEST] usage: lcd test [1..%u]\r\n", (unsigned int)APP_LCD_TEST_MAX_STRESS_FRAMES);
                return;
            }
            frames = (uint32_t)parsed;
        }
        app_lcd_test_start(frames);
    } else if (strcmp(s_command, "auto on") == 0) {
        s_auto_pages = 1U;
        s_page_started_ms = HAL_GetTick();
        BSP_Printf("[APP] auto pages ON\r\n");
    } else if (strcmp(s_command, "auto off") == 0) {
        s_auto_pages = 0U;
        BSP_Printf("[APP] auto pages OFF\r\n");
    } else if (strcmp(s_command, "cube") == 0) {
        app_select_page(APP_PAGE_CUBE, 1U);
        BSP_Printf("[APP] 3D cube page=%u auto=OFF\r\n", (unsigned int)APP_PAGE_CUBE);
    } else if (strcmp(s_command, "lvgl bench stop") == 0) {
        LVGL_Benchmark_Stop();
    } else if (strcmp(s_command, "lvgl bench profile") == 0 ||
               strncmp(s_command, "lvgl bench profile ", 19U) == 0) {
        /* 局部变量：`seconds`：当前超时、驻留或运行时长，单位秒；用于本次状态机时间判断。 */
        uint32_t seconds = LVGL_BENCHMARK_PROFILE_DEFAULT_SECONDS;
        if (s_command[18] != '\0') {
            /* 局部变量：`end`：本条数值命令调用 `strtoul()` 后的尾后解析指针；只有完整消费到字符串结尾才接受参数。 */
            char *end = NULL;
            unsigned long parsed = strtoul(&s_command[19], &end, 10);
            if (end == &s_command[19] || *end != '\0' ||
                parsed < LVGL_BENCHMARK_PROFILE_MIN_SECONDS || parsed > LVGL_BENCHMARK_MAX_SECONDS) {
                BSP_Printf("[LVGLPROF] usage: lvgl bench profile [%u..%u]\r\n",
                           (unsigned int)LVGL_BENCHMARK_PROFILE_MIN_SECONDS,
                           (unsigned int)LVGL_BENCHMARK_MAX_SECONDS);
                return;
            }
            seconds = (uint32_t)parsed;
        }
        if (!app_lvgl_page_available() || !LVGL_Demo_IsProductionReady()) {
            BSP_Printf("[LVGLPROF] unavailable prod=%u demo=%u demoProd=%u stage=%u\r\n",
                       LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(), LVGL_Demo_IsProductionReady(),
                       (unsigned int)LVGL_Port_GetInitStatus());
        } else {
            app_select_page(APP_PAGE_LVGL, 1U);
            if (!LVGL_Benchmark_StartProfile(seconds)) BSP_Printf("[LVGLPROF] start rejected\r\n");
        }
    } else if (strcmp(s_command, "lvgl bench opt") == 0 ||
               strncmp(s_command, "lvgl bench opt ", 15U) == 0) {
        /* 局部变量：`seconds`：当前超时、驻留或运行时长，单位秒；用于本次状态机时间判断。 */
        uint32_t seconds = LVGL_BENCHMARK_DEFAULT_SECONDS;
        /* 局部变量：`mode`：`lvgl bench opt` 命令解析得到的历史优化对照模式；只传给基准测试，不改变普通业务页的生产环境默认策略。 */
        LVGL_BenchmarkOptimizationMode mode = LVGL_BENCHMARK_OPT_STAGE4_STOCK;
        if (!app_parse_lvgl_opt_bench(s_command, &mode, &seconds)) {
            BSP_Printf("[LVGLBENCH] usage: lvgl bench opt [cache|threshold|both|residual|invbatch|invprof|tiles|tileprof|batch|batchprof|direct|directprof|max|maxprof|ultra|ultraprof|pipe|pipeprof|fastspi|fastprof|churnfast|sat15|release] [1..%u]\r\n",
                       (unsigned int)LVGL_BENCHMARK_MAX_SECONDS);
            return;
        }
        if (!app_lvgl_page_available() || !LVGL_Demo_IsProductionReady()) {
            BSP_Printf("[LVGLBENCH] unavailable prod=%u demo=%u demoProd=%u stage=%u\r\n",
                       LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(), LVGL_Demo_IsProductionReady(),
                       (unsigned int)LVGL_Port_GetInitStatus());
        } else {
            app_select_page(APP_PAGE_LVGL, 1U);
            if (!LVGL_Benchmark_StartOptimizedMode(seconds, mode))
                BSP_Printf("[LVGLBENCH] optimized start rejected\r\n");
        }
    } else if (strcmp(s_command, "lvgl bench") == 0 || strncmp(s_command, "lvgl bench ", 11U) == 0) {
        /* 局部变量：`seconds`：当前超时、驻留或运行时长，单位秒；用于本次状态机时间判断。 */
        uint32_t seconds = LVGL_BENCHMARK_DEFAULT_SECONDS;
        if (s_command[10] != '\0') {
            /* 局部变量：`end`：本条数值命令调用 `strtoul()` 后的尾后解析指针；只有完整消费到字符串结尾才接受参数。 */
            char *end = NULL;
            unsigned long parsed = strtoul(&s_command[11], &end, 10);
            if (end == &s_command[11] || *end != '\0' || parsed < 1UL || parsed > LVGL_BENCHMARK_MAX_SECONDS) {
                BSP_Printf("[LVGLBENCH] usage: lvgl bench [1..%u]\r\n", (unsigned int)LVGL_BENCHMARK_MAX_SECONDS);
                return;
            }
            seconds = (uint32_t)parsed;
        }
        if (!app_lvgl_page_available() || !LVGL_Demo_IsProductionReady()) {
            BSP_Printf("[LVGLBENCH] unavailable prod=%u demo=%u demoProd=%u stage=%u\r\n",
                       LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(), LVGL_Demo_IsProductionReady(),
                       (unsigned int)LVGL_Port_GetInitStatus());
        } else {
            app_select_page(APP_PAGE_LVGL, 1U);
            if (!LVGL_Benchmark_Start(seconds)) BSP_Printf("[LVGLBENCH] start rejected\r\n");
        }
    } else if (strncmp(s_command, "lvgl scene ", 11U) == 0) {
        if (strcmp(&s_command[11], "auto") == 0) {
            if (!app_lvgl_page_available()) {
                BSP_Printf("[LVGL] scene unavailable prod=%u demo=%u stage=%u\r\n",
                           LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(),
                           (unsigned int)LVGL_Port_GetInitStatus());
            } else if (LVGL_Benchmark_IsActive()) {
                BSP_Printf("[LVGL] scene locked by benchmark; use lvgl bench stop first\r\n");
            } else {
                app_select_page(APP_PAGE_LVGL, 1U);
                LVGL_Demo_SetAutoScene(1U);
                BSP_Printf("[LVGL] scene auto=ON current=%u %s period=6s\r\n",
                           (unsigned int)LVGL_Demo_GetScene(),
                           LVGL_Demo_GetSceneName(LVGL_Demo_GetScene()));
            }
        } else {
            /* 局部变量：`end`：本条数值命令调用 `strtoul()` 后的尾后解析指针；只有完整消费到字符串结尾才接受参数。 */
            char *end = NULL;
            unsigned long scene = strtoul(&s_command[11], &end, 10);
            if (end == &s_command[11] || *end != '\0' || scene >= LVGL_DEMO_SCENE_COUNT) {
                BSP_Printf("[LVGL] usage: lvgl scene 0..%u|auto\r\n", (unsigned int)(LVGL_DEMO_SCENE_COUNT - 1U));
            } else if (!app_lvgl_page_available()) {
                BSP_Printf("[LVGL] scene unavailable prod=%u demo=%u stage=%u\r\n",
                           LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(),
                           (unsigned int)LVGL_Port_GetInitStatus());
            } else if (LVGL_Benchmark_IsActive()) {
                BSP_Printf("[LVGL] scene locked by benchmark; use lvgl bench stop first\r\n");
            } else {
                app_select_page(APP_PAGE_LVGL, 1U);
                if (LVGL_Demo_SelectScene((uint8_t)scene))
                    BSP_Printf("[LVGL] scene=%lu %s auto=OFF\r\n", scene, LVGL_Demo_GetSceneName((uint8_t)scene));
                else
                    BSP_Printf("[LVGL] scene select failed\r\n");
            }
        }
    } else if (strcmp(s_command, "lvgl") == 0) {
        if (!app_lvgl_page_available()) {
            /* 局部变量：`mem`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
            LVGL_PortMemoryInfo mem;
            LVGL_Port_GetMemoryInfo(&mem);
            BSP_Printf("[LVGL] unavailable prod=%u demo=%u stage=%u mpuWT=%u heap/free/big=%lu/%lu/%lu probe=0x%08lX extra=0x%08lX pools=%u/%u lim/chunk=%lu/%lu\r\n",
                       LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(),
                       (unsigned int)LVGL_Port_GetInitStatus(), (unsigned int)mem.wt_mpu_ready,
                       (unsigned long)mem.total_size, (unsigned long)mem.free_size,
                       (unsigned long)mem.free_biggest_size,
                       (unsigned long)mem.probe_address, (unsigned long)mem.extra_pool_address,
                       (unsigned int)mem.extra_pool_count, (unsigned int)mem.extra_pool_target_count,
                       (unsigned long)mem.tlsf_pool_limit, (unsigned long)mem.extra_pool_chunk_size);
        } else {
            /* 局部变量：`demo_now`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
            LVGL_DemoStats demo_now;
            app_select_page(APP_PAGE_LVGL, 1U);
            LVGL_Demo_GetStats(&demo_now);
            /* `app_select_page(...,1)` 只关闭应用层层页面轮播；LVGL 演示内部还有独立的场景自动轮播。
             * 因此命令输出必须把两层 auto 状态分别打印，避免应用层已显示 auto=OFF、但演示仍每 6 s 切场景时造成误解。 */
            BSP_Printf("[APP] LVGL page=%u pageAuto=OFF demoSceneAuto=%u\r\n",
                       (unsigned int)APP_PAGE_LVGL, (unsigned int)demo_now.auto_scene);
        }
    } else if (strcmp(s_command, "camera") == 0) {
        app_select_page(APP_PAGE_CAMERA, 1U);
        BSP_Printf("[APP] camera page=%u auto=OFF\r\n", (unsigned int)APP_PAGE_CAMERA);
    } else if (strcmp(s_command, "cam test") == 0 || strncmp(s_command, "cam test ", 9U) == 0) {
        /* 局部变量：`frames`：摄像头 smoke test 期望采集/验证的完整帧数；默认 32，可由命令行设为 1..1000。 */
        uint32_t frames = 32U;
        if (s_command[8] != '\0') {
            /* 局部变量：`end`：本条数值命令调用 `strtoul()` 后的尾后解析指针；只有完整消费到字符串结尾才接受参数。 */
            char *end = NULL;
            unsigned long parsed = strtoul(&s_command[9], &end, 10);
            if (end == &s_command[9] || *end != '\0' || parsed < 1UL || parsed > 1000UL) {
                BSP_Printf("[CAMTEST] usage: cam test [1..1000]\r\n");
                return;
            }
            frames = (uint32_t)parsed;
        }
        app_camera_test_start(frames);
    } else if (strcmp(s_command, "cam mirror on") == 0 || strcmp(s_command, "cam mirror off") == 0) {
        /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
        uint8_t on = (uint8_t)(strcmp(s_command, "cam mirror on") == 0);
        BSP_Printf("[CAM] mirror %s rc=%d\r\n", on ? "ON" : "OFF", (int)app_camera_set_orientation(1U, on));
    } else if (strcmp(s_command, "cam flip on") == 0 || strcmp(s_command, "cam flip off") == 0) {
        /* 局部变量：`on`：调用者的启用请求归一化得到的 0/1 开关值，用于后续状态更新。 */
        uint8_t on = (uint8_t)(strcmp(s_command, "cam flip on") == 0);
        BSP_Printf("[CAM] flip %s rc=%d\r\n", on ? "ON" : "OFF", (int)app_camera_set_orientation(0U, on));
    } else if (strncmp(s_command, "cam sat ", 8U) == 0 ||
               strncmp(s_command, "cam bright ", 11U) == 0 ||
               strncmp(s_command, "cam contrast ", 13U) == 0) {
        /* 局部变量：`arg`：摄像头等级命令中数值参数子串的首地址，指向 `s_command` 内部且只在本次解析期间有效。 */
        const char *arg;
        /* 局部变量：`setter`：根据命令名称选择出的摄像头级别参数设置函数指针；统一处理亮度/对比度/饱和度命令。 */
        AppCameraLevelSetter setter;
        /* 局部变量：`name`：与当前摄像头等级设置接口对应的短命令名，仅用于串口结果日志。 */
        const char *name;
        /* 局部变量：`end`：本条数值命令调用 `strtol()/strtoul()` 后的尾后解析指针；用于拒绝尾随垃圾字符。 */
        char *end = NULL;
        /* 局部变量：`value`：摄像头亮度/对比度/饱和度命令解析得到的有符号等级；仅在验证为 -2..+2 后再收窄成 `int8_t`。 */
        long value;
        if (strncmp(s_command, "cam sat ", 8U) == 0) { arg = s_command + 8; setter = OV2640_SetSaturation; name = "sat"; }
        else if (strncmp(s_command, "cam bright ", 11U) == 0) { arg = s_command + 11; setter = OV2640_SetBrightness; name = "bright"; }
        else { arg = s_command + 13; setter = OV2640_SetContrast; name = "contrast"; }
        value = strtol(arg, &end, 10);
        if (end == arg || *end != '\0' || value < -2L || value > 2L)
            BSP_Printf("[CAM] %s must be -2..2\r\n", name);
        else
            BSP_Printf("[CAM] %s=%ld rc=%d\r\n", name, value, (int)app_camera_set_level(setter, (int8_t)value));
    } else if (strncmp(s_command, "cam colorbar ", 13U) == 0) {
        /* 局部变量：`arg`：`cam colorbar ` 前缀后的只读参数子串，只允许 `on/off`。 */
        const char *arg = s_command + 13;
        /* 局部变量：`enable`：由命令参数解析出的 0/1 开关值，用于摄像头 colorbar 等布尔设置。 */
        uint8_t enable;
        /* 局部变量：`restart`：修改 sensor 参数前摄像头是否正在连续采集；若为 1，设置完成后尝试恢复连续采集。 */
        uint8_t restart;
        /* 局部变量：`rc`：本次子步骤返回结果/状态码；仅用于决定后续成功、回退或错误分支。 */
        int8_t rc;
        if (strcmp(arg, "on") == 0) enable = 1U;
        else if (strcmp(arg, "off") == 0) enable = 0U;
        else { BSP_Printf("[CAM] usage: cam colorbar on|off\r\n"); return; }
        if (!s_camera_ready) { BSP_Printf("[CAM] offline\r\n"); return; }
        restart = (uint8_t)(OV2640_IsStreaming() ? 1U : 0U);
        if (restart) OV2640_StopStreaming();
        rc = OV2640_SetColorBar(enable);
        if (restart && OV2640_StartStreaming() != OV2640_STATUS_OK) {
            /* 不吞掉恢复连续采集失败；`OV2640_StartStreaming()` 会保留连续采集请求并由 `OV2640_Service()` 退避恢复。 */
            rc = OV2640_STATUS_ERROR;
        }
        BSP_Printf("[CAM] colorbar=%s %s\r\n", enable ? "ON" : "OFF",
                   (rc == OV2640_STATUS_OK) ? "OK" : "FAIL");
    } else if (strncmp(s_command, "cam effect ", 11U) == 0) {
        /* 局部变量：`arg`：`cam effect ` 前缀后的效果名称子串，用于映射到 `OV2640_Effect`。 */
        const char *arg = s_command + 11;
        /* 局部变量：`effect`：由用户文本解析得到的 OV2640 图像效果枚举。 */
        OV2640_Effect effect;
        /* 局部变量：`valid`：效果名称是否成功映射到支持的 `OV2640_Effect` 枚举；未知名称时置 0 并只打印用法。 */
        uint8_t valid = 1U;
        if (strcmp(arg, "normal") == 0) effect = OV2640_EFFECT_NORMAL;
        else if (strcmp(arg, "negative") == 0) effect = OV2640_EFFECT_NEGATIVE;
        else if (strcmp(arg, "bw") == 0) effect = OV2640_EFFECT_BW;
        else if (strcmp(arg, "bwneg") == 0) effect = OV2640_EFFECT_BW_NEGATIVE;
        else { effect = OV2640_EFFECT_NORMAL; valid = 0U; }
        if (!valid) BSP_Printf("[CAM] effect: normal|negative|bw|bwneg\r\n");
        else BSP_Printf("[CAM] effect %s rc=%d\r\n", arg, (int)app_camera_set_effect(effect));
    } else if (strcmp(s_command, "next") == 0) {
        uint8_t next = app_find_available_page(
            (uint8_t)(((uint32_t)s_page + 1U) % (uint32_t)APP_PAGE_COUNT), 1);
        app_select_page(next, 1U);
        BSP_Printf("[APP] page=%u auto=OFF\r\n", (unsigned int)next);
    } else if (strcmp(s_command, "prev") == 0) {
        uint8_t prev = app_find_available_page(
            (s_page == 0U) ? (uint8_t)(APP_PAGE_COUNT - 1U) : (uint8_t)(s_page - 1U), -1);
        app_select_page(prev, 1U);
        BSP_Printf("[APP] page=%u auto=OFF\r\n", (unsigned int)prev);
    } else if (strncmp(s_command, "page ", 5U) == 0) {
        /* 局部变量：`end`：本条数值命令调用 `strtol()/strtoul()` 后的尾后解析指针；用于拒绝尾随垃圾字符。 */
        char *end = NULL;
        unsigned long page = strtoul(&s_command[5], &end, 10);
        if (end != &s_command[5] && *end == '\0' && page < APP_PAGE_COUNT) {
            if (!app_page_available((uint8_t)page)) {
                BSP_Printf("[APP] page=%lu unavailable prod=%u demo=%u stage=%u\r\n", page,
                           LVGL_Port_IsProductionReady(), LVGL_Demo_IsInitialized(),
                           (unsigned int)LVGL_Port_GetInitStatus());
            } else {
                app_select_page((uint8_t)page, 1U);
                BSP_Printf("[APP] page=%lu auto=OFF\r\n", page);
            }
        } else {
            BSP_Printf("[APP] page must be 0..%u\r\n", (unsigned int)(APP_PAGE_COUNT - 1U));
        }
    } else {
        BSP_Printf("[APP] unknown command: %s\r\n", s_command);
        app_print_help();
    }
}

/**
 * @brief 仅根据 LCD 逻辑宽高推导摄像头采集尺寸和显示映射。
 *
 * @details 业务层不再写死240：优先选择“不旋转且传感器能直接覆盖”的采集；若 LCD 是
 * 传感器 320x240 的转置尺寸（典型240x320竖屏），则自动交换采集宽高并选择90度旋转。
 * 这样修改 lcd.h 的 LCD_PANEL_TYPE 后，摄像头/DMA/显示映射会一起重新推导。

 * @param capture_w 输出 DCMI/OV2640 采集宽度，单位像素。
 * @param capture_h 输出 DCMI/OV2640 采集高度，单位像素。
 * @param map 输出摄像头->LCD 映射方式（直拷或顺时针 90° 旋转）。
 */
static uint8_t app_camera_plan_from_lcd(uint16_t *capture_w, uint16_t *capture_h, AppCameraMap *map)
{
    /* 局部变量：`lcd_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
    uint16_t lcd_w = LCD_GetWidth();
    /* 局部变量：`lcd_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
    uint16_t lcd_h = LCD_GetHeight();

    if (capture_w == NULL || capture_h == NULL || map == NULL) return 0U;
    if ((lcd_w & 3U) != 0U || (lcd_h & 3U) != 0U) return 0U;

    if (lcd_w <= OV2640_SENSOR_WIDTH && lcd_h <= OV2640_SENSOR_HEIGHT) {
        *capture_w = lcd_w;
        *capture_h = lcd_h;
        *map = APP_CAMERA_MAP_DIRECT;
        return 1U;
    }
    if (lcd_h <= OV2640_SENSOR_WIDTH && lcd_w <= OV2640_SENSOR_HEIGHT) {
        *capture_w = lcd_h;
        *capture_h = lcd_w;
        *map = APP_CAMERA_MAP_ROTATE_90_CW;
        return 1U;
    }
    return 0U;
}

/** 只读获取完整的 LVGL 生产环境策略/健康状态；本函数绝不重新配置 RCC、MPU、DMA 或其它硬件。 */
static uint32_t app_lvgl_production_health_mask(void)
{
    /* 局部变量：`fail`：当前健康检查累计的失败位掩码；每一位代表一个独立生产环境合同。 */
    uint32_t fail;
    /* 局部变量：`prod`：LVGL 移植层生产环境状态快照；用于把移植层内部详细状态折叠成应用层层健康位。 */
    LVGL_PortProductionStatus prod;
    memset(&prod, 0, sizeof(prod));
    LVGL_Port_GetProductionStatus(&prod);
    fail = prod.health_mask;

    if (!LVGL_Demo_IsInitialized()) {
        fail |= APP_LVGL_PROD_FAIL_DEMO_NOT_INITIALIZED;
        return fail;
    }
    if (!LVGL_Demo_IsProductionReady()) fail |= APP_LVGL_PROD_FAIL_DEMO_POLICY;
    {
        AppFonts_Stats font_stats;
        AppFonts_GetStats(&font_stats);
        if (!font_stats.all_ready) fail |= APP_LVGL_PROD_FAIL_FONT_POLICY;
    }
    return fail;
}

/**
 * @brief 初始化整个业务层状态，并启动 UART/LCD/DSP 三个上层模块。
 *
 * @details
 * 调用顺序固定为 FaultDiag -> UART -> DSP -> W25Q64资源 -> LCD/LVGL/摄像头：UART 尽早可用于报告后续初始化状态；DSP 初始化
 * 只建立 CMSIS-DSP 软件实例；LCD_Init() 最后执行面板上电命令。所有 SDRAM 大对象只声明所属
 * 区域，具体地址/偏移由链接脚本自动分配；因为 SDRAM 段是 UNINIT，这里不能假设它们上电自动为 0；
 * 各 BSP 会显式初始化自己真正依赖的状态。
 *
 * @warning 只能在 CubeMX 已完成 FMC/SPI/UART/DMA/DMA2D 初始化以后调用。重复调用会重新清状态，
 *          不应被当作运行时“软复位”接口使用。
 */
void App_Init(void)
{
    /* 局部变量：`lvgl_prod_ready`：`LVGL_Port_Init()` 的完整生产环境初始化结果；1 才允许继续初始化演示，0 表示移植层未达到发布健康合同。 */
    uint8_t lvgl_prod_ready;
    /* 局部变量：`lvgl_cold_assets_ready`：两套 LVGL sprite atlas 是否已经在 IWDG 启动前进入 WB-SDRAM hot cache。 */
    uint8_t lvgl_cold_assets_ready = 0U;
    /* 局部变量：`assets_status`：板载 W25Q64 资源层初始化结果；失败不会阻止 LCD/LVGL 启动，但 LCD 文本会退化到问号字形。 */
    BoardAssets_Status assets_status;

    /* 必须在 UART RX DMA/IRQ 启动前完成 MSP 水位标记；FaultDiag_Init 内部也会屏蔽 IRQ，双重防护。 */
    FaultDiag_Init();
    BSP_UART_Init();
    BSP_Printf("\r\nSTM32H743 LCD/UART/DSP runtime\r\n");
    BSP_Printf("RESET: flags=0x%08lX previousIWDG=%u\r\n",
               (unsigned long)FaultDiag_GetBootResetFlags(),
               (unsigned int)FaultDiag_WasWatchdogReset());
    BSP_Printf("FMC: kernel=%luMHz SDRAM=%luMHz CAS3 BL2 RPIPE1 refresh=%lu (board-qualified OC)\r\n",
               (unsigned long)(BSP_SDRAM_FMC_KERNEL_HZ / 1000000UL),
               (unsigned long)(BSP_SDRAM_SDCLK_HZ / 1000000UL),
               (unsigned long)BSP_SDRAM_REFRESH_COUNT);
    BSP_Printf("UART1: 2000000 8N1 TX/RX DMA; LCD: %s logical=%ux%u native DMA2D + wire bridge + SPI5 runtime-truthed packed-DMA double-buffer\r\n",
               LCD_PANEL_NAME, (unsigned int)LCD_GetWidth(), (unsigned int)LCD_GetHeight());

    DSP_Demo_Init();
    BSP_Printf("DSP: %s ready=%u; signal=%u dsp=%u lissajous=%u\r\n",
               DSP_Demo_GetBackendName(), DSP_Demo_IsReady(),
               (unsigned int)DSP_SIGNAL_COUNT, (unsigned int)DSP_PROCESS_COUNT,
               (unsigned int)DSP_LISSAJOUS_COUNT);

    /* LCD 直接绘字依赖 6x12 字模，因此先建立板载 W25Q64 资源层。完整字体只在这里从外部
     * Flash 读取一次到 AXI SRAM；后续 LCD/LVGL 热路径不会执行 QSPI 轮询。 */
    assets_status = BoardAssets_Init();
    /* 普通业务资源 SDK 只封装 Asset ID -> CRC hot-cache，不触碰 QSPI 配置；即使当前包缺失也初始化统计，
     * 后续 PrepareCache 会返回明确的 BoardAssets 状态而不会退化成硬编码 offset。 */
    AppAssets_Init();
    /* UI 字体同样遵守 W25Q64 cold -> SDRAM hot：正常 HAS2 包在 LVGL 初始化前一次性加载。
     * Factory 首刷首次缺包时这里会安全失败，整包写完后下方会再调用一次并发布字体。 */
    (void)AppFonts_Init();
#if APP_ASSETS_BOOT_STORAGE_SELFTEST
    {
        AppAssets_StorageTestResult storage_test;
        AppAssets_StorageTestStatus storage_test_status = AppAssets_RunStorageSelfTest(&storage_test);
        BSP_Printf("W25 SELFTEST: %s qspi=%s off=%08lX sector=%06lX (development-only, before IWDG)\r\n",
                   AppAssets_GetStorageTestStatusName(storage_test_status),
                   BSP_W25Q64_GetStatusName(storage_test.qspi_status),
                   (unsigned long)storage_test.first_problem_offset,
                   (unsigned long)BOARD_ASSETS_SELFTEST_SECTOR);
    }
#endif
    {
        BoardAssets_Stats assets;
        BSP_W25Q64_Stats qspi;
        BoardAssets_GetStats(&assets);
        BSP_W25Q64_GetStats(&qspi);
        BSP_Printf("QSPI: W25Q64 ready=%u JEDEC=%06lX kernel=%luHz bus=%luHz geom/contract=%u/%u SR=%02X/%02X/%02X sr3Pol/Sup/Val=%u/%u/%u prot/wps=%u/%u assetInit=%u pkg=%u legacy=%u fontReady=%u ver=%lu crc=%08lX/%08lX factory=%u/%u\r\n",
                   (unsigned int)qspi.ready, (unsigned long)qspi.jedec_id,
                   (unsigned long)qspi.kernel_hz, (unsigned long)qspi.bus_hz,
                   (unsigned int)qspi.geometry_valid, (unsigned int)qspi.contract_valid, (unsigned int)qspi.last_status1,
                   (unsigned int)qspi.last_status2, (unsigned int)qspi.last_status3,
                   (unsigned int)qspi.status3_policy, (unsigned int)qspi.status3_supported,
                   (unsigned int)qspi.status3_valid,
                   (unsigned int)qspi.array_protected, (unsigned int)qspi.individual_block_protect,
                   (unsigned int)assets_status,
                   (unsigned int)assets.package_ready, (unsigned int)assets.legacy_v1,
                   (unsigned int)assets.font_ready, (unsigned long)assets.asset_version,
                   (unsigned long)assets.actual_font_crc32, (unsigned long)assets.expected_font_crc32,
                   (unsigned int)assets.factory_support, (unsigned int)assets.factory_provisioned);
    }

    LCD_Init();
    {
        /* 局部变量：`spi_bus`：当前 SPI 配置/状态读回临时值，用于运行时合同核对。 */
        LCD_SpiBusStats spi_bus;
        LCD_GetSpiBusStats(&spi_bus);
        BSP_Printf("LCD SPI5: actual kernel=%luHz baud=%luHz feed FTH=%lu DMA=%lu->%luB pack=%lux fifo=%lu fthRaw=0x%lX MB/PB=%lu/%lu HALerr/last=%lu/0x%08lX DMAerr/last=%lu/0x%08lX init=%u lastErr=%u\r\n",
                   (unsigned long)spi_bus.kernel_hz, (unsigned long)spi_bus.baud_hz,
                   (unsigned long)spi_bus.spi_fifo_threshold_data,
                   (unsigned long)spi_bus.dma_mem_data_bytes, (unsigned long)spi_bus.dma_periph_data_bytes,
                   (unsigned long)spi_bus.dma_packing_factor, (unsigned long)spi_bus.dma_fifo_enabled,
                   (unsigned long)spi_bus.dma_fifo_threshold, (unsigned long)spi_bus.dma_mem_burst,
                   (unsigned long)spi_bus.dma_periph_burst,
                   (unsigned long)spi_bus.hal_error_count, (unsigned long)spi_bus.hal_error_last,
                   (unsigned long)spi_bus.dma_error_count, (unsigned long)spi_bus.dma_error_last,
                   (unsigned int)LCD_IsInitialized(), (unsigned int)LCD_GetLastError());
    }
    lvgl_prod_ready = LVGL_Port_Init();
    /* 普通业务页面 SDK 只登记页面 owner/timer/动画生命周期，不重新初始化 LVGL，也不改变任何 Production 优化。 */
    AppLVGL_Init();
    if (lvgl_prod_ready && LVGL_Demo_Init()) {
        /* 两套 atlas 约 2.48MiB，另有 UI14/UI18/UI24 A8 AFN1 字体共 42,988 B；正式 HAS2 包从 W25Q64
         * 一次性读入 WB SDRAM。Factory 构建缺包时在这里生成 atlas，并把 6 个 required 资源自动布局首刷。
         * 此阶段仍在 IWDG 启动之前，不把合法首刷/预加载时延误判为死机。 */
        lvgl_cold_assets_ready = LVGL_Demo_PrepareColdAssets();
    }
    /* FactoryProvision() 成功会推进 BoardAssets generation；再次 Init 会让初次缺包的字体从新 HAS2 包加载，
     * 正式固件则只命中现有 AppAssets cache，不重复 QSPI 读取。 */
    (void)AppFonts_Init();
    LVGL_Benchmark_Init();
    {
        BoardAssets_Stats assets;
        LVGL_DemoProductionStatus demo_assets;
        BoardAssets_GetStats(&assets);
        LVGL_Demo_GetProductionStatus(&demo_assets);
        BSP_Printf("ASSET COLD: ready=%u pkg=%u legacy=%u ver=%lu entries=%u bytes=%lu font=%u rot/tile=%u/%u src=%u/%u factory=%u/%u err=%u(%s)\r\n",
                   (unsigned int)lvgl_cold_assets_ready, (unsigned int)assets.package_ready,
                   (unsigned int)assets.legacy_v1, (unsigned long)assets.asset_version,
                   (unsigned int)assets.entry_count, (unsigned long)assets.package_bytes,
                   (unsigned int)assets.font_ready, (unsigned int)assets.rot_atlas_present,
                   (unsigned int)assets.tile_atlas_present, (unsigned int)demo_assets.rot_cache_source,
                   (unsigned int)demo_assets.tile_cache_source, (unsigned int)assets.factory_support,
                   (unsigned int)assets.factory_provisioned, (unsigned int)assets.last_error,
                   BoardAssets_GetStatusName(assets.last_error));
        {
            AppFonts_Stats font_stats;
            AppFonts_GetStats(&font_stats);
            BSP_Printf("APP-FONT: ready=%u/%u all=%u UI14/18/24=%u/%u/%u last=%u\r\n",
                       (unsigned int)font_stats.ready_count, (unsigned int)APP_FONT_COUNT,
                       (unsigned int)font_stats.all_ready, (unsigned int)AppFonts_IsReady(APP_FONT_UI_14),
                       (unsigned int)AppFonts_IsReady(APP_FONT_UI_18), (unsigned int)AppFonts_IsReady(APP_FONT_UI_24),
                       (unsigned int)font_stats.last_error);
        }
    }
    {
        /* 局部变量：`mem`：当前诊断/策略结构的本地快照；用于与基线做差或生成报告，不回写原模块所有权状态。 */
        LVGL_PortMemoryInfo mem;
        LVGL_Port_GetMemoryInfo(&mem);
        BSP_Printf("LVGL: 9.5.0 init=%u stage=%u demo=%u mpuWT=%u heap/free/big=%lu/%lu/%lu probe=0x%08lX extra=0x%08lX pools=%u/%u guards=%u bad=%u fail=%lu lim/chunk=%lu/%lu FULL-DBUF standard-RGB565 WT-SDRAM + native DMA2D + wire bridge\r\n",
                   LVGL_Port_IsInitialized(), (unsigned int)LVGL_Port_GetInitStatus(), LVGL_Demo_IsInitialized(),
                   (unsigned int)mem.wt_mpu_ready,
                   (unsigned long)mem.total_size, (unsigned long)mem.free_size,
                   (unsigned long)mem.free_biggest_size,
                   (unsigned long)mem.probe_address, (unsigned long)mem.extra_pool_address,
                   (unsigned int)mem.extra_pool_count, (unsigned int)mem.extra_pool_target_count,
                   (unsigned int)mem.pool_guard_count, (unsigned int)mem.pool_guard_last_bad,
                   (unsigned long)mem.pool_guard_failures,
                   (unsigned long)mem.tlsf_pool_limit, (unsigned long)mem.extra_pool_chunk_size);
    }
    {
        /* 局部变量：`prod`：应用层启动阶段读取的 LVGL 移植层生产环境状态；用于启动日志和发布门禁。 */
        LVGL_PortProductionStatus prod;
        /* 局部变量：`demo_prod`：应用层启动阶段读取的 LVGL 演示生产环境状态；用于确认普通页面可直接使用已优化 LVGL。 */
        LVGL_DemoProductionStatus demo_prod;
        /* 局部变量：`health`：应用层启动阶段最终汇总的 LVGL 生产环境健康位掩码；非 0 时不会把 LVGL 页面当成正常可用页面。 */
        uint32_t health = app_lvgl_production_health_mask();
        LVGL_Port_GetProductionStatus(&prod);
        LVGL_Demo_GetProductionStatus(&demo_prod);
        BSP_Printf("LVGL PROD: ready=%u health=0x%08lX portHealth=0x%08lX applyFail=%lu timer=%lums wire/spi/feed/dwt=%u/%u/%u/%u demoProd=%u stressDirect=%u ultra=%u fallback=%lu\r\n",
                   (unsigned int)(prod.configured && health == 0U), (unsigned long)health,
                   (unsigned long)prod.health_mask, (unsigned long)prod.apply_failures,
                   (unsigned long)prod.timer_period_ms, (unsigned int)prod.wire_pipeline,
                   (unsigned int)prod.spi_fast_chain, (unsigned int)prod.spi_feed_valid,
                   (unsigned int)prod.dwt_cycle_counter,
                   (unsigned int)demo_prod.enabled, (unsigned int)demo_prod.stress_optimized,
                   (unsigned int)demo_prod.ultra_ready, (unsigned long)demo_prod.fallbacks);
    }
    {
        /* 局部变量：`cam_w`：当前图像/区域宽度，单位通常为像素；用于裁剪、步长或传输尺寸计算。 */
        uint16_t cam_w = 0U;
        /* 局部变量：`cam_h`：当前图像/区域高度，单位通常为像素/行；用于裁剪、步长或传输尺寸计算。 */
        uint16_t cam_h = 0U;
        /* 局部变量：`plan_ok`：摄像头采集尺寸/旋转/目标 LCD 区域的布局计划是否可安全执行；1=所有尺寸与缓存边界均满足，0=拒绝进入摄像头页。 */
        uint8_t plan_ok = app_camera_plan_from_lcd(&cam_w, &cam_h, &s_camera_map);
        s_camera_ready = (uint8_t)(plan_ok && (OV2640_Init(cam_w, cam_h) == OV2640_STATUS_OK));
        if (s_camera_ready) {
            /* 局部变量：`c`：摄像头初始化成功后的统计快照；用于打印传感器 ID、采集尺寸和 DMA 策略等启动信息。 */
            OV2640_Stats c;
            OV2640_GetStats(&c);
            BSP_Printf("CAM: OV2640 ID=%04X LCD=%ux%u capture=%ux%u map=%s DMA=%s NC-SDRAM\r\n",
                       (unsigned int)c.sensor_id,
                       (unsigned int)LCD_GetWidth(), (unsigned int)LCD_GetHeight(),
                       (unsigned int)cam_w, (unsigned int)cam_h,
                       (s_camera_map == APP_CAMERA_MAP_ROTATE_90_CW) ? "ROT90" : "DIRECT",
                       c.dma_strategy ? "DBM" : "CIRC");
        } else {
            BSP_Printf("CAM: OV2640 OFFLINE/UNSUPPORTED LCD=%ux%u (sensor max %ux%u)\r\n",
                       (unsigned int)LCD_GetWidth(), (unsigned int)LCD_GetHeight(),
                       (unsigned int)OV2640_SENSOR_WIDTH, (unsigned int)OV2640_SENSOR_HEIGHT);
        }
    }
    app_perf_init();
    s_runtime_guard_last_heap_check_ms = HAL_GetTick();
    s_runtime_guard_fail_mask = 0U;
    memset(&s_camera_test, 0, sizeof(s_camera_test));
    memset(&s_lcd_test, 0, sizeof(s_lcd_test));

    s_draw_index = 0U;
    s_prepared = 0U;
    s_static_page_sent = 0U;
    s_static_page_inflight = 0U;
    s_static_submit_frame_count = 0U;
    s_demo_frames = 0U;
    s_auto_pages = 1U;
    app_select_page(APP_PAGE_INFO, 0U);
    app_print_help();
#if (APP_LCD_TEST_AUTORUN_ON_BOOT != 0U)
    BSP_Printf("[LCDTEST] boot autorun enabled: starting full TFT validation\r\n");
    app_lcd_test_start(APP_LCD_TEST_DEFAULT_STRESS_FRAMES);
#endif

    /* 所有可能较慢的启动/传感器初始化完成后才启动 IWDG；以后只在 App_Run() 完整走完一轮且
     * 栈/allocator/LVGL 生命周期守护仍健康时刷新。这样看门狗监控的是真正运行期，而不会把合法启动时延当死机。 */
    BSP_Printf("WDG: IWDG1 start timeout~%lums config=%u previousReset=%u\r\n",
               (unsigned long)FAULT_DIAG_WATCHDOG_TIMEOUT_MS,
               (unsigned int)FaultDiag_WatchdogStart(),
               (unsigned int)FaultDiag_WasWatchdogReset());
}

/**
 * @brief 一个协作式服务检查点：只推进已有异步状态机，不做页面重绘或命令解析。
 * @details
 * 调用顺序是运行时合同：先消费 LCD/UART/摄像头的 IRQ/DMA 事件，再根据当前页面设置 LVGL
 * 活动状态，最后推进演示、LVGL 定时器/刷新提交和基准测试采样。App_Run() 在重型绘制前后各调用
 * 一次，减少 CASET/RASET/RAMWR、UART 与摄像头恢复事件被 CPU 绘图长时间饿死的机会。
 */
static void app_runtime_service_point(void)
{
    LCD_Service();
    BSP_UART_Service();
    OV2640_Service();
    LVGL_Port_SetActive((uint8_t)((s_page == APP_PAGE_LVGL) && !s_lcd_test.active));
    LVGL_Demo_Service();
    /* LCD 已在本检查点开头推进过；使用内部 AfterLCD 入口避免公共服务再次服务 LCD，
     * 从而保持阶段-20 已验证的协作式调度顺序与调用密度完全不变。 */
    LVGL_Port_ServiceAfterLCD();
    /* 事件/timer callback 内提出的页面关闭只能在 lv_timer_handler() 完整返回后真正释放对象树。 */
    AppLVGL_InternalServiceAtSafePoint();
    LVGL_Benchmark_Service();
}

/**
 * @brief 单次推进应用层协作式超级循环。
 *
 * @details
 * 每轮先服务 LCD/UART，再优先解析串口命令，最后才启动可能较重的页面绘制；渲染结束后再
 * 服务函数一次。这样命令不会排在整帧 DSP/AA 之后，同时短 CASET/RASET/RAMWR 阶段会优先
 * 推进到像素，使长像素 DMA 尽量与 CPU 绘下一帧重叠。以后增加更耗时 DSP 时应优先增加服务函数
 * 点，而不是把复杂 HAL 操作搬进 ISR。
 */
void App_Run(void)
{
    /* 先消费底层异步事件，使控制命令不必排在一整帧 DSP/AA 渲染之后。 */
    app_runtime_service_point();
    app_command_service();
    app_display_service();

    /* CPU 渲染完成后立即再给 DMA/错误恢复/LVGL 刷新提交一个推进机会。 */
    app_runtime_service_point();
    app_camera_test_service();
    app_perf_service();
    app_runtime_guard_service();

    /* 只允许在完整一轮超级循环结束后喂狗。任何函数永久阻塞、Fault 终点、栈 guard 破坏或
     * LVGL allocator red-zone 或对象生命周期门禁失败都会停止刷新，从而由 IWDG 把系统从“永久死机”变成可诊断的受控复位。 */
    if (s_runtime_guard_fail_mask == 0U) {
        FaultDiag_WatchdogRefresh();
    }
}
