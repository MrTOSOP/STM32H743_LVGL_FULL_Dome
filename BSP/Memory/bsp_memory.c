/**
 * @file bsp_memory.c
 * @brief 内存可达性、Cortex-M7 D-缓存一致性辅助函数与 W9825G6KH 初始化序列。
 *
 * @details
 * 本模块只提供“运行时内存规则”和 SDRAM 芯片命令序列，不负责修改 MPU；MPU 的
 * 配置源在 .ioc。DMA 辅助函数的设计目标是把 H743 上最容易出错的两类问题集中处理：
 * 1) 某个 DMA 主设备根本到不了目标 RAM；
 * 2) CPU D-缓存与 DMA 直接访问物理 RAM 看到的内容不一致。
 */

/**
 * @section memory_c_reading_guide 维护者阅读 bsp_memory.c 的推荐顺序
 * 先把“总线可达性”和“缓存一致性”分开理解：可访问() 只看主设备能不能到，Prepare/失效
 * 才处理 CPU 缓存一致性交接。最后的 BSP_SDRAM_Initialize() 又是独立的 SDRAM 芯片命令序列。
 * 三类职责不要合并，否则以后很容易把“MPU设NC”误当成“DMA一定能访问”。
 */

/**
 * @section memory_runtime_rules 运行时内存规则
 *
 * “DMA 能否访问”与“CPU 是否可缓存”是两个独立维度：MPU 只影响 CPU 内存属性，不会
 * 让 BDMA 突然获得 FMC SDRAM 的总线通路。因此本模块同时提供可访问() 与缓存辅助函数，
 * 调用者应先确认主设备可达，再决定是否需要写回/失效。
 *
 * 缓存一致性交接的方向必须区分：
 *   CPU -> DMA(TX) : 写回，让 RAM 得到 CPU 脏缓存行；
 *   DMA -> CPU(RX) : 失效，让 CPU 丢弃旧缓存行后重新从 RAM 取数据；
 *   双向共享       : 根据明确所有权点做写回/失效，不要无脑完整缓存刷出。
 *
 * 本工程强烈推荐把长期 DMA 共享缓冲区放 MEM_SDRAM_DMA / MEM_BDMA_BUFFER 的 NC 区，
 * 这样可以减少缓存维护和行-sharing 风险；可缓存 SDRAM 更适合 CPU 大数组和帧缓冲。
 */

/**
 * @section memory_impl_boundary 实现层边界：地址判定、缓存一致性交接、SDRAM 命令互不替代
 * `range_inside()`/`BSP_Memory_*CanAccess()` 是纯地址范围判断，不会触碰目标内存；缓存辅助函数只操作
 * Cortex-M7 D-缓存缓存维护指令，不会替 DMA 建立所有权；`BSP_SDRAM_Initialize()` 才真正向
 * FMC SDRAM 寄存器组发送 JEDEC/芯片初始化命令。维护时不要为了“统一入口”把三类动作合并成一个隐式副作用函数。
 *
 * 尤其要注意：一个地址返回 DMA12CanAccess=1，只说明 DMA1/2 总线可达；如果该地址处于可缓存 MPU 区域，
 * CPU->DMA 或 DMA->CPU 仍必须在明确所有权边界执行相应写回/失效。反过来，把区域设成 NC 也
 * 不会让本来不可达的 BDMA 获得 FMC SDRAM 访问能力。
 */

#include "bsp_memory.h"
#include "stm32h7xx.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#define SDRAM_MODE_BURST_LENGTH_2     ((uint16_t)0x0001U)
#define SDRAM_MODE_BURST_SEQUENTIAL   ((uint16_t)0x0000U)
#define SDRAM_MODE_CAS_LATENCY_3      ((uint16_t)0x0030U)
#define SDRAM_MODE_STANDARD           ((uint16_t)0x0000U)
#define SDRAM_MODE_WRITE_BURST_SINGLE ((uint16_t)0x0200U)

/*
 * CubeMX 当前 .ioc 让 MPU Region3 覆盖 SDRAM 低 8 MiB。ARMv7-M MPU 中区域编号
 * 越高优先级越高，因此 Region3 会覆盖 Region0 的 32 MiB WB 属性。
 * 8 MiB = 2^23，对应 `RASR.SIZE` 编码 23 - 1 = 22。
 */
