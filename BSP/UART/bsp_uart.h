#ifndef BSP_UART_H
#define BSP_UART_H

#include <stdint.h>

/**
 * @file bsp_uart.h
 * @brief USART1 2 Mbps 全双工非阻塞 DMA 驱动接口。
 *
 * @details
 * 本驱动已经针对 STM32H743 Cortex-M7、FMC 外部 SDRAM、D-缓存、USART DMA
 * 芯片勘误和 IRQ 并发做过专门设计。它不是普通“HAL_UART_Transmit_DMA 包一层”的
 * 简单驱动，后续维护时应保留以下核心结构：
 *
 * TX：
 *   应用层/BSP_Printf
 *      ↓
 *   16 KiB 软件 TX 环形缓冲（NC SDRAM）
 *      ↓ 显式逐字节复制
 *   1 KiB 固定 32-字节对齐暂存区（NC SDRAM）
 *      ↓
 *   USART1 TX DMA
 *      ↓
 *   发送完成 IRQ 只退休在途数据，下一次 DMA 触发回到主循环
 *
 * RX：
 *   USART1
 *      ↓
 *   2 KiB 环形 DMA 落地缓冲（不可缓存 SDRAM）
 *      ├─ HT：固定 1024 边界
 *      ├─ TC：固定 2048/回卷边界
 *      └─ 空闲：读取 DMA NDTR 得到真实生产者位置
 *      ↓
 *   8 KiB 软件 RX 环形缓冲（NC SDRAM）
 *      ↓
 *   字符读取/字节读取/按行读取接口
 *
 * ---------------------------------------------------------------------------
 * 为什么 TX 需要暂存区
 * ---------------------------------------------------------------------------
 * TX 环形缓冲的尾指针可能位于任意字节偏移，且数据可能跨环形缓冲尾部。STM32H743 FMC
 * 存在非对齐宽访问相关芯片勘误；编译器优化后的 memcpy 也可能把逐字节复制扩宽成
 * 非对齐字访问。驱动因此使用显式 volatile 逐字节复制，把本次要发送的数据复制到
 * 一个固定、32-字节对齐的暂存区起始地址，DMA 永远从这个固定地址读。
 *
 * 暂存区还有 stgVerify 诊断：DMA 启动前计算哈希，DMA 完成且缓冲区尚未复用时
 * 再核对一次，可帮助区分“串口线上乱码”和“DMA发送期间暂存区内容被破坏”。
 *
 * ---------------------------------------------------------------------------
 * 为什么 RX 不能用“大小变小就是回卷”
 * ---------------------------------------------------------------------------
 * ReceiveToIdle 循环 DMA 会从 USART 空闲、DMA HT、DMA TC 多条 IRQ 路径报告事件。
 * H743 上 IRQ 到达顺序可能存在延迟；若只根据回调大小前后大小判断回卷，
 * 陈旧 HT/TC 可能把 DMA 尚未写好的旧数据重复复制进软件环形缓冲，表现为随机 unknown
 * 命令 / 命令 too long。当前实现把 HT/TC 当固定边界，空闲直接读 NDTR，并对
 * 陈旧 HT/TC 单独统计和过滤。
 *
 * ---------------------------------------------------------------------------
 * 缓存与内存布局
 * ---------------------------------------------------------------------------
 * TX/RX 环形缓冲、RX DMA落地区、TX 暂存区位于顶部 4 MiB 不可缓存 SDRAM，UART DMA 与 CPU
 * 共享这些缓冲时不需要逐事件写回/失效；仅由 CPU 使用的 printf/行临时工作缓冲也已迁到
 * 可缓存 SDRAM，以尽量释放片内 SRAM。它们不参与 DMA，并且 BSP_UART_Init() 只允许在 FMC 初始化后调用。
 *
 * ---------------------------------------------------------------------------
 * USART DMA 的 TRBUFF 芯片勘误规避配置
 * ---------------------------------------------------------------------------
 * BSP_UART_Init() 会在 RX/TX DMA数据流尚未 EN 的时候设置 DMA_SxCR.TRBUFF。
 * 这是 STM32H743 USART+DMA数据流-lock 芯片勘误的规避措施。不要因为 CubeMX 没有
 * 直接表达这个位就删除它。
 *
 * ---------------------------------------------------------------------------
 * IRQ 并发原则
 * ---------------------------------------------------------------------------
 * USART1 IRQ 与 RX DMA IRQ 使用相同抢占优先级，使它们不能互相抢占，同时修改同一个
 * RX 生产者/环形缓冲状态。TX DMA/LCD DMA 使用较低优先级。不要简单地把所有 DMA IRQ
 * 都改成 VERY_HIGH；NVIC 抢占优先级与 DMA 控制器 arbitration priority 是两个概念。
 *
 * @par 最小使用示例
 * @code
 * // 前提：MX_DMA_Init、MX_FMC_Init、MX_USART1_UART_Init 已完成。
 * BSP_UART_Init();
 * BSP_Printf("就绪\r\n");
 *
 * for (;;) {
 *     char line[64];
 *     int r = BSP_UART_ReadLine(line, sizeof(line));
 *     if (r > 0) {
 *         // 解析完整命令行
 *     } else if (r < 0) {
 *         BSP_Printf("bad command\r\n");
 *     }
 *     BSP_UART_Service();
 * }
 * @endcode
 *
 * @warning
 * BSP_Printf()/BSP_UART_Write() 是“立即入环形缓冲、立即返回”的非阻塞接口。环形缓冲满时
 * 允许短写/丢整条 printf；不要在调用端改成死循环等待环形缓冲空闲，否则会把系统重新
 * 变成阻塞式 UART。
 */

