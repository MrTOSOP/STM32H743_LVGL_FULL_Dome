/**
 * @file fault_diag.c
 * @brief Cortex-M7 故障现场捕获、栈水位监测和“绕开正常 UART 驱动”的最后机会诊断实现。
 *
 * @details
 * 本模块解决两类现场问题：一是平时估算 MSP 栈还剩多少安全余量；二是在 HardFault/MemManage/
 * BusFault/UsageFault 已经发生、正常应用层/BSP 可能不可信时，尽可能保存 PC/LR/CFSR/BFAR 等关键证据。
 *
 * `STACK$$Base/STACK$$Limit` 由 Arm 链接器根据启动阶段的 `STACK` 输入区域自动生成。FaultDiag_Init() 只填充“当前 MSP 以下且预留
 * 余量之后”的未使用区，避免写到活跃调用栈；以后通过从低地址向上寻找首个被改写的保护区填充值
 * 估算历史最大栈深。填充期间关闭 IRQ，因为所有普通异常同样会使用 MSP 并向下增长。
 *
 * 故障处理函数的 C 入口必须假设系统已经部分损坏：不使用 malloc、printf、BSP UART 环形缓冲、DMA、RTOS
 * 或复杂 HAL；只在确认 USART1 时钟和 UE 已开启时，用短超时轮询 TDR 做尽力式输出。无论 UART 是否
 * 可用，`g_fault_diag_record` 都先保存现场，调试器可直接读取。
 *
 * @section fault_exception_frame Cortex-M7 异常栈约定
 * 裸函数包装器把异常入口时的 MSP/PSP 原值和 EXC_RETURN 传入本文件。`fault_stack[0..7]` 永远按
 * R0,R1,R2,R3,R12,LR,PC,xPSR 解码；有 FPU extended context 时，FP 保存区位于核心栈帧的更高地址，
 * 不能因为 EXC_RETURN.bit4==0 就把核心栈帧指针错误地加 18 字。
 *
 * @warning FaultDiag_ExceptionC() 是 noreturn 终点。发生异常后不尝试“继续运行”，因为外设/DMA/栈/内存
 * 一致性已经无法证明；现场保存后停在 NOP 循环等待看门狗、人工复位或调试器接管。
 */
#include "fault_diag.h"
#include "iwdg.h"

#include <stddef.h>
#include <stdint.h>

#define FAULT_DIAG_MAGIC 0x48464C54UL /* 魔数对应 ASCII 字符串 'HFLT'，用于判断故障记录是否有效。 */
#define FAULT_DIAG_GUARD_PATTERN 0xA55AA55AUL
#define FAULT_DIAG_DTCM_BASE      0x20000000UL
#define FAULT_DIAG_DTCM_END       0x20020000UL
#define FAULT_DIAG_AXI_SRAM_BASE  0x24000000UL
#define FAULT_DIAG_AXI_SRAM_END   0x24080000UL
#define FAULT_DIAG_D2_SRAM_BASE   0x30000000UL
#define FAULT_DIAG_D2_SRAM_END    0x30048000UL
#define FAULT_DIAG_SRAM4_BASE     0x38000000UL
#define FAULT_DIAG_SRAM4_END      0x38010000UL
#define FAULT_DIAG_FLASH_BASE      0x08000000UL
#define FAULT_DIAG_FLASH_END       0x08200000UL /* 与 scatter/Keil IROM 的 2 MiB 内部 Flash 合同一致。 */
#define FAULT_UART_TIMEOUT 1000000UL

/* Arm 链接器会为同名输入区域自动提供 SectionName$$Base/Limit 符号。
 * startup_stm32h743xx.s 的主栈区域名为 STACK，因此无需修改 CubeMX 生成的启动阶段。 */
extern uint32_t STACK$$Base; /**< Keil 分散加载文件导出的主栈低地址边界符号；仅取地址，不读取其变量值。 */
extern uint32_t STACK$$Limit; /**< Keil 分散加载文件导出的主栈高地址/上界符号；用于水位线和越界诊断。 */

volatile FaultDiag_Record g_fault_diag_record; /**< HardFault/MemManage/BusFault/UsageFault 统一故障快照；异常上下文写，启动/命令行诊断读。 */

/* Cortex-M 硬件异常帧不会自动保存 R4..R11。四个 naked wrapper 必须在执行任何普通 C 代码前把
 * 这些 callee-saved 寄存器复制到内部 SRAM；第 8 个槽额外保存此时 Handler MSP。符号保持全局且
 * `used`，因为内联汇编按裸符号名引用它，不能让 LTO 把对象消掉或改成不可寻址的临时对象。 */
volatile uint32_t g_fault_diag_callee_snapshot[9] __attribute__((used, aligned(8)));

static uint32_t *s_watermark_end; /**< 已填充栈水位标记区域的结束地址；用于避免覆盖当前活动栈帧。 */
static uint32_t s_boot_reset_flags; /**< `FaultDiag_Init()` 最早保存的 RCC->RSR 快照；清 flags 后仍可查询上次复位来源。 */
static uint32_t s_watchdog_refresh_count; /**< 本次启动成功调用 HAL_IWDG_Refresh() 的累计次数。 */
static uint8_t s_boot_iwdg_reset; /**< 本次启动前一个复位是否由 IWDG1 超时触发。 */
static uint8_t s_watchdog_started; /**< CubeMX 生成的 MX_IWDG1_Init() 已成功返回；一旦启动，硬件直到下次复位前不能关闭。 */
static uint8_t s_watchdog_config_confirmed; /**< CubeMX/HAL 生成初始化入口已成功完成，IWDG1 handle 可用于刷新。 */

/* 业务 breadcrumb 只保存三个 32 位字，不依赖正常 UART、堆或 RTOS。参数先写、tag 最后发布；
 * Fault/Guard 终点只读这些 volatile 值，因此即使 LVGL/TLSF 已损坏也能提供最后一个高风险阶段上下文。 */