#define BSP_MPU_LVGL_WT_REGION_NUMBER   3UL
#define BSP_MPU_LVGL_WT_SIZE_ENCODING  22UL
#define BSP_MPU_FULL_ACCESS_ENCODING    3UL

/* ARMv7-M 的 MPU RBAR/RASR 位域布局属于处理器架构规范，而不是 STM32 私有定义。
 * 这里保留一个很小的本地解码逻辑，避免依赖不同 Keil Pack/CMSIS 版本中曾经变动过的可选位域别名；
 * 这样运行时 MPU 合同检查不会因为头文件版本差异而失去可移植性。 */
#define BSP_MPU_RBAR_ADDR_MASK          0xFFFFFFE0UL
#define BSP_MPU_RASR_ENABLE_MASK        (1UL << 0)
#define BSP_MPU_RASR_SIZE_POS           1UL
#define BSP_MPU_RASR_SIZE_MASK          (0x1FUL << BSP_MPU_RASR_SIZE_POS)
#define BSP_MPU_RASR_SRD_MASK           (0xFFUL << 8)
#define BSP_MPU_RASR_B_MASK             (1UL << 16)
#define BSP_MPU_RASR_C_MASK             (1UL << 17)
#define BSP_MPU_RASR_S_MASK             (1UL << 18)
#define BSP_MPU_RASR_TEX_POS            19UL
#define BSP_MPU_RASR_TEX_MASK           (0x7UL << BSP_MPU_RASR_TEX_POS)
#define BSP_MPU_RASR_AP_POS             24UL
#define BSP_MPU_RASR_AP_MASK            (0x7UL << BSP_MPU_RASR_AP_POS)
#define BSP_MPU_RASR_XN_MASK            (1UL << 28)

/**
 * @brief 判断 [地址, 地址+长度-1] 是否完整落在 [基线, 基线+大小减一]。
 * @details 同时检查整数溢出，避免“尾地址回绕后误判为在范围内”。长度==0 时按
 * 起始地址是否位于区域内判断，供少数纯地址查询使用。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 * @param base 候选目标内存区域的首地址。
 * @param size 候选内存区域容量，单位字节。
 */
static uint8_t range_inside(uintptr_t address, size_t length, uintptr_t base, size_t size)
{
    /* 局部变量：`end`：当前待验证地址区间的尾后地址；通过显式溢出检查后才参与区域边界比较。 */
    uintptr_t end;
    /* 局部变量：`limit`：当前地址/容量判断使用的上界值。 */
    uintptr_t limit;

    /* `base + size` 也必须先做溢出保护。当前工程常量本身都安全，但这个辅助函数是公共
     * 判定核心；如果后续 AI 增加新的区域却给了错误尺寸，不能让 limit 回绕后误判可达。 */
    if (size == 0U || size > (size_t)(UINTPTR_MAX - base)) {
        return 0U;
    }
    limit = base + (uintptr_t)size;

    if (length == 0U) {
        return (address >= base && address < limit) ? 1U : 0U;
    }
    if (length > (size_t)UINTPTR_MAX || address > (UINTPTR_MAX - (uintptr_t)(length - 1U))) {
        return 0U;
    }
    end = address + (uintptr_t)(length - 1U);
    return (address >= base && end < limit) ? 1U : 0U;
}

/**
 * @brief DMA1/2 总线可达性白名单实现。
 * @details 当前允许 Flash、AXI SRAM、D2 SRAM1/2/3、SRAM4 与 FMC SDRAM，明确排除 ITCM/DTCM。
 * 本函数只回答“DMA 主设备能不能到这个物理区间”，不自动保证缓存一致性、所有权或外设配置。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 */
uint8_t BSP_Memory_DMA12CanAccess(const void *address, size_t length)
{
    /* 局部变量：`a`：待检查缓冲区首地址转换成整数地址；用于与 DMA1/2 可达内存区间做无符号范围比较。 */
    uintptr_t a = (uintptr_t)address;

    return (uint8_t)(
        range_inside(a, length, MEM_FLASH_BASE, MEM_FLASH_SIZE) ||
        range_inside(a, length, MEM_AXISRAM_BASE, MEM_AXISRAM_SIZE) ||
        range_inside(a, length, MEM_SRAM123_BASE, MEM_SRAM123_SIZE) ||
        range_inside(a, length, MEM_SRAM4_BASE, MEM_SRAM4_SIZE) ||
        range_inside(a, length, MEM_SDRAM_BASE, MEM_SDRAM_SIZE));
}