/**
 * @section uart_performance_policy 性能优化后的内存/服务策略
 * - TX/RX 环形缓冲、TX 暂存区、RX DMA落地区仍在顶部4MiB NC SDRAM，保持DMA零缓存维护；
 * - printf 临时工作缓冲与命令行临时工作缓冲只由 CPU 访问，现放可缓存 SDRAM，用容量换片内 SRAM；
 * - TX 暂存区预期哈希在字节-复制时顺便计算，完成后仍复算一次，stgVerify诊断能力不变；
 * - RX健康状态采用错误回调即时恢复 + 1ms硬件兜底轮询，正常主循环不再每轮重复读外设状态。
 *
 * @section uart_quick_start 第一次使用 UART BSP：按这个顺序即可
 *
 * **初始化前提**：`MX_DMA_Init()`、`MX_FMC_Init()`、`MX_USART1_UART_Init()` 已完成；USART1 为
 * 2,000,000 baud / 8N1，RX DMA 循环、TX DMA 普通。然后只调用一次 BSP_UART_Init()。
 *
 * **主循环必须做的事**：每轮调用 BSP_UART_Service()。RX 的 HT/TC/空闲数据捕获主要发生在
 * HAL 回调/IRQ 路径，但 TX DMA 触发、暂存区校验和 RX 错误恢复需要主循环服务函数。
 *
 * @par 文本控制台最小模板
 * @code
 * BSP_UART_Init();
 * BSP_Printf("就绪\\r\\n");
 *
 * for (;;) {
 *     char line[64];
 *     int rc;
 *
 *     BSP_UART_Service();
 *     rc = BSP_UART_ReadLine(line, sizeof(line));
 *     if (rc == 1) {
 *         // line 已经是 '\\0' 结尾的完整 ASCII 命令，可安全解析。
 *         handle_command(line);
 *     } else if (rc < 0) {
 *         // 超长或包含非法文本字节的整行已经被丢弃，不要执行残缺命令。
 *         BSP_Printf("invalid command\\r\\n");
 *     }
 * }
 * @endcode
 *
 * @par 二进制 RX 模板
 * `BSP_UART_Getc()/Read()/Peek()` 不做文本过滤，适合协议帧。不要同时让两个独立消费者
 * 无协调地消费同一个 RX 软件环形缓冲，否则谁先读到数据取决于调用顺序。
 *
 * @par 非阻塞 TX 的正确理解
 * `BSP_UART_Write()` 返回的是“成功复制进软件 TX 环形缓冲的字节数”，不是“已经从串口线发送完成”。
 * `BSP_Printf()` 如果放不下**完整消息**会整条丢弃并统计 printfDrop；`BSP_UART_Write()` 则允许短写。
 * 如果上层要求可靠发送大块数据，应保存未入队的尾部，在以后服务函数周期再次尝试，而不是在函数内
 * `while(TxFree()==0)` 死等。
 *
 * @par 如何判断驱动是否健康
 * 定期读取 BSP_UART_GetDiagnostics()，正常稳定运行重点关注：
 * `rx_dropped_bytes / PE / FE / NE / ORE / dma_errors / rx_position_mismatches /
 * tx_stage_verify_failures / tx_start_failures / tx_dma_dropped_bytes / tx_dma_recovery_failures / tx_dma_timeouts / printfDrop`。
 * 这些计数长期为0最理想；任何持续增长都应该先定位根因，不要简单清零掩盖问题。
 *
 * @warning 当前环形缓冲并发模型按“有限生产者/消费者 + ISR/main”设计，不是通用多线程队列。
 *          如果以后引入 RTOS、多任务同时 printf/写/Read，必须重新审计 SPSC 假设和临界区。
 */