static volatile uint32_t s_breadcrumb_tag;
static volatile uint32_t s_breadcrumb_arg0;
static volatile uint32_t s_breadcrumb_arg1;

/**
 * @brief 取得分散加载链接脚本导出的诊断栈顶地址。
 * @return `STACK$$Limit` 的整数地址；栈按 ARM 约定从高地址向低地址增长。
 */
static uintptr_t fault_stack_top(void)
{
    return (uintptr_t)&STACK$$Limit;
}

/**
 * @brief 取得分散加载链接脚本导出的诊断栈底地址。
 * @return `STACK$$Base` 的整数地址。
 */
static uintptr_t fault_stack_base(void)
{
    return (uintptr_t)&STACK$$Base;
}

/**
 * @brief 返回链接器为主栈预留的总字节数。
 * @return stack_top - stack_base。
 * @note 这是静态容量，不是当前剩余量；历史最小余量请使用 FaultDiag_GetStackMarginBytes()。
 */
uint32_t FaultDiag_GetStackSizeBytes(void)
{
    return (uint32_t)(fault_stack_top() - fault_stack_base());
}

/**
 * @brief 初始化 MSP 保护/水位标记，并显式使能 MemManage/BusFault/UsageFault 独立异常。
 * @pre 应在系统启动早期调用一次，且启动阶段必须继续使用标准 `AREA STACK` 主栈区域。
 * @details
 * 函数保存原 PRIMASK 后关闭中断，只填充当前 MSP 以下且扣除 `FAULT_DIAG_STACK_FILL_HEADROOM_BYTES` 的未使用区；
 * 这样 FaultDiag_Init 自身局部变量、返回地址和潜在编译器临时空间不会被图案覆盖。之后设置 SCB->SHCSR
 * 的可配置故障启用位，并用 DSB/ISB 让系统控制寄存器修改在恢复 IRQ 前生效。
 */
void FaultDiag_Init(void)
{
    /* 局部变量：`base`：链接脚本给出的主栈最低地址；也是栈保护区和水位填充值开始的位置。 */
    uintptr_t base = fault_stack_base();
    /* 局部变量：`top`：链接脚本给出的主栈最高尾后地址；用于验证 MSP 和限制水位填充上界。 */
    uintptr_t top = fault_stack_top();
    /* 局部变量：`current`：当前主栈 MSP 地址快照；用于确定还能安全填充水位标记的栈空闲区上界。 */
    uintptr_t current;
    /* 局部变量：`fill_end`：启动时允许写入栈水位模式的尾后地址；会避开当前 MSP 和保护余量，防止破坏正在使用的栈帧。 */
    uintptr_t fill_end;
    /* 局部变量：`p`：遍历主栈水位/保护区的 32 位字指针；始终只在已验证的栈地址范围内递增。 */
    uint32_t *p;
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask = __get_PRIMASK();

    /* RCC reset flags 必须在任何模块清除它们之前保存。本模块是 App_Init() 的第一个业务入口，
     * 因而这里可以可靠区分“普通上电/软件复位”和“上一轮主循环或 Fault 被 IWDG 拉回”。 */
    s_boot_reset_flags = RCC->RSR;
    s_boot_iwdg_reset = (uint8_t)((__HAL_RCC_GET_FLAG(RCC_FLAG_IWDG1RST) != RESET) ? 1U : 0U);
    __HAL_RCC_CLEAR_RESET_FLAGS();

    /*
     * 水位标记初始化会写“当前 MSP 以下”的未使用栈。如果填充期间允许中断，ISR 也使用 MSP，
     * 栈会向下增长到正在写图案的区域，形成极难复现的活栈覆盖。故整个填充窗口必须屏蔽 IRQ，
     * 并保留额外余量给 FaultDiag_Init 自己的调用帧/编译器临时量。
     */
    __disable_irq();
    current = (uintptr_t)__get_MSP();
    s_watermark_end = NULL;

    if (top > base && current >= base && current <= top &&
        (top - base) >= (FAULT_DIAG_STACK_GUARD_BYTES + FAULT_DIAG_STACK_FILL_HEADROOM_BYTES) &&
        current > (base + FAULT_DIAG_STACK_GUARD_BYTES + FAULT_DIAG_STACK_FILL_HEADROOM_BYTES)) {
        fill_end = current - FAULT_DIAG_STACK_FILL_HEADROOM_BYTES;
        if (fill_end > top) fill_end = top;
        fill_end &= ~(uintptr_t)3U;
        s_watermark_end = (uint32_t *)fill_end;
        for (p = (uint32_t *)base; p < s_watermark_end; ++p) {
            *p = FAULT_DIAG_GUARD_PATTERN;
        }
    }

    /*
     * 显式开启可配置 Cortex 故障。STM32/CMSIS 上电默认并不保证 MemManage、
     * BusFault、UsageFault 都独立使能；若不设置 SHCSR，相应异常可能直接升级为
     * HardFault，导致我们虽然提供了独立处理函数，却永远收不到真实故障类型。
     * 这里仍处于 PRIMASK 屏蔽窗口，写 SHCSR 不会与运行中的 IRQ 竞争。
     */
    SCB->SHCSR |= SCB_SHCSR_MEMFAULTENA_Msk |
                  SCB_SHCSR_BUSFAULTENA_Msk |
                  SCB_SHCSR_USGFAULTENA_Msk;
    __DSB();
    __ISB();
    __set_PRIMASK(primask);
}

/**
 * @brief 检查栈底最低 `FAULT_DIAG_STACK_GUARD_BYTES` 是否仍保持保护区填充值。
 * @return 1=保护区完整；0=至少一个字被覆盖，提示栈曾接近/越过安全底线。
 * @warning 保护失败是严重诊断信号；不要简单重新填充后继续忽略，应扩大栈或分析最大调用深度/ISR 嵌套。
 */
