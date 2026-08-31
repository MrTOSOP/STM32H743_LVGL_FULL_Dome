#ifndef FAULT_DIAG_H
#define FAULT_DIAG_H

/**
 * @file fault_diag.h
 * @brief Cortex-M7 栈水位与致命异常现场记录的公共接口。
 *
 * @details
 * 该模块不尝试从故障中“恢复业务”，只负责把最关键的 CPU/SCB/异常栈现场保存到一个固定全局结构，
 * 并提供平时可查询的 MSP 历史高水位。异常入口由 Keil/Arm 链接器的 `$Sub$$Handler` 原生链接机制接管，CubeMX 生成的异常函数保持标准形态，最终会
 * 把实际故障 stack、EXC_RETURN 和故障类型传给 `FaultDiag_ExceptionC()`。
 *
 * @par 使用顺序
 * 1. 系统启动、进入复杂业务前调用 `FaultDiag_Init()` 一次；
 * 2. 压力测试期间可周期读取 `FaultDiag_GetStackMarginBytes()`/`FaultDiag_IsStackGuardOk()`；
 * 3. 发生故障后由调试器查看 `g_fault_diag_record`，UART 输出只是附加的尽力式通道。
 *
 * @warning `g_fault_diag_record` 是故障现场证据，异常后不要再由普通业务代码清零或复用其内存。
 */
#include "stm32h7xx_hal.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 栈底保留的强保护区：任何字被改写都表示历史栈深已经进入危险区。 */
#define FAULT_DIAG_STACK_GUARD_BYTES         256UL
/** 初始化水位标记时在“当前 MSP 以下”额外留下的余量，避免覆盖 FaultDiag_Init 自身活栈。 */
#define FAULT_DIAG_STACK_FILL_HEADROOM_BYTES 512UL

/** 发布版独立看门狗的名义超时；固定 Prescaler/Reload/Window 由权威 `.ioc` 维护，当前 256 分频、Reload=999 约 8s。 */
#define FAULT_DIAG_WATCHDOG_TIMEOUT_MS         8000UL

/** @brief 统一传入 FaultDiag_ExceptionC() 的异常来源编码。 */
typedef enum {
    FAULT_DIAG_EXCEPTION_HARDFAULT = 1U,  /**< HardFault：可能是升级后的其它故障，也可能是强制硬故障。 */
    FAULT_DIAG_EXCEPTION_MEMMANAGE = 2U,  /**< MPU/内存管理异常。 */
    FAULT_DIAG_EXCEPTION_BUSFAULT  = 3U,  /**< 总线访问错误，例如精确/非精确数据总线故障。 */
    FAULT_DIAG_EXCEPTION_USAGEFAULT = 4U  /**< 未定义指令、除零、未对齐等 UsageFault。 */
} FaultDiag_ExceptionType;

/**
 * @brief 发生致命异常时保存的最小现场快照。
 * @details 字段全部使用固定 32位宽度，便于在调试器/裸机 UART 中直接查看；若异常栈地址不可信，
 * 入栈 R0..xPSR 会统一写 0xFFFFFFFF，而 SCB 状态寄存器仍尽量保留。
 */