/*
 * ---------------------------------------------------------------------------
 * 调用语义速查
 * ---------------------------------------------------------------------------
 * BSP_UART_Write/Putc/Printf : 生产者，尽力立即入 TX 环形缓冲，不等待线缆发送完成；
 * BSP_UART_Service           : 主循环维护 TX DMA 触发、暂存区校验和 RX 恢复；
 * HAL 回调s              : ISR 事件入口，禁止在应用层直接调用；
 * BSP_UART_Getc/Read         : binary-写回消费 RX 环形缓冲；
 * BSP_UART_ReadLine          : 在 binary 环形缓冲之上提供独立的文本命令组包器。
 *
 * 如果未来加入 RTOS/多线程，这套环形缓冲当前的 SPSC 假设必须重新审计；不能仅靠给函数套 mutex
 * 就默认 ISR 生产者/消费者与多线程生产者的内存顺序仍然正确。
 */

/**
 * @section uart_capacity_contract 修改缓冲区容量前必须保持的数学约束
 * TX/RX 软件环形缓冲使用 `mask = size - 1` 做回卷，因此 **TX_RING_SIZE 与 RX_RING_SIZE 必须是 2 的幂**；
 * `bsp_uart.c` 用 `MEM_STATIC_ASSERT` 在编译期锁定这一点。RX DMA落地区的 HT 事件固定在一半边界，所以
 * `RX_DMA_SIZE` 必须为偶数；TX 暂存区还必须不大于 TX 环形缓冲、能被 HAL DMA 16位长度表示，并保持
 * 缓存-行整数倍/对齐约束。
 *
 * 增大环形缓冲只能提高突发吸收能力，不会提高 2 Mbps 物理串口吞吐。若 `TxFree()` 长期接近0或 dropped 计数器
 * 持续增长，应先减少日志速率/改协议，而不是无上限扩大 NC SDRAM 缓冲区；同理，增大 RX 环形缓冲也不能修复
 * 主循环长期不消费命令或 RX DMA 回调被高优先级中断饿死的问题。
 */