uint8_t FaultDiag_IsStackGuardOk(void)
{
    /* 局部变量：`p`：遍历主栈水位/保护区的 32 位字指针；始终只在已验证的栈地址范围内递增。 */
    uint32_t *p = (uint32_t *)fault_stack_base();
    /* 局部变量：`end`：栈底固定保护区的尾后 32 位指针；`p` 到达这里即完成防护扫描。 */
    uint32_t *end = (uint32_t *)(fault_stack_base() + FAULT_DIAG_STACK_GUARD_BYTES);
    for (; p < end; ++p) {
        if (*p != FAULT_DIAG_GUARD_PATTERN) return 0U;
    }
    return 1U;
}

/**
 * @brief 发布业务 breadcrumb；实现刻意保持无堆、无 UART、无 HAL 副作用。
 */
void FaultDiag_SetBreadcrumb(uint32_t tag, uint32_t arg0, uint32_t arg1)
{
    s_breadcrumb_arg0 = arg0;
    s_breadcrumb_arg1 = arg1;
    __DMB();
    s_breadcrumb_tag = tag;
    __DMB();
}

/**
 * @brief 清除业务 breadcrumb；tag 先清零，使异常不会把正在清理的参数误判为有效上下文。
 */
void FaultDiag_ClearBreadcrumb(void)
{
    s_breadcrumb_tag = 0U;
    __DMB();
    s_breadcrumb_arg0 = 0U;
    s_breadcrumb_arg1 = 0U;
    __DMB();
}

/**
 * @brief 根据启动时填入的水位标记估算“历史上从栈底到最深使用位置”的剩余字节数。
 * @return 从栈底起连续仍保持图案的字节数；未成功建立水位标记时返回 0。
 * @details 这是历史高水位，不是瞬时 MSP 距离，因此非常适合在压力测试后观察最坏栈余量。
 */
uint32_t FaultDiag_GetStackMarginBytes(void)
{
    /* 局部变量：`p`：遍历主栈水位/保护区的 32 位字指针；始终只在已验证的栈地址范围内递增。 */
    uint32_t *p;
    if (s_watermark_end == NULL) return 0U;
    for (p = (uint32_t *)fault_stack_base(); p < s_watermark_end; ++p) {
        if (*p != FAULT_DIAG_GUARD_PATTERN) break;
    }
    return (uint32_t)((uintptr_t)p - fault_stack_base());
}


/**
 * @brief 返回启动早期保存的 RCC 复位来源原始快照。
 * @return `FaultDiag_Init()` 清除 reset flags 前的 `RCC->RSR`。
 */
uint32_t FaultDiag_GetBootResetFlags(void)
{
    return s_boot_reset_flags;
}

/**
 * @brief 判断本次启动是否紧随 IWDG1 超时复位。
 * @return 1=IWDG1 reset flag 在 `FaultDiag_Init()` 时为真；0=其它复位来源。
 */
uint8_t FaultDiag_WasWatchdogReset(void)
{
    return s_boot_iwdg_reset;
}

/**
 * @brief 在既定的“慢启动完成后”时机启动发布版独立看门狗。
 * @return 1=CubeMX/HAL 生成的 IWDG1 初始化与首次刷新成功；0=尚未形成可刷新 handle。
 * @details
 * IWDG1 的启用、Prescaler/Reload/Window 和 HAL module ownership **只由权威 `.ioc` 维护**。
 * CubeMX 生成 `MX_IWDG1_Init()` / `hiwdg1`，本模块只决定何时启动：仍在 W25Q64 factory/冷资源、Camera
 * 等合法慢初始化完成后调用生成入口，避免把启动阶段误判为运行期死机。`.ioc` 将该 init function 的 main 自动调用关闭，
 * 因此重新 Generate Code 也不会把 IWDG 提前到 `App_Init()` 之前。调试状态使用 HAL DBGMCU 宏冻结 IWDG1。
 */
uint8_t FaultDiag_WatchdogStart(void)
{
    if (s_watchdog_started) return s_watchdog_config_confirmed;

    /* 这是调试行为，不是 IWDG 参数配置；使用 HAL/CMSIS 宏，不直接写 IWDG 配置寄存器。 */
    __HAL_DBGMCU_FREEZE_IWDG1();

    /* 外设固定参数来自 .ioc；此函数由 CubeMX 生成并由 HAL_IWDG_Init() 完成硬件启动/更新等待。 */
    MX_IWDG1_Init();
    s_watchdog_started = 1U;
    s_watchdog_config_confirmed = 1U;

    if (HAL_IWDG_Refresh(&hiwdg1) == HAL_OK) {
        ++s_watchdog_refresh_count;
    } else {
        s_watchdog_config_confirmed = 0U;
    }
    __DSB();
    return s_watchdog_config_confirmed;
}

/**
 * @brief 在一轮完整超级循环成功结束后刷新 IWDG1。
 */
void FaultDiag_WatchdogRefresh(void)
{
    if (!s_watchdog_started) return;
    if (HAL_IWDG_Refresh(&hiwdg1) == HAL_OK) {
        ++s_watchdog_refresh_count;
    }
    __DSB();
}

uint8_t FaultDiag_WatchdogIsStarted(void)
{
    return s_watchdog_started;
}

uint32_t FaultDiag_GetWatchdogRefreshCount(void)
{
    return s_watchdog_refresh_count;
}

uint8_t FaultDiag_IsWatchdogConfigConfirmed(void)
{
    return s_watchdog_config_confirmed;
}

/**
 * @brief 在不调用 HAL 的前提下判断 USART1 是否至少具备故障-polled 输出条件。
 * @return 1=APB2 USART1 时钟已开且 CR1.UE 已置位；0=启动过早或外设不可用。
 * @details Fault 可能发生在 MX_USART1_UART_Init() 之前，所以任何 TDR/ISR 访问前都先做此检查。
 */