/**
 * @brief DMA2D/Chrom-ART 的工程级总线可达性白名单。
 * @details 当前只开放图形链确实需要的 Flash、AXI SRAM、D2 SRAM1/2/3 与 FMC SDRAM。
 * 这比“按所有理论可达区域全部放开”更保守，能在以后误把 TCM/SRAM4 地址交给图形 DMA 时
 * 尽早失败；若未来新增其它 DMA2D 用例，应先审计总线拓扑、MPU 和缓存所有权再扩大白名单。
 *
 * @param address 待访问区间首地址。
 * @param length 连续字节数。
 */
uint8_t BSP_Memory_DMA2DCanAccess(const void *address, size_t length)
{
    /* 局部变量：`a`：待检查缓冲区首地址转换成整数地址；用于验证 DMA2D 是否可访问完整区间。 */
    uintptr_t a = (uintptr_t)address;

    return (uint8_t)(
        range_inside(a, length, MEM_FLASH_BASE, MEM_FLASH_SIZE) ||
        range_inside(a, length, MEM_AXISRAM_BASE, MEM_AXISRAM_SIZE) ||
        range_inside(a, length, MEM_SRAM123_BASE, MEM_SRAM123_SIZE) ||
        range_inside(a, length, MEM_SDRAM_BASE, MEM_SDRAM_SIZE));
}

/**
 * @brief MDMA 总线可达性白名单实现。
 * @details 相比 DMA1/2，MDMA 还允许访问 ITCM/DTCM；同时可访问 AXI/D2/SRAM4/FMC SDRAM。
 * 源/目标数据宽度、触发方式、缓存一致性交接仍由具体 MDMA 使用者负责。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 */
uint8_t BSP_Memory_MDMACanAccess(const void *address, size_t length)
{
    /* 局部变量：`a`：待检查缓冲区首地址转换成整数地址；用于验证 MDMA 可达性。 */
    uintptr_t a = (uintptr_t)address;

    return (uint8_t)(
        range_inside(a, length, MEM_FLASH_BASE, MEM_FLASH_SIZE) ||
        range_inside(a, length, MEM_ITCM_BASE, MEM_ITCM_SIZE) ||
        range_inside(a, length, MEM_DTCM_BASE, MEM_DTCM_SIZE) ||
        range_inside(a, length, MEM_AXISRAM_BASE, MEM_AXISRAM_SIZE) ||
        range_inside(a, length, MEM_SRAM123_BASE, MEM_SRAM123_SIZE) ||
        range_inside(a, length, MEM_SRAM4_BASE, MEM_SRAM4_SIZE) ||
        range_inside(a, length, MEM_SDRAM_BASE, MEM_SDRAM_SIZE));
}

/**
 * @brief 本工程 BDMA 可达策略实现：故意只接受 SRAM4。
 * @details H743 BDMA 位于 D3 域，不能直接访问 FMC SDRAM。把辅助函数白名单收窄到 SRAM4 可以在软件层
 * 尽早拒绝错误缓冲区；需要大容量外存时采用 BDMA<->SRAM4 + MDMA<->SDRAM 两级搬运。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 */
uint8_t BSP_Memory_BDMACanAccess(const void *address, size_t length)
{
    /* 局部变量：`a`：待检查缓冲区首地址转换成整数地址；用于验证 BDMA 可达性。 */
    uintptr_t a = (uintptr_t)address;
    return range_inside(a, length, MEM_SRAM4_BASE, MEM_SRAM4_SIZE);
}

/**
 * @brief 判断完整区间是否位于 LVGL/DMA2D 专用写直达 SDRAM。
 * @details 这是对工程固定地址合同的分类，用于启动诊断和防止链接器/MPU 漂移；不读取 MPU 寄存器。
 * @param address 待分类/检查的内存地址。
 * @param length 从地址开始的连续区间长度，单位字节。
 */
uint8_t BSP_Memory_IsWriteThroughSdram(const void *address, size_t length)
{
    return range_inside((uintptr_t)address, length, MEM_SDRAM_WT_BASE, MEM_SDRAM_WT_SIZE);
}