/* ========================================================================== */
/*                              缓冲区容量                                     */
/* ========================================================================== */
#define BSP_UART_TX_RING_SIZE       16384U /**< TX 软件环形缓冲：16 KiB。 */
#define BSP_UART_TX_STAGE_SIZE       1024U /**< 固定对齐 DMA 暂存区：1 KiB。 */
#define BSP_UART_RX_RING_SIZE        8192U /**< RX 软件环形缓冲：8 KiB。 */
#define BSP_UART_RX_DMA_SIZE         2048U /**< RX 循环 DMA落地区：2 KiB；HT=1 KiB。 */
#define BSP_UART_PRINTF_BUFFER_SIZE   512U /**< vsnprintf 临时缓冲：512 字节。 */
#define BSP_UART_LINE_BUFFER_SIZE     256U /**< 命令行组包内部缓冲：256 字节。 */

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================== */
/*                              初始化 / 服务                               */
/* ========================================================================== */
/**
 * @brief 初始化 UART BSP 的软件状态，并启动 USART1 ReceiveToIdle 循环 DMA。
 *
 * @details 会清空 TX/RX 环形缓冲、行解析器、诊断计数，设置 H743 USART DMA 的 TRBUFF 芯片勘误规避配置，
 * 配置/启动 2KiB 循环 RX DMA落地区缓冲区；TX 只有真正有数据入环形缓冲时才触发 DMA。
 *
 * @pre `MX_DMA_Init()`、`MX_FMC_Init()`、`MX_USART1_UART_Init()` 已完成；顶部4MiB NC SDRAM 可用。
 * @post 正常情况下 BSP_UART_IsRxDmaActive()==1。
 * @warning 启动流程只调用一次；不要在运行期把它当“清错误”函数反复重置整个 UART 状态机。
 */

void BSP_UART_Init(void);

/**
 * @brief UART 主循环维护点；正常情况下快速返回，建议每轮超级循环调用一次。
 *
 * @details 负责三类不应塞进 ISR 的工作：
 * 1) 在合适时机验证上一块 TX 暂存区在 DMA 生命周期中没有被改写；
 * 2) 当 TX 环形缓冲有数据且 DMA 空闲时触发下一块暂存区 DMA；
 * 3) 检测 HAL/原始 UART 错误或 RX DMA 状态不一致，并在主循环恢复 ReceiveToIdle DMA。
 *
 * @note RX 的 HT/TC/空闲回调仍会在 IRQ 中把新数据搬到 RX 软件环形缓冲；服务不是轮询收字节。
 */

void BSP_UART_Service(void);

/* ========================================================================== */
/*                                  TX 接口                                     */
/* ========================================================================== */
/**
 * @brief 非阻塞格式化日志，并尝试把**完整消息**一次性放入 TX 软件环形缓冲。
 * @param fmt printf 格式串，NULL 返回-1。
 * @return >0=完整消息已入队的字节数；0=消息因临时工作缓冲/环形缓冲空间不足被整条丢弃；<0=格式化错误。
 *
 * @details 使用固定 512B 临时工作缓冲。`vsnprintf()` 需要的长度 >=512 时不会发送截断文本，而是整条丢弃；
 * TX 环形缓冲当前放不下完整消息时也整条丢弃，并累计 dropped_messages/字节。这样多条日志不会互相拼成残句。
 *
 * @warning 这是尽力式日志接口，不是可靠传输协议；设计为主循环/单线程使用，不保证 ISR/可重入安全。
 */

int BSP_Printf(const char *fmt, ...);

/**
 * @brief 尝试把一个字节放入 TX 软件环形缓冲，并在发送链空闲时推进 TX DMA。
 * @param c 要发送的原始 8 位字节；0x00 也是合法数据，不进行文本编码或字符集转换。
 * @return 0 表示字节已经进入软件队列；-1 表示当前 TX 环形缓冲已满，调用者可稍后重试。
 * @note 返回 0 只代表软件入队成功，并不表示该字节已经从 USART1 引脚发送完成。
 */
int BSP_UART_Putc(uint8_t c);

/**
 * @brief 非阻塞复制一段二进制数据到 TX 软件环形缓冲。
 * @param data 源数据；NULL 返回0。
 * @param length 希望入队的字节数；0 返回0。
 * @return 实际入队字节数，允许小于长度；函数不会等待环形缓冲腾空间。
 *
 * @par 可靠上层重试示例
 * @code
 * uint16_t offset = 0U;
 * while (offset < total) {             // 真实工程中应跨多个超级循环状态保存offset，不要忙等。
 *     int n = BSP_UART_Write(&buf[offset], (uint16_t)(total - offset));
 *     if (n <= 0) break;
 *     offset += (uint16_t)n;
 * }
 * @endcode
 */