static uint8_t fault_uart_is_available(void)
{
    /* 故障可能发生在 App_Init()/MX_USART1_UART_Init() 之前。此时不能假设 USART1 时钟和 UE 已开启；
     * 诊断输出是尽力式，现场寄存器记录本身比“强行打印”更重要。 */
    return (uint8_t)((((RCC->APB2ENR & RCC_APB2ENR_USART1EN) != 0U) &&
                      ((USART1->CR1 & USART_CR1_UE) != 0U)) ? 1U : 0U);
}

/**
 * @brief 用 USART1 寄存器轮询直接发送一个字符，完全绕开正常 UART DMA/环形缓冲驱动。
 * @param c 要输出的字符。
 * @details 最多轮询 `FAULT_UART_TIMEOUT` 次等待 TXE/TXFNF，避免外设损坏时故障处理函数再永久卡死在发送等待。
 */
static void fault_uart_putc(char c)
{
    /* 局部变量：`timeout`：故障上下文轮询 UART TXE 的有限循环计数；避免 UART 硬件失效时 HardFault 打印再次永久卡死。 */
    uint32_t timeout;
    if (!fault_uart_is_available()) return;
    timeout = FAULT_UART_TIMEOUT;
    while (((USART1->ISR & USART_ISR_TXE_TXFNF) == 0U) && timeout > 0U) { --timeout; }
    if ((USART1->ISR & USART_ISR_TXE_TXFNF) != 0U) USART1->TDR = (uint8_t)c;
}

/**
 * @brief 通过故障-safe putc 输出 NUL 结尾字符串。
 * @param s 只读字符串；NULL 被安全忽略。
 * @note 不调用 strlen/printf/vsnprintf，减少故障上下文对 C 库和栈的依赖。
 */
static void fault_uart_puts(const char *s)
{
    if (s == NULL) return;
    while (*s != '\0') fault_uart_putc(*s++);
}

/**
 * @brief 以固定 `0xXXXXXXXX` 十六进制形式输出一个 32位值。
 * @param value 要打印的寄存器/地址值。
 * @details 使用静态十六进制表逐 nibble 输出，不依赖格式化库。
 */
static void fault_uart_hex32(uint32_t value)
{
    /* 局部变量：`hex`：将 4 位 nibble 映射成十六进制字符的静态查表字符串；故障路径避免使用 printf。 */
    static const char hex[] = "0123456789ABCDEF";
    /* 局部变量：`shift`：重试次数对应的指数退避移位量，已在使用前夹紧到安全上限。 */
    int32_t shift;
    fault_uart_puts("0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        fault_uart_putc(hex[(value >> (uint32_t)shift) & 0xFU]);
    }
}

/**
 * @brief 输出 `name + 0xXXXXXXXX + 空格` 的故障诊断字段。
 * @param name 字段名前缀，例如 `PC=`。
 * @param value 32位字段值。
 */
static void fault_uart_field(const char *name, uint32_t value)
{
    fault_uart_puts(name);
    fault_uart_hex32(value);
    fault_uart_puts(" ");
}

/**
 * @brief 把 CFSR 中已经置位的常见 Cortex-M7 原因位直接翻译成稳定短名。
 * @param cfsr 捕获到的 SCB->CFSR 原始值。
 * @details 故障终点不能依赖 printf/字符串格式化，因此这里只做固定 bit 测试和短字符串输出。
 *          原始 CFSR/BFAR/MMFAR 仍会完整保留；本行只是让长稳日志无需现场查表即可先区分
 *          UNALIGNED、PRECISERR、BFARVALID 等高价值同步故障。
 */
static void fault_uart_cfsr_causes(uint32_t cfsr)
{
    uint8_t any = 0U;

    fault_uart_puts("[FAULT] CAUSE=");
#define FAULT_CAUSE(bit_, name_) do { \
        if ((cfsr & (1UL << (bit_))) != 0U) { \
            if (any != 0U) fault_uart_putc('|'); \
            fault_uart_puts(name_); \
            any = 1U; \
        } \
    } while (0)

    FAULT_CAUSE(0U,  "IACCVIOL");
    FAULT_CAUSE(1U,  "DACCVIOL");
    FAULT_CAUSE(3U,  "MUNSTKERR");
    FAULT_CAUSE(4U,  "MSTKERR");
    FAULT_CAUSE(5U,  "MLSPERR");
    FAULT_CAUSE(7U,  "MMARVALID");
    FAULT_CAUSE(8U,  "IBUSERR");
    FAULT_CAUSE(9U,  "PRECISERR");
    FAULT_CAUSE(10U, "IMPRECISERR");
    FAULT_CAUSE(11U, "UNSTKERR");
    FAULT_CAUSE(12U, "STKERR");
    FAULT_CAUSE(13U, "LSPERR");
    FAULT_CAUSE(15U, "BFARVALID");
    FAULT_CAUSE(16U, "UNDEFINSTR");
    FAULT_CAUSE(17U, "INVSTATE");
    FAULT_CAUSE(18U, "INVPC");
    FAULT_CAUSE(19U, "NOCP");
    FAULT_CAUSE(24U, "UNALIGNED");
    FAULT_CAUSE(25U, "DIVBYZERO");
#undef FAULT_CAUSE

    if (any == 0U) fault_uart_puts("NONE");
    fault_uart_puts("\r\n");
}

/** @brief 尽力等待 USART1 最后一个字符真正离开移位寄存器；等待有硬上限，不允许诊断路径再次永久阻塞。 */
static void fault_uart_finish(void)
{
    uint32_t timeout;
    if (!fault_uart_is_available()) return;
    timeout = FAULT_UART_TIMEOUT;
    while (((USART1->ISR & USART_ISR_TC) == 0U) && timeout > 0U) { --timeout; }
}