/**
 * @brief 从 MPU 硬件寄存器确认 LVGL/DMA2D 写直达覆盖区已真正生效。
 * @details
 * 阶段-2 不能只看链接器地址：若只改 .ioc/分散加载文件却忘了重新生成，低 8 MiB 仍会
 * 继承 Region0 的写回属性。此时 LVGL 原生 DMA2D 局部写之后的缓存失效
 * 可能把同一缓存行上尚未写回的软件绘制像素一起丢弃。
 *
 * 当前 Region3 合同：基线=0xC0000000、尺寸=8 MiB、ENABLE=1、XN=1、AP=完整访问、
 * TEX=0、S=0、C=1、B=0、SRD=0。这里只读区域，调用结束会恢复原 RNR。
 */
uint8_t BSP_Memory_IsLvglDma2dMpuReady(void)
{
    /* 局部变量：`primask`：进入临界区前的 PRIMASK 快照；退出时必须原样恢复，不能无条件开中断。 */
    uint32_t primask;
    /* 局部变量：`saved_rnr`：读取目标 MPU 区域前保存的 MPU RNR，函数返回前必须恢复。 */
    uint32_t saved_rnr;
    /* 局部变量：`rbar`：当前选中 MPU 区域的 RBAR 寄存器快照。 */
    uint32_t rbar;
    /* 局部变量：`rasr`：当前选中 MPU 区域的 RASR 寄存器快照。 */
    uint32_t rasr;
    /* 局部变量：`size_encoding`：从 MPU RASR 读取的 Region 大小编码；用于验证 LVGL WT SDRAM 区是否保持约定的 8 MiB 大小。 */
    uint32_t size_encoding;
    /* 局部变量：`ap_encoding`：从 MPU RASR 读取的访问权限 AP 编码；用于验证 CPU 对 LVGL SDRAM 区具有预期读写权限。 */
    uint32_t ap_encoding;
    /* 局部变量：`tex_encoding`：从 MPU RASR 读取的 TEX/缓存属性编码；与 C/B/S 位共同验证 WT 内存属性。 */
    uint32_t tex_encoding;

    if (!BSP_Memory_IsMpuEnabled()) return 0U;

    /* RNR 是核级共享寄存器。虽然工程里没有 ISR 会改 MPU，这里仍用极短临界区确保诊断读取原子。 */
    primask = __get_PRIMASK();
    __disable_irq();
    saved_rnr = MPU->RNR;
    MPU->RNR = BSP_MPU_LVGL_WT_REGION_NUMBER;
    __DSB();
    rbar = MPU->RBAR;
    rasr = MPU->RASR;
    MPU->RNR = saved_rnr;
    __DSB();
    if (primask == 0U) __enable_irq();

    size_encoding = (rasr & BSP_MPU_RASR_SIZE_MASK) >> BSP_MPU_RASR_SIZE_POS;
    ap_encoding = (rasr & BSP_MPU_RASR_AP_MASK) >> BSP_MPU_RASR_AP_POS;
    tex_encoding = (rasr & BSP_MPU_RASR_TEX_MASK) >> BSP_MPU_RASR_TEX_POS;

    return (uint8_t)(
        ((rasr & BSP_MPU_RASR_ENABLE_MASK) != 0U) &&
        ((rbar & BSP_MPU_RBAR_ADDR_MASK) == (MEM_SDRAM_WT_BASE & BSP_MPU_RBAR_ADDR_MASK)) &&
        (size_encoding == BSP_MPU_LVGL_WT_SIZE_ENCODING) &&
        (ap_encoding == BSP_MPU_FULL_ACCESS_ENCODING) &&
        (tex_encoding == 0U) &&
        ((rasr & BSP_MPU_RASR_XN_MASK) != 0U) &&
        ((rasr & BSP_MPU_RASR_C_MASK) != 0U) &&
        ((rasr & BSP_MPU_RASR_B_MASK) == 0U) &&
        ((rasr & BSP_MPU_RASR_S_MASK) == 0U) &&
        ((rasr & BSP_MPU_RASR_SRD_MASK) == 0U));
}

/**
 * @brief 按本工程 MPU 合同判断完整区间是否属于 NC 内存。
 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 * @note 这是工程静态内存策略判断，不是读取 MPU 硬件寄存器逐地址解码。
 */
uint8_t BSP_Memory_IsNonCacheable(const void *address, size_t length)
{
    /* 局部变量：`a`：待检查地址的整数形式；用于判断其是否落在顶部 4 MiB DMA shared 非缓存 SDRAM 区。 */
    uintptr_t a = (uintptr_t)address;
    return (uint8_t)(
        range_inside(a, length, MEM_ITCM_BASE, MEM_ITCM_SIZE) ||
        range_inside(a, length, MEM_DTCM_BASE, MEM_DTCM_SIZE) ||
        range_inside(a, length, MEM_SDRAM_NOCACHE_BASE, MEM_SDRAM_NOCACHE_SIZE) ||
        range_inside(a, length, MEM_SRAM4_BASE, MEM_SRAM4_SIZE));
}