int BSP_UART_Write(const uint8_t *data, uint16_t length);
/**
 * @brief 返回 TX 软件环形缓冲当前可立即接受的字节数快照。
 * @return 当前空闲容量，单位字节；结果饱和到 `uint16_t` 范围。
 * @note 这是瞬时值，IRQ/主循环随后可能改变；适合流控决策，不应用于构造无锁“先检查再保证成功”的假设。
 */
uint16_t BSP_UART_TxFree(void);
/**
 * @brief 返回 TX 环形缓冲当前尚未退休的字节数快照。
 * @return 当前待发送/待退休字节数，单位字节；结果饱和到 `uint16_t` 范围。
 * @note 包括已经进入环形缓冲、可能正在暂存区/DMA 中但尚未从队列语义退休的数据。
 */
uint16_t BSP_UART_TxPending(void);
/**
 * @brief 综合检查 USART1 RX DMA/HAL 句柄是否仍处于活动接收状态。
 * @return 1=当前认为 RX DMA 活动；0=异常或未启动。
 * @note BSP_UART_Service() 会尝试恢复异常状态；该接口主要供状态/诊断。
 */

uint8_t BSP_UART_IsRxDmaActive(void);

/* ========================================================================== */
/*                                  RX 接口                                     */
/* ========================================================================== */
/**
 * @brief 返回 RX 软件环形缓冲当前可消费的原始字节数。
 * @return 当前消费者可立即读取的字节数，单位字节。
 * @note 字节已经从循环 DMA 落地区搬进软件环形缓冲；与 DMA NDTR 的瞬时位置不是同一个概念。
 */
uint16_t BSP_UART_Available(void);
/**
 * @brief 从 RX 软件环形缓冲非阻塞取出一个原始字节。
 * @return 0..255=有效数据；-1=当前环形缓冲为空。
 * @note 不做 ASCII/协议解释，二进制 0x00 也是合法返回值，因此必须用 -1 判断“无数据”。
 */

int BSP_UART_Getc(void);
/**
 * @brief 从 RX 软件环形缓冲非阻塞批量读取原始二进制数据。
 * @param buffer 输出缓冲；NULL 返回0。
 * @param max_length 本次最多取多少字节。
 * @return 实际取出的字节数，0 表示当前无数据或参数无效。
 */

uint16_t BSP_UART_Read(uint8_t *buffer, uint16_t max_length);
/**
 * @brief 查看 RX 环形缓冲下一个原始字节但不移动消费者尾指针。
 * @return 0..255=下一字节；-1=当前无数据。
 * @note 连续 Peek 不会消费数据；真正前进需字符读取/字节读取/按行读取接口。
 */

int BSP_UART_Peek(void);
/**
 * @brief 丢弃当前软件 RX 环形缓冲、DMA落地区中尚未发布的旧字节以及未完成文本行。
 *
 * @details 会在短临界区把软件尾指针追到头指针，并把 DMA read_position 对齐到当前硬件生产者；
 * 不停止循环 DMA，刷出完成后新收到的数据仍会继续进入环形缓冲。
 *
 * @warning 这是“丢弃未处理输入”，不是 UART 硬件重启接口；协议层调用前要确认确实允许丢数据。
 */

void BSP_UART_RxFlush(void);

/**
 * @brief 在原始接收环形缓冲之上非阻塞组装一条 ASCII 控制台命令。
 * @param line 用户输出缓冲。
 * @param max_length `line` 总容量，包含结尾 `\\0`；小于2时返回0。
 * @return 1=得到一条完整合法行；0=尚未收到完整行；-1=完整但非法/超长的行已被安全丢弃。
 *
 * @details
 * - CR 或 LF 都可结束一行，连续空行被忽略；
 * - 退格键/DEL 可删除已输入字符；
 * - 非可打印 ASCII 会使当前行进入丢弃状态直到下一个 CR/LF；
 * - 超过内部行缓冲区的命令不会静默截断执行，而是整行丢弃并返回-1。
 *
 * @warning `line` 只有在返回1时才应交给命令解析器；返回-1时不要执行任何残留文本。
 */