void FaultDiag_GuardPanic(uint32_t fail_mask, uint32_t new_failures)
{
    uint32_t stack_ok;
    uint32_t stack_margin;

    /* 与异常终点相同：Guard 一旦证明内存可信度已经失效，就不再允许普通 ISR/DMA callback 改写软件状态。
     * IWDG 是独立硬件，即使 IRQ 被屏蔽仍会在约 8 秒后复位。 */
    __disable_irq();
    stack_ok = (uint32_t)FaultDiag_IsStackGuardOk();
    stack_margin = FaultDiag_GetStackMarginBytes();

    /* 正常 TX DMA 可能正发送 status/help backlog。先撤销 USART 的 DMAT 请求，避免 DMA 与直接 TDR 竞争；
     * 已经进入 TX FIFO 的少量旧字节会先自然发完，随后 `[GUARD]` 紧跟输出。 */
    if (fault_uart_is_available()) {
        USART1->CR3 &= ~USART_CR3_DMAT;
        __DSB();
    }

    fault_uart_puts("\r\n[GUARD] fatal ");
    fault_uart_field("MASK=", fail_mask);
    fault_uart_field("NEW=", new_failures);
    fault_uart_field("STACK=", stack_ok);
    fault_uart_field("MARGIN=", stack_margin);
    fault_uart_field("CTX=", s_breadcrumb_tag);
    fault_uart_field("CTX0=", s_breadcrumb_arg0);
    fault_uart_field("CTX1=", s_breadcrumb_arg1);
    fault_uart_puts("stop feeding IWDG\r\n");
    fault_uart_finish();

    for (;;) {
        __NOP();
    }
}

/**
 * @brief 带边界/长度检查地判断 `[addr, addr+bytes)` 是否完整位于 `[base,end)`。
 * @param addr 待验证内存区间的起始地址。
 * @param bytes 待验证区间长度，单位字节；会显式检查加法回绕。
 * @param base 允许访问区域的首地址（包含）。
 * @param end 允许访问区域的尾后地址（不包含）。
 * @return 1=整个访问区间安全落入区域；0=零长度、区域非法、起点越界或尾部越界。
 * @details 采用减法形式 `addr <= end-bytes`，避免直接计算 addr+字节带来的整数回卷。
 */
static uint8_t fault_range_contains(uintptr_t addr, uintptr_t bytes, uintptr_t base, uintptr_t end)
{
    if (bytes == 0U || end <= base || addr < base) return 0U;
    if (bytes > (end - base)) return 0U;
    return (addr <= (end - bytes)) ? 1U : 0U;
}

/**
 * @brief 在解引用异常栈之前，确认核心栈帧完整落在 H743 已知内部 SRAM 区之一。
 * @param sp 异常入口保存的 MSP/PSP。
 * @param words 计划读取的 32位字数。
 * @return 1=可在已知 DTCM/AXI/D2/SRAM4 范围读取；0=地址可疑。
 * @details 处理函数宁可把入栈 PC/LR 记为 0xFFFFFFFF，也不冒险解引用一个已经损坏的 SP 再触发二次故障。
 */
static uint8_t fault_stack_frame_is_readable(const uint32_t *sp, uint32_t words)
{
    /* 局部变量：`addr`：异常入口 MSP/PSP 转换后的整数首地址，用于在解引用前验证整段 stack 帧是否落在已知 SRAM。 */
    uintptr_t addr = (uintptr_t)sp;
    /* 局部变量：`bytes`：当前内存/DMA 区间长度，单位字节。 */
    uintptr_t bytes = (uintptr_t)words * sizeof(uint32_t);
    return (uint8_t)(
        fault_range_contains(addr, bytes, FAULT_DIAG_DTCM_BASE, FAULT_DIAG_DTCM_END) ||
        fault_range_contains(addr, bytes, FAULT_DIAG_AXI_SRAM_BASE, FAULT_DIAG_AXI_SRAM_END) ||
        fault_range_contains(addr, bytes, FAULT_DIAG_D2_SRAM_BASE, FAULT_DIAG_D2_SRAM_END) ||
        fault_range_contains(addr, bytes, FAULT_DIAG_SRAM4_BASE, FAULT_DIAG_SRAM4_END));
}

/**
 * @brief 在不触碰可疑 RAM 指针的前提下，保存故障 PC 周围四个内部 Flash Thumb 半字。
 * @details 当前 scatter/Keil IROM 固定为 0x08000000..0x081FFFFF。只有 PC 对齐后完整落在该区且
 *          能安全读取 PC-2..PC+4 时才解引用；否则全部保留 0xFFFFFFFF。下一次即使缺少 .map/.axf，
 *          也能把精确 Fault 的寄存器值与实际 faulting instruction 编码一起带回。
 */
static void fault_capture_pc_halfwords(uint32_t pc, volatile FaultDiag_Record *record)
{
    uintptr_t addr;
    if (record == NULL) return;
    record->pc_halfword_m2 = 0xFFFFFFFFUL;
    record->pc_halfword_0 = 0xFFFFFFFFUL;
    record->pc_halfword_p2 = 0xFFFFFFFFUL;
    record->pc_halfword_p4 = 0xFFFFFFFFUL;

    addr = (uintptr_t)(pc & ~1UL);
    if ((addr & 1UL) != 0UL ||
        addr < (FAULT_DIAG_FLASH_BASE + 2UL) ||
        addr > (FAULT_DIAG_FLASH_END - 6UL)) return;

    record->pc_halfword_m2 = (uint32_t)(*(volatile const uint16_t *)(addr - 2UL));
    record->pc_halfword_0 = (uint32_t)(*(volatile const uint16_t *)addr);
    record->pc_halfword_p2 = (uint32_t)(*(volatile const uint16_t *)(addr + 2UL));
    record->pc_halfword_p4 = (uint32_t)(*(volatile const uint16_t *)(addr + 4UL));
}

/** @brief 从已经冻结的 FaultDiag_Record 取得通用寄存器值；只用于 fault-safe 指令有效地址重建。 */
static uint32_t fault_record_reg_value(const volatile FaultDiag_Record *record, uint32_t reg)
{
    if (record == NULL) return 0xFFFFFFFFUL;
    switch (reg) {
        case 0U: return record->stacked_r0;
        case 1U: return record->stacked_r1;
        case 2U: return record->stacked_r2;
        case 3U: return record->stacked_r3;
        case 4U: return record->stacked_r4;
        case 5U: return record->stacked_r5;
        case 6U: return record->stacked_r6;
        case 7U: return record->stacked_r7;
        case 8U: return record->stacked_r8;
        case 9U: return record->stacked_r9;
        case 10U: return record->stacked_r10;
        case 11U: return record->stacked_r11;
        case 12U: return record->stacked_r12;
        default: return 0xFFFFFFFFUL;
    }
}