/**
 * @brief 检查起始地址与长度是否都严格落在 Cortex-M7 32 字节 D-缓存行边界。
 * @details 可缓存 DMA RX 的失效操作不能随意向外覆盖相邻缓存行，否则可能丢掉邻接对象尚未写回的脏数据；
 * 因此 RX 辅助函数把“完整缓存行独占”作为安全条件，而不是只看地址是否按 4/8 字节对齐。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 */
uint8_t BSP_Memory_IsCacheLineAligned(const void *address, size_t length)
{
    /* 局部变量：`a`：待检查地址的整数形式；通过低 5 位判断是否按 Cortex-M7 32 字节 D-缓存行对齐。 */
    uintptr_t a = (uintptr_t)address;

    if (address == NULL || length == 0U) return 0U;
    return (((a & (MEM_CACHE_LINE_SIZE - 1UL)) == 0UL) &&
            (((uintptr_t)length & (MEM_CACHE_LINE_SIZE - 1UL)) == 0UL)) ? 1U : 0U;
}

/**
 * @brief 把任意可缓存地址区间向外扩展到完整 32 字节缓存行，返回 [起始, 结束) 半开区间。
 * @details 写回操作允许向外扩展，因为写回只把脏数据同步到 RAM；DMA 接收后的失效操作则不能随意扩展，
 * 所以调用 BSP_Memory_InvalidateDmaRx() 前还会额外要求原始范围本身按完整缓存行对齐。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 * @param start_out 输出向下对齐到 32-字节缓存行的起始地址。
 * @param end_out 输出向上对齐到 32-字节缓存行的尾后地址。
 */
static uint8_t cache_range(const void *address, size_t length,
                           uintptr_t *start_out, uintptr_t *end_out)
{
    /* 局部变量：`start`：向下对齐到 32 字节 D-缓存行后的维护区间首地址。 */
    uintptr_t start;
    /* 局部变量：`end`：向上对齐到 32 字节 D-缓存行后的维护区间尾后地址。 */
    uintptr_t end;

    if (address == NULL || length == 0U) return 0U;
    if ((uintptr_t)length > (UINTPTR_MAX - (uintptr_t)address)) return 0U;
    start = (uintptr_t)address & ~(uintptr_t)(MEM_CACHE_LINE_SIZE - 1UL);
    end = (uintptr_t)address + (uintptr_t)length;
    if (end > (UINTPTR_MAX - (MEM_CACHE_LINE_SIZE - 1UL))) return 0U;
    end = (end + MEM_CACHE_LINE_SIZE - 1UL) & ~(uintptr_t)(MEM_CACHE_LINE_SIZE - 1UL);
    if ((end - start) > (uintptr_t)INT32_MAX) return 0U;
    *start_out = start;
    *end_out = end;
    return 1U;
}

/**
 * @brief CPU->DMA 方向的缓存一致性交接。
 * @details 可缓存缓冲区先写回D-缓存，使 DMA 从物理 RAM 读到 CPU 最新数据；NC
 * 缓冲区不需要写回，只用 DSB 保证之前写操作在 DMA 启动前完成。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 */
void BSP_Memory_PrepareDmaTx(const void *address, size_t length)
{
    /* 局部变量：`start`：向下对齐到 32 字节 D-缓存行后的维护区间首地址。 */
    uintptr_t start;
    /* 局部变量：`end`：向上对齐到 32 字节 D-缓存行后的维护区间尾后地址。 */
    uintptr_t end;

    if (address == NULL || length == 0U) return;
    if (!BSP_Memory_IsDCacheEnabled() ||
        BSP_Memory_IsNonCacheable(address, length) ||
        BSP_Memory_IsWriteThroughSdram(address, length)) {
        /* NC 无缓存副本；WT 的 CPU 写入已同步到 RAM。二者都只需要保证启动 DMA 前的写入顺序。 */
        __DSB();
        return;
    }
    if (!cache_range(address, length, &start, &end)) return;
    SCB_CleanDCache_by_Addr((uint32_t *)start, (int32_t)(end - start));
    __DSB();
}