int BSP_UART_ReadLine(char *line, uint16_t max_length);

/* ========================================================================== */
/*                                诊断结构                                     */
/* ========================================================================== */
/**
 * @brief UART 驱动累计诊断快照。
 * @details 除 tx_pending/rx_available/rx_dma_active 外，大部分字段从 BSP_UART_Init()
 * 开始单调累加，用于长期真机观察是否发生偶发错误。
 */
typedef struct {
    uint16_t tx_pending;                 /**< 当前 TX 环形缓冲待发送字节。 */
    uint16_t rx_available;               /**< 当前 RX 软件环形缓冲可读字节。 */
    uint8_t tx_dma_busy;                 /**< 1=当前存在一笔已启动但尚未退休的 TX DMA。 */
    uint8_t rx_dma_active;               /**< RX DMA 当前是否活动。 */
    uint32_t tx_dma_inflight_ms;         /**< 当前 TX DMA 在途年龄；空闲时为0。 */
    uint32_t rx_dropped_bytes;           /**< RX 软件环形缓冲满导致丢失的字节数。 */
    uint32_t error_events;               /**< HAL UART 错误回调总次数。 */
    uint32_t parity_errors;              /**< UART 奇偶校验错误（PE）累计次数。 */
    uint32_t framing_errors;             /**< UART 帧格式错误（FE）累计次数。 */
    uint32_t noise_errors;               /**< UART 噪声错误（NE）累计次数。 */
    uint32_t overrun_errors;             /**< UART 接收溢出错误（ORE）累计次数。 */
    uint32_t dma_errors;                 /**< HAL 报告 `HAL_UART_ERROR_DMA` 的累计次数。 */
    uint32_t rx_restarts;                /**< RX DMA 成功恢复次数。 */
    uint32_t rx_restart_failures;        /**< RX DMA 恢复失败次数。 */
    uint32_t tx_start_failures;          /**< HAL_UART_Transmit_DMA 启动失败次数。 */
    uint32_t tx_dma_dropped_bytes;       /**< TX DMA异常路径中退休/丢弃的字节统计。 */
    uint32_t tx_dma_recoveries;          /**< HAL DMA 错误后主循环成功收尾/复位 TX DMA 的次数。 */
    uint32_t tx_dma_recovery_failures;   /**< 上述 TX DMA 收尾失败次数。 */
    uint32_t tx_dma_timeouts;            /**< 启动成功后超过在途上限、被主动收敛的次数。 */
    uint32_t tx_dma_starts;              /**< TX DMA 成功启动次数。 */
    uint32_t tx_dma_completions;         /**< TX DMA 完成回调次数。 */
    uint32_t tx_stage_verify_failures;   /**< 暂存区哈希在 DMA 生命周期中发生变化的次数。 */
    uint32_t rx_dma_events;              /**< 所有RX事件总数。 */
    uint32_t rx_idle_events;             /**< USART 空闲事件数。 */
    uint32_t rx_ht_events;               /**< DMA HT事件数。 */
    uint32_t rx_tc_events;               /**< DMA TC事件数。 */
    uint32_t rx_stale_ht_events;         /**< 被安全忽略的陈旧HT事件数。 */
    uint32_t rx_stale_tc_events;         /**< 被安全忽略的陈旧TC事件数。 */
    uint32_t rx_position_mismatches;     /**< 回调位置与期望边界不一致统计。 */
    uint32_t rx_bytes_captured;          /**< 从 DMA落地区成功搬入软件环形缓冲的字节总数。 */
    uint32_t rx_console_invalid_bytes;   /**< ReadLine 过滤的非法文本字节数。 */
    uint32_t tx_bytes_queued;            /**< 上层成功写入TX环形缓冲的累计字节。 */
    uint32_t tx_bytes_completed;         /**< DMA 成功退休的累计字节。 */
    uint32_t tx_printf_dropped_messages; /**< BSP_Printf 因空间不足丢弃的消息条数。 */
    uint32_t tx_printf_dropped_bytes;    /**< 对应被丢弃的格式化字节总数。 */
} BSP_UART_Diagnostics;