typedef struct {
    uint32_t magic;          /**< 有效记录标识，当前为 ASCII 'HFLT'。 */
    uint32_t fault_type;     /**< 保存 `FaultDiag_ExceptionType` 异常类型枚举对应的数值。 */
    uint32_t exc_return;     /**< 异常入口 LR/EXC_RETURN，描述返回栈、特权态和 FP 上下文。 */
    uint32_t msp;            /**< 处理函数中读取的主栈指针。 */
    uint32_t psp;            /**< 处理函数中读取的进程栈指针。 */
    uint32_t cfsr;           /**< 可配置异常状态寄存器：MMFSR/BFSR/UFSR 组合。 */
    uint32_t hfsr;           /**< HardFault 硬故障状态寄存器 HFSR 的现场快照。 */
    uint32_t dfsr;           /**< 调试故障状态寄存器 DFSR 的现场快照。 */
    uint32_t afsr;           /**< 辅助故障状态寄存器 AFSR 的现场快照。 */
    uint32_t shcsr;          /**< 系统异常处理器控制与状态寄存器 SHCSR 的现场快照。 */
    uint32_t icsr;           /**< 中断控制与状态寄存器 ICSR 的现场快照。 */
    uint32_t ccr;            /**< SCB CCR；可确认 UNALIGN_TRP/DIV_0_TRP 等运行时陷阱策略。 */
    uint32_t control;        /**< 异常发生时 CONTROL 快照；帮助判断线程态特权/栈选择。 */
    uint32_t primask;        /**< 进入 Fault C 处理前的 PRIMASK 快照。 */
    uint32_t basepri;        /**< 进入 Fault C 处理前的 BASEPRI 快照。 */
    uint32_t faultmask;      /**< 进入 Fault C 处理前的 FAULTMASK 快照。 */
    uint32_t exception_sp;   /**< 裸异常包装器传入的原始异常核心栈帧起始地址。 */
    uint32_t stack_frame_ok; /**< 1=异常核心栈帧完整落在内部 SRAM 白名单，0=未解引用。 */
    uint32_t mmfar;          /**< MemManage 故障地址；仅在相应有效位置位时有硬件语义。 */
    uint32_t bfar;           /**< BusFault 地址；仅在 BFARVALID 时有硬件语义。 */
    uint32_t handler_msp_entry; /**< 裸异常包装器在任何软件压栈/调用 C 入口之前读取的 Handler MSP。 */
    uint32_t stacked_r0;     /**< 异常硬件核心栈帧保存的 R0。 */
    uint32_t stacked_r1;     /**< 异常硬件核心栈帧保存的 R1。 */
    uint32_t stacked_r2;     /**< 异常硬件核心栈帧保存的 R2。 */
    uint32_t stacked_r3;     /**< 异常硬件核心栈帧保存的 R3。 */
    uint32_t stacked_r4;     /**< 裸包装器在进入 C 前保存的故障现场 R4。 */
    uint32_t stacked_r5;     /**< 裸包装器在进入 C 前保存的故障现场 R5。 */
    uint32_t stacked_r6;     /**< 裸包装器在进入 C 前保存的故障现场 R6。 */
    uint32_t stacked_r7;     /**< 裸包装器在进入 C 前保存的故障现场 R7。 */
    uint32_t stacked_r8;     /**< 裸包装器在进入 C 前保存的故障现场 R8。 */
    uint32_t stacked_r9;     /**< 裸包装器在进入 C 前保存的故障现场 R9。 */
    uint32_t stacked_r10;    /**< 裸包装器在进入 C 前保存的故障现场 R10。 */
    uint32_t stacked_r11;    /**< 裸包装器在进入 C 前保存的故障现场 R11。 */
    uint32_t stacked_r12;    /**< 异常硬件核心栈帧保存的 R12。 */
    uint32_t stacked_lr;     /**< 故障发生点被硬件压栈的 LR，常用于回溯调用者。 */
    uint32_t stacked_pc;     /**< 故障发生点被硬件压栈的 PC，通常是首要定位地址。 */
    uint32_t stacked_xpsr;   /**< 故障发生点 xPSR，包含 Thumb/异常号等状态。 */
    uint32_t pc_halfword_m2; /**< PC-2 的 Thumb 半字；PC 不在内部 Flash 时为 0xFFFFFFFF。 */
    uint32_t pc_halfword_0;  /**< PC+0 的 Thumb 半字；与下一半字可直接辅助反汇编 32-bit Thumb 指令。 */
    uint32_t pc_halfword_p2; /**< PC+2 的 Thumb 半字。 */
    uint32_t pc_halfword_p4; /**< PC+4 的 Thumb 半字。 */
    uint32_t decoded_ea_valid; /**< 1=已识别 faulting Thumb load/store 并能用完整寄存器快照重建有效地址。 */
    uint32_t decoded_ea;      /**< 识别成功时由 faulting instruction 重新计算的有效地址。 */
    uint32_t decoded_rn;      /**< 有效地址基址寄存器编号；当前解码器支持 Thumb 16-bit register-offset load。 */
    uint32_t decoded_rm;      /**< 有效地址索引寄存器编号。 */
    uint32_t decoded_rt;      /**< faulting load 的目标寄存器编号。 */
    uint32_t decoded_kind;    /**< 诊断指令类型编码：1=Thumb LDR(register) T1，其它值保留。 */
    uint32_t breadcrumb_tag;  /**< 最近一次业务诊断 breadcrumb 标签；0 表示当前没有有效上下文。 */
    uint32_t breadcrumb_arg0; /**< breadcrumb 参数0；具体编码由设置该标签的调用模块定义。 */
    uint32_t breadcrumb_arg1; /**< breadcrumb 参数1；具体编码由设置该标签的调用模块定义。 */
    uint32_t stack_guard_ok; /**< 捕获现场时栈底保护是否仍完整：1=完整，0=已破坏。 */
} FaultDiag_Record;

extern volatile FaultDiag_Record g_fault_diag_record;

/**
 * @brief 建立主栈水位标记/保护，并开启 MemManage、BusFault、UsageFault 独立异常。
 * @pre 启动阶段必须保留标准 `AREA STACK` 区域，Keil/Arm 链接器才能提供 `STACK$$Base/STACK$$Limit`；启动代码还必须已建立合法 MSP。
 * @note 正常启动只调用一次；它会短暂屏蔽 IRQ 以安全填充未使用栈区。
 */
void FaultDiag_Init(void);
/**
 * @brief 查询链接器配置的主栈总容量。
 * @return 字节数。
 */
uint32_t FaultDiag_GetStackSizeBytes(void);
/**
 * @brief 查询自 FaultDiag_Init() 以来观测到的历史最小栈余量。
 * @return 仍保持水位标记的栈底连续字节数；无法建立水位标记时为0。
 */