/**
 * @brief DMA->CPU 方向的缓存一致性交接。
 * @details DMA 已经把新数据写到物理 RAM。若 CPU 对同地址仍缓存旧行，需要
 * 失效。为了不误丢同一缓存行上别的脏 CPU 数据，可缓存 RX 强制要求
 * 缓冲区地址和长度都是 32-字节整数边界；NC 缓冲区直接成功返回。

 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 */
uint8_t BSP_Memory_InvalidateDmaRx(void *address, size_t length)
{
    /* 局部变量：`start`：向下对齐到 32 字节 D-缓存行后的维护区间首地址。 */
    uintptr_t start;
    /* 局部变量：`end`：向上对齐到 32 字节 D-缓存行后的维护区间尾后地址。 */
    uintptr_t end;

    if (address == NULL || length == 0U) return 0U;
    if (!BSP_Memory_IsDCacheEnabled() || BSP_Memory_IsNonCacheable(address, length)) {
        __DSB();
        return 1U;
    }

    /* 绝不能把任意可缓存 DMA-RX 区间简单向外扩展到整条缓存行后直接失效；
     * 如果首尾缓存行还包含其它 CPU 已修改但未写回的数据，这样会把无关脏数据一起丢掉。
     * 因此调用者必须提供缓存-行独占/对齐的接收缓冲，或者直接使用不可缓存 DMA 内存池。 */
    if (!BSP_Memory_IsCacheLineAligned(address, length)) return 0U;
    if (!cache_range(address, length, &start, &end)) return 0U;
    SCB_InvalidateDCache_by_Addr((uint32_t *)start, (int32_t)(end - start));
    __DSB();
    __ISB();
    return 1U;
}

/**
 * @brief 双向同步：先写回 CPU 脏行，再使其失效。
 * @param address 内存/外设区间起始地址；调用前后都必须满足目标总线、对齐和区域可达性合同。
 * @param length 从 `address` 起连续覆盖的字节数；0 仅用于纯地址范围查询，DMA/缓存交接接口会拒绝 0。
 * @note 代价比单独写回/失效大，只有明确需要时才使用。
 */
void BSP_Memory_CleanInvalidate(void *address, size_t length)
{
    /* 局部变量：`start`：向下对齐到 32 字节 D-缓存行后的维护区间首地址。 */
    uintptr_t start;
    /* 局部变量：`end`：向上对齐到 32 字节 D-缓存行后的维护区间尾后地址。 */
    uintptr_t end;

    if (address == NULL || length == 0U) return;
    if (!BSP_Memory_IsDCacheEnabled() || BSP_Memory_IsNonCacheable(address, length)) {
        __DSB();
        return;
    }
    if (!cache_range(address, length, &start, &end)) return;
    SCB_CleanInvalidateDCache_by_Addr((uint32_t *)start, (int32_t)(end - start));
    __DSB();
    __ISB();
}

/** 读取 SCB->CCR.IC，返回当前 I-缓存开关状态。 */
uint8_t BSP_Memory_IsICacheEnabled(void)
{
    return ((SCB->CCR & SCB_CCR_IC_Msk) != 0U) ? 1U : 0U;
}

/** 读取 SCB->CCR.DC，返回当前 D-缓存开关状态。 */
uint8_t BSP_Memory_IsDCacheEnabled(void)
{
    return ((SCB->CCR & SCB_CCR_DC_Msk) != 0U) ? 1U : 0U;
}

/** 读取 MPU->CTRL.ENABLE，供状态页面/诊断确认 MPU 已启用。 */
uint8_t BSP_Memory_IsMpuEnabled(void)
{
    return ((MPU->CTRL & MPU_CTRL_ENABLE_Msk) != 0U) ? 1U : 0U;
}

/**
 * @brief 把一个地址映射为可读的工程内存区域名称。
 * @details 只用于诊断字符串，不参与权限/安全判断。
 * @param address 待分类/检查的内存地址。
 */