/**
 * @brief 获取一份低开销 UART 诊断快照，不为了状态而长时间屏蔽 2Mbps 中断。
 * @param diag 输出结构；NULL 时直接返回。
 *
 * @details 适合 `status` 命令/屏幕状态页读取全部计数。单个自然对齐的32位计数读取是原子的，
 * 但函数故意不关中断，因此多个字段之间可能恰好跨过一次 ISR 更新而相差一个事件；诊断用途可接受，
 * 换来的是不会因为格式化/读取一大组字段而阻塞 2Mbps RX。读取不会清零累计计数。
 */

void BSP_UART_GetDiagnostics(BSP_UART_Diagnostics *diag);
/**
 * @brief 快速读取 RX 软件环形缓冲因空间不足累计丢弃的字节数。
 * @return 自 BSP_UART_Init() 起累计值；读取不清零。
 * @note 非0说明消费者长期跟不上 RX 输入或主循环被阻塞，应先定位吞吐/调度问题。
 */

uint32_t BSP_UART_GetRxDroppedBytes(void);
/**
 * @brief 快速读取 UART 错误事件累计总数。
 * @return 自 BSP_UART_Init() 起累计值；读取不清零。
 * @note PE/FE/NE/ORE/DMA 等细分请使用 BSP_UART_GetDiagnostics()。
 */
uint32_t BSP_UART_GetErrorCount(void);

/**
 * @brief 返回 TX DMA 成功启动次数。
 * @return 自 `BSP_UART_Init()` 起累计成功启动的 TX DMA 块数量，32 位自然回绕。
 * @note 与完成数量对照可快速发现 TX DMA 是否长期卡在在途状态。
 */
uint32_t BSP_UART_GetTxDmaStartCount(void);
/**
 * @brief 返回 TX DMA 完成回调次数。
 * @return 自初始化以来成功退休的 TX DMA 块数量，32 位自然回绕。
 * @note 正常长期运行开始/完成应大体对应；瞬时可能因当前仍有一块 DMA 在飞而相差 1。
 */
uint32_t BSP_UART_GetTxDmaCompleteCount(void);
/**
 * @brief 返回 RX 空闲/HT/TC 事件累计总数。
 * @return 自初始化以来 RX DMA/空闲事件的累计数量，32 位自然回绕。
 * @note 用于确认循环 RX DMA/IRQ 持续活跃；细分事件见 `BSP_UART_Diagnostics`。
 */
uint32_t BSP_UART_GetRxDmaEventCount(void);
/**
 * @brief 返回上层成功复制进 TX 软件环形缓冲的累计字节数。
 * @return 自初始化以来累计排队字节数，32 位自然回绕。
 * @note 这是“已排队”统计，不等于物理线上已经完成发送。
 */
uint32_t BSP_UART_GetTxBytesQueued(void);
/**
 * @brief 返回 TX DMA 已成功退休的累计字节数。
 * @return 自初始化以来物理发送链已经退休的累计字节数，32 位自然回绕。
 * @note 与已排队数量对照可观察发送积压；两者都允许自然回绕。
 */
uint32_t BSP_UART_GetTxBytesCompleted(void);
/**
 * @brief 返回 `BSP_Printf()` 因临时工作缓冲/环形缓冲空间不足而整条丢弃的消息数量。
 * @return 自初始化以来累计丢弃的格式化日志消息条数，32 位自然回绕。
 * @note 持续增长通常表示日志产生速度高于 2 Mbit/s 链路或上位机消费能力。
 */
uint32_t BSP_UART_GetTxPrintfDroppedMessages(void);
/**
 * @brief 返回被 `BSP_Printf()` 丢弃消息对应的累计字节数。
 * @return 自初始化以来因整条日志丢弃而损失的累计字节数，32 位自然回绕。
 * @note 与丢弃消息数量一起衡量日志压力，不参与 UART 错误恢复。
 */
uint32_t BSP_UART_GetTxPrintfDroppedBytes(void);

#ifdef __cplusplus
}
#endif

#endif /* BSP_UART_H：头文件保护结束。 */