/**
 * @brief 对最常见的 16-bit Thumb register-offset LDR 做最小 fault-safe 解码并重建有效地址。
 * @details 当前真实长稳现场的 faulting halfword 为 0x59BD，对应 `LDR r5,[r7,r6]`。该类 T1 编码
 *          使用的 Rm/Rn/Rt 都只可能是 R0..R7，因此在补齐 R4..R11 快照后能够无歧义重建 EA。
 *          解码器刻意不尝试实现完整 Thumb 反汇编器；未知指令只保持 valid=0，正式符号定位仍依赖
 *          与固件完全一致的 .axf/.map。
 */
static void fault_decode_effective_address(volatile FaultDiag_Record *record)
{
    uint16_t op;
    uint32_t rm;
    uint32_t rn;
    uint32_t rt;

    if (record == NULL) return;
    record->decoded_ea_valid = 0U;
    record->decoded_ea = 0xFFFFFFFFUL;
    record->decoded_rn = 0xFFFFFFFFUL;
    record->decoded_rm = 0xFFFFFFFFUL;
    record->decoded_rt = 0xFFFFFFFFUL;
    record->decoded_kind = 0U;

    if (record->stack_frame_ok == 0U || record->pc_halfword_0 > 0xFFFFUL) return;
    op = (uint16_t)record->pc_halfword_0;

    /* Thumb LDR (register) T1: 0101 100 Rm:3 Rn:3 Rt:3. */
    if ((op & 0xFE00U) == 0x5800U) {
        rm = ((uint32_t)op >> 6U) & 0x7U;
        rn = ((uint32_t)op >> 3U) & 0x7U;
        rt = (uint32_t)op & 0x7U;
        record->decoded_ea = fault_record_reg_value(record, rn) + fault_record_reg_value(record, rm);
        record->decoded_rn = rn;
        record->decoded_rm = rm;
        record->decoded_rt = rt;
        record->decoded_kind = 1U;
        record->decoded_ea_valid = 1U;
    }
}

/**
 * @brief 把 FaultDiag_ExceptionType 数值转换为紧凑可打印名称。
 * @return 指向静态只读字符串；未知值返回 `UNKNOWN`。
 * @param fault_type 故障类型枚举值，用于返回对应中文/诊断名称。
 */
static const char *fault_type_name(uint32_t fault_type)
{
    switch (fault_type) {
        case FAULT_DIAG_EXCEPTION_HARDFAULT: return "HARDFAULT";
        case FAULT_DIAG_EXCEPTION_MEMMANAGE: return "MEMMANAGE";
        case FAULT_DIAG_EXCEPTION_BUSFAULT: return "BUSFAULT";
        case FAULT_DIAG_EXCEPTION_USAGEFAULT: return "USAGEFAULT";
        default: return "UNKNOWN";
    }
}

/**
 * @brief Keil/Arm 链接器替换机制的 HardFault 裸异常入口；把原始异常栈转交统一故障采集器。
 * @details Arm 链接器的 `$Sub$$` 符号用于在链接阶段接管对原处理函数的引用，因此 CubeMX 可以始终
 * 保留/再生成标准 `stm32h7xx_it.c`；向量表对 `HardFault_Handler` 等原符号的引用会由 armlink
 * 重定向到这里，而无需修改生成的中断文件。`naked` 函数只允许执行下方最小汇编分派。
 */
__attribute__((used, naked)) void $Sub$$HardFault_Handler(void)
{
    __ASM volatile(
        "LDR r3, =g_fault_diag_callee_snapshot\n"
        "STMIA r3, {r4-r11}\n"
        "MRS r12, MSP\n"
        "STR r12, [r3, #32]\n"
        "TST lr, #4\n"
        "ITE EQ\n"
        "MRSEQ r0, MSP\n"
        "MRSNE r0, PSP\n"
        "MOV r1, lr\n"
        "MOVS r2, #1\n"
        "B FaultDiag_ExceptionC\n");
}

/**
 * @brief Keil 链接器替换机制的 MemManage 裸异常入口；在不破坏硬件异常栈的前提下转交统一故障采集器。
 * @details `$Sub$$` 让本实现替代启动文件中的弱处理函数。`naked` 函数不能生成普通 C 函数序言/尾声，
 *          因此这里只允许最小汇编分派：根据 EXC_RETURN 选择 MSP/PSP，并把原始异常栈交给公共记录函数。
 */
__attribute__((used, naked)) void $Sub$$MemManage_Handler(void)
{
    __ASM volatile(
        "LDR r3, =g_fault_diag_callee_snapshot\n"
        "STMIA r3, {r4-r11}\n"
        "MRS r12, MSP\n"
        "STR r12, [r3, #32]\n"
        "TST lr, #4\n"
        "ITE EQ\n"
        "MRSEQ r0, MSP\n"
        "MRSNE r0, PSP\n"
        "MOV r1, lr\n"
        "MOVS r2, #2\n"
        "B FaultDiag_ExceptionC\n");
}

/**
 * @brief Keil 链接器替换机制的 BusFault 裸异常入口；在不破坏硬件异常栈的前提下转交统一故障采集器。
 * @details `$Sub$$` 让本实现替代启动文件中的弱处理函数。`naked` 函数不能生成普通 C 函数序言/尾声，
 *          因此这里只允许最小汇编分派：根据 EXC_RETURN 选择 MSP/PSP，并把原始异常栈交给公共记录函数。
 */