const char *BSP_Memory_RegionName(const void *address)
{
    /* 局部变量：`a`：待分类地址的整数形式；依次与片内 RAM 和三段 SDRAM 合同区间比较以返回诊断名称。 */
    uintptr_t a = (uintptr_t)address;

    if (range_inside(a, 1U, MEM_ITCM_BASE, MEM_ITCM_SIZE)) return "ITCM";
    if (range_inside(a, 1U, MEM_DTCM_BASE, MEM_DTCM_SIZE)) return "DTCM";
    if (range_inside(a, 1U, MEM_AXISRAM_BASE, MEM_AXISRAM_SIZE)) return "AXI SRAM";
    if (range_inside(a, 1U, MEM_SRAM1_BASE, MEM_SRAM1_SIZE)) return "SRAM1";
    if (range_inside(a, 1U, MEM_SRAM2_BASE, MEM_SRAM2_SIZE)) return "SRAM2";
    if (range_inside(a, 1U, MEM_SRAM3_BASE, MEM_SRAM3_SIZE)) return "SRAM3";
    if (range_inside(a, 1U, MEM_SRAM4_BASE, MEM_SRAM4_SIZE)) return "SRAM4 / BDMA NC";
    if (range_inside(a, 1U, MEM_SDRAM_WT_BASE, MEM_SDRAM_WT_SIZE)) return "SDRAM LVGL/DMA2D WT 8MiB";
    if (range_inside(a, 1U, MEM_SDRAM_CACHED_BASE, MEM_SDRAM_CACHED_SIZE)) return "SDRAM runtime WB cached 20MiB";
    if (range_inside(a, 1U, MEM_SDRAM_NOCACHE_BASE, MEM_SDRAM_NOCACHE_SIZE)) return "SDRAM DMA/runtime NC 4MiB";
    if (range_inside(a, 1U, MEM_FLASH_BASE, MEM_FLASH_SIZE)) return "Flash";
    return "unknown";
}

/**
 * @brief 执行 W9825G6KH 上电初始化命令序列并写刷新数量。
 * @details
 * HAL_SDRAM_Init() 已经配置 FMC controller 时序，但 SDRAM 芯片还没有进入正常工作
 * 状态。本函数按照 SDR SDRAM 通用流程：
 *   时钟使能 -> 等待 1 ms -> 全部预充电 -> 8 次自动刷新 -> 装载模式寄存器
 *   (BL2/Sequential/CAS3/单路写 Burst) -> ProgramRefreshRate(1074)。
 * 每一步 HAL 返回错误时立即终止，不继续在未知状态下访问 SDRAM。

 * @param hsdram HAL SDRAM句柄；必须指向CubeMX已经初始化FMC时序结构的正式SDRAM实例。
 */
HAL_StatusTypeDef BSP_SDRAM_Initialize(SDRAM_HandleTypeDef *hsdram)
{
    /* 局部变量：`command`：发送给 FMC SDRAM 控制器的命令结构；依次复用并改写为时钟使能、预充电、自动刷新和装载模式命令。 */
    FMC_SDRAM_CommandTypeDef command = {0};

    if (hsdram == NULL) return HAL_ERROR;
    command.CommandTarget = FMC_SDRAM_CMD_TARGET_BANK1;
    command.AutoRefreshNumber = 1U;

    command.CommandMode = FMC_SDRAM_CMD_CLK_ENABLE;
    if (HAL_SDRAM_SendCommand(hsdram, &command, 0xFFFFU) != HAL_OK) return HAL_ERROR;
    HAL_Delay(1U);

    command.CommandMode = FMC_SDRAM_CMD_PALL;
    if (HAL_SDRAM_SendCommand(hsdram, &command, 0xFFFFU) != HAL_OK) return HAL_ERROR;

    command.CommandMode = FMC_SDRAM_CMD_AUTOREFRESH_MODE;
    command.AutoRefreshNumber = 8U;
    if (HAL_SDRAM_SendCommand(hsdram, &command, 0xFFFFU) != HAL_OK) return HAL_ERROR;

    command.CommandMode = FMC_SDRAM_CMD_LOAD_MODE;
    command.AutoRefreshNumber = 1U;
    command.ModeRegisterDefinition = SDRAM_MODE_BURST_LENGTH_2 |
                                     SDRAM_MODE_BURST_SEQUENTIAL |
                                     SDRAM_MODE_CAS_LATENCY_3 |
                                     SDRAM_MODE_STANDARD |
                                     SDRAM_MODE_WRITE_BURST_SINGLE;
    if (HAL_SDRAM_SendCommand(hsdram, &command, 0xFFFFU) != HAL_OK) return HAL_ERROR;
    if (HAL_SDRAM_ProgramRefreshRate(hsdram, BSP_SDRAM_REFRESH_COUNT) != HAL_OK) return HAL_ERROR;
    __DSB();
    return HAL_OK;
}