uint32_t FaultDiag_GetStackMarginBytes(void);
/**
 * @brief 检查最底部强保护区是否被历史栈使用覆盖。
 * @return 1=安全区完整；0=发生过危险深度的栈使用/溢出迹象。
 */
uint8_t FaultDiag_IsStackGuardOk(void);

/**
 * @brief 发布一个极轻量、Fault-safe 的业务 breadcrumb，供后续 Guard/Fault 终点直接打印。
 * @param tag 32 位调用方标签；建议使用固定 ASCII/十六进制魔数，0 保留为“无有效 breadcrumb”。
 * @param arg0 调用方自定义参数0。
 * @param arg1 调用方自定义参数1。
 * @details 本接口不分配内存、不调用 UART/HAL；先写参数、最后写 tag，并用 DMB 保证异常现场看到的是一致快照。
 *          适合在高风险生命周期阶段开始前留下“当前正在做什么”的最后证据。
 */
void FaultDiag_SetBreadcrumb(uint32_t tag, uint32_t arg0, uint32_t arg1);

/**
 * @brief 清除当前 breadcrumb；成功离开高风险诊断阶段后调用，避免后续无关 Fault 打印陈旧上下文。
 */
void FaultDiag_ClearBreadcrumb(void);

/**
 * @brief 返回本次启动最早阶段保存的 RCC 复位状态寄存器原始值。
 * @return `FaultDiag_Init()` 清除 RCC reset flags 之前保存的原始快照。
 */
uint32_t FaultDiag_GetBootResetFlags(void);

/**
 * @brief 判断本次启动是否由 IWDG1 超时复位引起。
 * @return 1=上次运行因独立看门狗超时而复位；0=不是 IWDG1 复位。
 */
uint8_t FaultDiag_WasWatchdogReset(void);

/**
 * @brief 在所有外设/业务初始化完成后启动独立看门狗。
 * @return 1=CubeMX/HAL 生成 IWDG1 初始化与首次刷新完成；0=未形成可确认的刷新状态。
 * @details 看门狗一旦启动便无法由软件关闭。正常运行只允许在 `App_Run()` 完整走完一轮后刷新，
 *          因此主循环永久阻塞、Fault 终点、长时间关中断或不可返回死循环都会最终触发硬件复位。
 */
uint8_t FaultDiag_WatchdogStart(void);

/**
 * @brief 刷新已经启动的独立看门狗。
 * @note 未启动时安全无操作。不要在 ISR、LCD/DMA Service 中分散刷新，否则会掩盖主循环卡死。
 */
void FaultDiag_WatchdogRefresh(void);

/** @return 1=本次启动已调用并启动 IWDG；0=尚未启动。 */
uint8_t FaultDiag_WatchdogIsStarted(void);

/** @return 本次启动累计成功执行的 IWDG 刷新次数，用于 status 诊断。 */
uint32_t FaultDiag_GetWatchdogRefreshCount(void);

/** @return 1=CubeMX/HAL 生成 IWDG1 初始化已完成且首次刷新成功；0=未启动或刷新状态异常。 */
uint8_t FaultDiag_IsWatchdogConfigConfirmed(void);

/**
 * @brief 运行期栈/allocator 守护失败后的不可返回致命入口。
 * @param fail_mask 当前锁存的全部 guard 失败位。
 * @param new_failures 本次刚发现的失败位。
 * @details 立即屏蔽普通 IRQ、关闭 USART1 DMAT，并直接轮询 TDR 输出 `[GUARD]`，完全绕开正常
 *          BSP_UART TX 环形缓冲和 DMA。输出完成后不再返回业务，只等待 IWDG 复位。
 */
void FaultDiag_GuardPanic(uint32_t fail_mask, uint32_t new_failures)
    __attribute__((used, noinline, noreturn));

/* 该入口只会被 `$Sub$$` 裸函数异常包装器中的内联汇编直接引用。ArmClang 开启 LTO 后无法从普通
 * bitcode 调用图中识别这种汇编引用，因此必须保留 `used` 属性，否则 armlink 可能报 L6137E；
 * `noinline` 同时保证链接后仍存在一个真实、可由汇编分支到达的函数入口。 */
/**
 * @brief 裸函数异常包装器的统一 C 入口；保存现场、尽力式输出后等待 IWDG 复位。
 * @param fault_stack 异常入口的 MSP/PSP 核心-帧起点。
 * @param exc_return 异常入口 LR 中的 EXC_RETURN。
 * @param fault_type 异常类型编号，取值来自 `FaultDiag_ExceptionType`；用于区分 HardFault、MemManage、BusFault 和 UsageFault。
 * @param callee_snapshot 裸异常包装器在进入 C 前冻结的 R4..R11 和 Handler-entry MSP 共 9 个字。
 * @warning 仅由异常包装器调用，不是普通业务接口；函数 `noreturn`。
 */
void FaultDiag_ExceptionC(uint32_t *fault_stack, uint32_t exc_return, uint32_t fault_type,
                          const uint32_t *callee_snapshot)
    __attribute__((used, noinline, noreturn));
#ifdef __cplusplus
}
#endif

#endif