__attribute__((used, naked)) void $Sub$$BusFault_Handler(void)
{
    __ASM volatile(
        "LDR r3, =g_fault_diag_callee_snapshot\n"
        "STMIA r3, {r4-r11}\n"
        "MRS r12, MSP\n"
        "STR r12, [r3, #32]\n"
        "TST lr, #4\n"
        "ITE EQ\n"
        "MRSEQ r0, MSP\n"
        "MRSNE r0, PSP\n"
        "MOV r1, lr\n"
        "MOVS r2, #3\n"
        "B FaultDiag_ExceptionC\n");
}

/**
 * @brief Keil 链接器替换机制的 UsageFault 裸异常入口；在不破坏硬件异常栈的前提下转交统一故障采集器。
 * @details `$Sub$$` 让本实现替代启动文件中的弱处理函数。`naked` 函数不能生成普通 C 函数序言/尾声，
 *          因此这里只允许最小汇编分派：根据 EXC_RETURN 选择 MSP/PSP，并把原始异常栈交给公共记录函数。
 */
__attribute__((used, naked)) void $Sub$$UsageFault_Handler(void)
{
    __ASM volatile(
        "LDR r3, =g_fault_diag_callee_snapshot\n"
        "STMIA r3, {r4-r11}\n"
        "MRS r12, MSP\n"
        "STR r12, [r3, #32]\n"
        "TST lr, #4\n"
        "ITE EQ\n"
        "MRSEQ r0, MSP\n"
        "MRSNE r0, PSP\n"
        "MOV r1, lr\n"
        "MOVS r2, #4\n"
        "B FaultDiag_ExceptionC\n");
}

/**
 * @brief 所有 Cortex-M 可配置故障裸汇编包装器共用的 C 级不可返回处理入口。
 * @param fault_stack 异常硬件压栈后，指向基础核心栈帧起始位置的 MSP 或 PSP。
 * @param exc_return 异常入口 LR 中保存的 EXC_RETURN；用于记录栈选择、返回模式以及 FPU 扩展栈帧等上下文。
 * @param fault_type `FaultDiag_ExceptionType` 枚举值，用于区分 HardFault、MemManage、BusFault 和 UsageFault。
 * @param callee_snapshot 裸包装器在任何 C 序言前保存的 R4..R11 与 Handler-entry MSP，共 9 个 32-bit 字。
 * @details 入口立即屏蔽 IRQ；若 USART1 已初始化，还会先关闭 DMAT，避免故障轮询写 TDR 与残留 TX DMA 争用外设。
 * 随后采集 SCB 故障状态、MSP/PSP，并且只在栈地址通过白名单检查后读取 8 个基础核心寄存器栈槽。完成 DMB 后进行
 * 尽力式 UART 诊断输出，最后停在不可返回的等待循环，不尝试异常返回；发布版 IWDG 已启动时会在超时后自动复位。Cortex-M7 使用 FPU 扩展异常帧时，基础核心栈帧的解析仍按
 * EXC_RETURN/架构定义处理，维护者不要凭固定偏移猜测 PC/LR。
 * @warning 该符号由裸汇编包装器按符号名直接跳转；`used/noinline/noreturn` 属性属于异常入口链接与控制流合同，不能随意删除。
 */
__attribute__((used, noinline, noreturn))
void FaultDiag_ExceptionC(uint32_t *fault_stack, uint32_t exc_return, uint32_t fault_type,
                          const uint32_t *callee_snapshot)
{
    /*
     * Cortex-M7 异常栈布局非常容易被写反：
     *   - 无论基本栈帧还是带 FPU 的扩展栈帧，异常入口 SP 指向的最低地址
     *     都先是 R0,R1,R2,R3,R12,LR,PC,xPSR 这 8 个核心字；
     *   - 扩展栈帧的 S0..S15/FPSCR/保留字位于核心栈帧的更高地址。
     *
     * 因此这里始终从 fault_stack[0..7] 读取核心栈帧；EXC_RETURN bit4 仅记录/描述
     * 是否存在扩展 FP 上下文，不用于人为给 fault_stack 叠加固定偏移。
     */
    /* 局部变量：`core_stack`：经异常入口传入的基础核心栈帧起始指针；只有 `stack_ok` 为 1 时才允许读取 R0..xPSR 八个槽位。 */
    uint32_t *core_stack = fault_stack;
    /* 局部变量：`stack_ok`：异常栈帧 8 个核心寄存器槽是否全部落在允许读取的 RAM 白名单内；0 时绝不解引用 `core_stack`。 */
    uint8_t stack_ok = fault_stack_frame_is_readable(fault_stack, 8U);
    /* 局部变量：`r`：指向持久故障记录 `g_fault_diag_record` 的别名；函数通过它集中写入 SCB 状态和安全读取到的压栈寄存器。 */
    volatile FaultDiag_Record *r = &g_fault_diag_record;
    /* 必须在本函数主动 __disable_irq() 之前取样，否则 PRIMASK 只会反映诊断器自己。 */
    uint32_t entry_primask = __get_PRIMASK();
    uint32_t entry_basepri = __get_BASEPRI();
    uint32_t entry_faultmask = __get_FAULTMASK();
    uint32_t entry_control = __get_CONTROL();

    __disable_irq();
    /* 故障日志必须绕开正在运行的 TX DMA，否则 DMA 与轮询写 TDR 会争同一个 USART。
     * 但异常也可能发生在 USART1 初始化之前；只有外设时钟/UE 已就绪时才碰 DMAT。 */
    if (fault_uart_is_available()) USART1->CR3 &= ~USART_CR3_DMAT;
    __DSB();

    r->magic = FAULT_DIAG_MAGIC;
    r->fault_type = fault_type;
    r->exc_return = exc_return;
    r->msp = __get_MSP();
    r->psp = __get_PSP();
    r->cfsr = SCB->CFSR;
    r->hfsr = SCB->HFSR;
    r->dfsr = SCB->DFSR;
    r->afsr = SCB->AFSR;
    r->shcsr = SCB->SHCSR;
    r->icsr = SCB->ICSR;
    r->ccr = SCB->CCR;
    r->control = entry_control;
    r->primask = entry_primask;
    r->basepri = entry_basepri;
    r->faultmask = entry_faultmask;
    r->exception_sp = (uint32_t)(uintptr_t)fault_stack;
    r->stack_frame_ok = (uint32_t)stack_ok;
    r->mmfar = SCB->MMFAR;
    r->bfar = SCB->BFAR;
    r->breadcrumb_tag = s_breadcrumb_tag;
    r->breadcrumb_arg0 = s_breadcrumb_arg0;
    r->breadcrumb_arg1 = s_breadcrumb_arg1;
    if (callee_snapshot != NULL) {
        r->stacked_r4 = callee_snapshot[0];
        r->stacked_r5 = callee_snapshot[1];
        r->stacked_r6 = callee_snapshot[2];
        r->stacked_r7 = callee_snapshot[3];
        r->stacked_r8 = callee_snapshot[4];
        r->stacked_r9 = callee_snapshot[5];
        r->stacked_r10 = callee_snapshot[6];
        r->stacked_r11 = callee_snapshot[7];
        r->handler_msp_entry = callee_snapshot[8];
    } else {
        r->stacked_r4 = r->stacked_r5 = r->stacked_r6 = r->stacked_r7 = 0xFFFFFFFFUL;
        r->stacked_r8 = r->stacked_r9 = r->stacked_r10 = r->stacked_r11 = 0xFFFFFFFFUL;
        r->handler_msp_entry = 0xFFFFFFFFUL;
    }
    r->stack_guard_ok = FaultDiag_IsStackGuardOk();

    if (stack_ok) {
        r->stacked_r0 = core_stack[0];
        r->stacked_r1 = core_stack[1];
        r->stacked_r2 = core_stack[2];
        r->stacked_r3 = core_stack[3];
        r->stacked_r12 = core_stack[4];
        r->stacked_lr = core_stack[5];
        r->stacked_pc = core_stack[6];
        r->stacked_xpsr = core_stack[7];
        fault_capture_pc_halfwords(r->stacked_pc, r);
    } else {
        r->stacked_r0 = r->stacked_r1 = r->stacked_r2 = r->stacked_r3 = 0xFFFFFFFFUL;
        r->stacked_r12 = r->stacked_lr = r->stacked_pc = r->stacked_xpsr = 0xFFFFFFFFUL;
        fault_capture_pc_halfwords(0xFFFFFFFFUL, r);
    }
    fault_decode_effective_address(r);
    __DSB();

    /* 故障输出故意绕开 BSP UART 环形缓冲/DMA/vsnprintf，避免 UART 自身就是故障源时二次递归。 */
    fault_uart_puts("\r\n[FAULT] TYPE=");
    fault_uart_puts(fault_type_name(fault_type));
    fault_uart_puts(" ");
    fault_uart_field("CFSR=", r->cfsr);
    fault_uart_field("HFSR=", r->hfsr);
    fault_uart_field("BFAR=", r->bfar);
    fault_uart_field("MMFAR=", r->mmfar);
    fault_uart_puts("\r\n");
    fault_uart_cfsr_causes(r->cfsr);
    fault_uart_puts("[FAULT] ");
    fault_uart_field("PC=", r->stacked_pc);
    fault_uart_field("LR=", r->stacked_lr);
    fault_uart_field("xPSR=", r->stacked_xpsr);
    fault_uart_field("EXC_RETURN=", r->exc_return);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("R0=", r->stacked_r0);
    fault_uart_field("R1=", r->stacked_r1);
    fault_uart_field("R2=", r->stacked_r2);
    fault_uart_field("R3=", r->stacked_r3);
    fault_uart_field("R12=", r->stacked_r12);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("R4=", r->stacked_r4);
    fault_uart_field("R5=", r->stacked_r5);
    fault_uart_field("R6=", r->stacked_r6);
    fault_uart_field("R7=", r->stacked_r7);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("R8=", r->stacked_r8);
    fault_uart_field("R9=", r->stacked_r9);
    fault_uart_field("R10=", r->stacked_r10);
    fault_uart_field("R11=", r->stacked_r11);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("MSP=", r->msp);
    fault_uart_field("PSP=", r->psp);
    fault_uart_field("FRAME=", r->exception_sp);
    fault_uart_field("HMSP0=", r->handler_msp_entry);
    fault_uart_field("FRAMEOK=", r->stack_frame_ok);
    fault_uart_field("GUARD=", r->stack_guard_ok);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("CCR=", r->ccr);
    fault_uart_field("CONTROL=", r->control);
    fault_uart_field("PRIMASK=", r->primask);
    fault_uart_field("BASEPRI=", r->basepri);
    fault_uart_field("FAULTMASK=", r->faultmask);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("I-2=", r->pc_halfword_m2);
    fault_uart_field("I0=", r->pc_halfword_0);
    fault_uart_field("I+2=", r->pc_halfword_p2);
    fault_uart_field("I+4=", r->pc_halfword_p4);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("EAOK=", r->decoded_ea_valid);
    fault_uart_field("EA=", r->decoded_ea);
    fault_uart_field("RN=", r->decoded_rn);
    fault_uart_field("RM=", r->decoded_rm);
    fault_uart_field("RT=", r->decoded_rt);
    fault_uart_field("IK=", r->decoded_kind);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("CTX=", r->breadcrumb_tag);
    fault_uart_field("CTX0=", r->breadcrumb_arg0);
    fault_uart_field("CTX1=", r->breadcrumb_arg1);
    fault_uart_puts("\r\n[FAULT] ");
    fault_uart_field("ICSR=", r->icsr);
    fault_uart_field("SHCSR=", r->shcsr);
    fault_uart_field("DFSR=", r->dfsr);
    fault_uart_field("AFSR=", r->afsr);
    fault_uart_puts("\r\n");
    fault_uart_finish();

    for (;;) { __NOP(); }
}

