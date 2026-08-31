#ifndef BSP_MEMORY_H
#define BSP_MEMORY_H

#include "stm32h7xx_hal.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bsp_memory.h
 * @brief STM32H743 内存分区、DMA 可达性、D-缓存一致性以及 SDRAM 初始化公共接口。
 *
 * @details
 * 这是本工程最重要的“内存使用合同”之一。以后新增帧缓冲、DSP 大数组、
 * DMA 缓冲、BDMA 缓冲时，优先使用本文件提供的段宏，不要在业务代码里
 * 手写 0xCxxxxxxx/0x3xxxxxxx 物理地址。
 *
 * ---------------------------------------------------------------------------
 * 1. 配置源与同步关系
 * ---------------------------------------------------------------------------
 * MPU 的硬件配置源是 STM32H743XIH_fixed.ioc。CubeMX 重新生成代码后会在
 * Core/Src/main.c 中生成对应 MPU_Config()；Keil 分散加载文件文件负责告诉链接器
 * “变量可以放到哪里”。三者必须同时一致：
 *
 *     .ioc 中的 MPU 配置  ──由 CubeMX 生成──>  main.c 中的 MPU_Config
 *          │                         │
 *          └──────────────┬──────────┘
 *                         ↓
 *              STM32H743XIH6_FK743.sct
 *                         ↓
 *              本文件段属性宏
 *
 * 该对应关系由 `.ioc`、本头文件与分散加载文件共同定义，修改时应在 CubeMX/Keil 中同步复核。
 *
 * ---------------------------------------------------------------------------
 * 2. 当前 32 MiB SDRAM 运行时布局
 * ---------------------------------------------------------------------------
 * 物理 SDRAM：0xC0000000 ~ 0xC1FFFFFF，共 32 MiB。阶段-2 为 LVGL 原生
 * DMA2D 局部绘制增加一个专用写直达(WT) 区，其余容量仍保持原有
 * 写回(WB) 与 Non-缓存(NC) 策略：
 *
 *   0xC0000000 ┌───────────────────────────────────────────────┐
 *              │ 8 MiB LVGL DMA2D 写直达 SDRAM         │
 *              │ 0xC0000000 ~ 0xC07FFFFF                     │
 *              │ MPU: 普通 / Cacheable WT / 非共享 / XN     │
 *              │ 段名：.bss.sdram_wt                          │
 *              │ 用途: LVGL 完整绘制缓冲区、内建堆、 │
 *              │       4 MiB extra 堆 / 动态图层缓冲区   │
 *   0xC0800000 ├───────────────────────────────────────────────┤
 *              │ 20 MiB 普通写回可缓存 SDRAM          │
 *              │ 0xC0800000 ~ 0xC1BFFFFF                     │
 *              │ MPU: 普通 / WB 缓存 / bufferable / 非共享 │
 *              │ 段名：.bss.sdram                             │
 *              │ 用途: LCD 帧缓冲、DSP/算法容量型大数组  │
 *   0xC1C00000 ├───────────────────────────────────────────────┤
 *              │ 4 MiB Non-缓存 DMA 共享 SDRAM               │
 *              │ 0xC1C00000 ~ 0xC1FFFFFF                     │
 *              │ MPU: 普通 / NC / 不可缓冲 / 可共享│
 *              │ 段名：.bss.sdram_nc                          │
 *              │ 用途: 摄像头/UART 等长期 DMA 共享缓冲        │
 *   0xC2000000 └───────────────────────────────────────────────┘
 *
 * WT 区不是为了“占更多 SRAM”，仍然完全位于外部 SDRAM。它的目的仅是解决 Cortex-M7
 * 写回脏缓存行与 LVGL 原生 DMA2D 局部写入后的缓存失效之间的
 * 所有权冲突：CPU 对 WT 区的写入会同步到主存，因此 DMA2D 写后失效不会把邻近的
 * CPU 脏像素静默丢弃。DMA2D 写 -> CPU 读仍需要失效，LVGL 9.5 绘制单元会执行。
 *
 * ---------------------------------------------------------------------------
 * 3. 为什么 SDRAM 段是 UNINIT
 * ---------------------------------------------------------------------------
 * Arm C 运行期 (__main) 在 main() 之前就会初始化普通 .数据/.bss，但 FMC 是进入
 * main() 以后才通过 MX_FMC_Init() 初始化。如果让 C 运行期在 FMC 尚未工作时
 * 清零外部 SDRAM，会直接产生总线异常。因此分散加载文件中 .bss.sdram 和
 * .bss.sdram_nc 使用 UNINIT：
 *
 * - 链接器仍会分配固定地址；
 * - C 运行期不会在 main() 前清零；
 * - 变量不能依赖 C 的“静态变量自动为 0”语义；
 * - 需要确定初值时，必须在 MX_FMC_Init() 之后显式 memset/赋值。
 *
 * @par 正确示例：普通大数组放可缓存 SDRAM
 * @code
 * static float g_fft_workspace[256 * 1024] MEM_SDRAM_CACHED;
 *
 * void Algorithm_Init(void)
 * {
 *     // 必须在 MX_FMC_Init() 之后调用。
 *     memset(g_fft_workspace, 0, sizeof(g_fft_workspace));
 * }
 * @endcode
 *
 * @par 正确示例：DMA1/2 或 MDMA 共享缓冲放 NC SDRAM
 * @code
 * static uint8_t g_adc_dma[8192] MEM_DMA12_BUFFER;
 * static uint8_t g_mdma_stage[64 * 1024] MEM_MDMA_BUFFER;
 *
 * // 因为这两个段位于 MPU 不可缓存区，DMA 与 CPU 之间通常无需
 * // Clean/失效；仍需按驱动协议使用 DMB/DSB 保证访问顺序。
 * @endcode
 *
 * @par 正确示例：BDMA 使用 SRAM4
 * @code
 * static uint16_t g_adc3_dma[2048] MEM_BDMA_BUFFER;
 * // STM32H743 的 BDMA 无法直接访问 FMC SDRAM，不能把 BDMA缓冲区放到
 * // MEM_SDRAM_DMA。若需要把大量数据最终搬到 SDRAM，可采用：
 * // 外设 -> BDMA -> SRAM4 -> MDMA -> SDRAM。
 * @endcode
 *
 * @warning
 * DMA1/2 不能访问 ITCM/DTCM；BDMA 不能访问 FMC SDRAM。MPU 只决定 CPU 看到的
 * 缓存/访问属性，不会改变 DMA 主设备的总线可达性。
 */

/**
 * @section memory_quick_start 新增一个缓冲区时怎么选内存：先按这个决策树
 *
 * 1. **只给 CPU 用，而且是容量型大数组/图像/历史数据**：当前优先 `MEM_SDRAM_CACHED`(WB)。
 *    - 这是容量默认策略，不覆盖硬实时 DSP；有明确截止时刻的热点小工作集应先比较 DTCM/AXI SRAM。
 *    - 容量大，CPU 可利用 D-缓存；
 *    - 段是 UNINIT，FMC 初始化后自行初始化内容；
 *    - 如果以后又让 DMA 访问它，必须增加明确的缓存一致性交接。
 *
 * 2. **LVGL 会被原生 DMA2D 局部写入的绘制/图层/内存分配器内存**：使用 `MEM_SDRAM_WT`。
 *    - 仅服务 LVGL 图形渲染内存，不作为普通业务“大缓存默认区”；
 *    - WT 避免 CPU 留下脏行，允许 LVGL DMA2D 写后安全失效局部区域；
 *    - 它依然是外部 SDRAM，不占 AXI SRAM/DTCM/SRAM1~4。
 *
 * 3. **DMA1/DMA2/MDMA 与 CPU 长期共享的大缓冲区**：优先 `MEM_SDRAM_DMA`。
 *    - 位于顶部 4 MiB 不可缓存 SDRAM；
 *    - CPU/DMA 直接看到同一份 RAM，不需要每次写回/失效；
 *    - 仍要遵守“谁正在写/谁正在读”的所有权与 DMB/DSB 顺序。
 *
 * 4. **BDMA 外设缓冲区**：使用 `MEM_BDMA_BUFFER`，即 SRAM4。
 *    - 不要把 BDMA 缓冲区放 FMC SDRAM；BDMA 没有那条总线访问路径；
 *    - 大数据可采用 `外设 -> BDMA -> SRAM4 -> MDMA -> SDRAM`。
 *
 * 5. **CPU 极低延迟的小型工作集/状态**：可以 `MEM_DTCM`。
 *    - DMA1/2 不可达；不要后来直接把同一个 DTCM 对象交给 DMA1/2。
 *
 * 6. **CPU + DMA 都想用内部高速 RAM**：可以考虑 `MEM_AXISRAM` 或 D2 SRAM。
 *    - “DMA 可达”不等于“自动缓存 coherent”；是否需要写回/失效要看该地址的 MPU 属性。
 *
 * @par DMA TX 最小模板：CPU 写 -> DMA 读
 * @code
 * static uint8_t tx_buf[1024] MEM_SDRAM_CACHED;
 * fill(tx_buf);
 * if (BSP_Memory_DMA12CanAccess(tx_buf, sizeof(tx_buf))) {
 *     BSP_Memory_PrepareDmaTx(tx_buf, sizeof(tx_buf));
 *     HAL_SPI_Transmit_DMA(&hspi5, tx_buf, sizeof(tx_buf));
 * }
 * @endcode
 *
 * @par DMA RX 最推荐模板：直接使用 NC DMA 工作缓冲池
 * @code
 * static uint8_t rx_buf[2048] MEM_SDRAM_DMA;
 * // DMA 写 rx_buf；完成后 CPU 可直接读，不需要 D-缓存失效。
 * @endcode
 *
 * @par 可缓存 DMA RX 模板：只有缓存-行独占时才允许
 * @code
 * static uint8_t rx_cached[1024] MEM_SDRAM_CACHED; // 宏已保证起点 32B 对齐
 * // 长度也必须是32B整数倍，并确保首尾缓存行没有别的对象共享。
 *
 * // 交给 DMA 写之前先清理+失效：避免该缓冲区旧的脏缓存行在 DMA 期间/之后
 * // 被 CPU逐出写回 RAM，从而覆盖 DMA 刚收到的新数据。
 * BSP_Memory_CleanInvalidate(rx_cached, sizeof(rx_cached));
 * HAL_UART_Receive_DMA(&huartX, rx_cached, sizeof(rx_cached));
 *
 * // DMA真正完成后，再失效一次，让 CPU 后续读取必须从 DMA 已更新的 RAM 重新取数据。
 * if (!BSP_Memory_InvalidateDmaRx(rx_cached, sizeof(rx_cached))) {
 *     // 说明这个可缓存 RX 范围不满足安全失效条件，不能直接使用。
 * }
 * @endcode
 *
 * @warning `BSP_Memory_*CanAccess()` 只回答“这个 DMA 主设备总线能否到达”；它不自动保证
 *          缓存一致性、对齐、外设 DMA 数据宽度、所有权或生命周期正确。
 */

/**
 * @section memory_three_maps 三张“地图”必须同时成立
 * 判断一个对象能否安全使用时，要同时检查三件不同的事：
 * 1. **链接映射**：段是否真的把对象放进预期地址区；
 * 2. **MPU/缓存映射**：CPU 对该区是可缓存、不可缓存还是设备内存；
 * 3. **总线主设备可达性**：DMA1/2、MDMA、BDMA 是否有物理总线路径到该地址。
 *
 * 任何一张地图正确都不能推出另外两张也正确。例如 `.bss.sdram_nc` 能保证链接器地址落在 NC SDRAM，
 * 但前提仍是 CubeMX 生成的 MPU 区域与分散加载文件边界一致；而 BDMA 即使面对 NC 地址也依旧不能访问 FMC。
 * 新增内存区时必须同步修改 `.ioc`、分散加载文件、本头文件常量/段宏以及使用该内存区的 Keil 工程配置，缺一不可。
 */

/* ========================================================================== */
/*                         物理内存基址与容量                                  */
/* ========================================================================== */
#define MEM_FLASH_BASE               0x08000000UL   /**< Internal Flash 基址。 */
#define MEM_FLASH_SIZE               0x00200000UL   /**< 2 MiB 内部 Flash。 */
#define MEM_ITCM_BASE                0x00000000UL   /**< 64 KiB ITCM，CPU 紧耦合指令/数据接口。 */
#define MEM_ITCM_SIZE                0x00010000UL
#define MEM_DTCM_BASE                0x20000000UL   /**< 128 KiB DTCM，CPU 低延迟，DMA1/2 不可达。 */
#define MEM_DTCM_SIZE                0x00020000UL
#define MEM_AXISRAM_BASE             0x24000000UL   /**< 512 KiB AXI SRAM，适合低延迟 CPU/DMA 数据。 */
#define MEM_AXISRAM_SIZE             0x00080000UL
#define MEM_SRAM1_BASE               0x30000000UL   /**< D2 域 SRAM1，128 KiB。 */
#define MEM_SRAM1_SIZE               0x00020000UL
#define MEM_SRAM2_BASE               0x30020000UL   /**< D2 域 SRAM2，128 KiB。 */
#define MEM_SRAM2_SIZE               0x00020000UL
#define MEM_SRAM3_BASE               0x30040000UL   /**< D2 域 SRAM3，32 KiB。 */
#define MEM_SRAM3_SIZE               0x00008000UL
#define MEM_SRAM123_BASE             MEM_SRAM1_BASE
#define MEM_SRAM123_SIZE             (MEM_SRAM1_SIZE + MEM_SRAM2_SIZE + MEM_SRAM3_SIZE)
#define MEM_SRAM4_BASE               0x38000000UL   /**< D3 SRAM4，64 KiB；本工程专门为 BDMA 设为 NC。 */
#define MEM_SRAM4_SIZE               0x00010000UL

#define MEM_SDRAM_BASE               0xC0000000UL   /**< W9825G6KH 32 MiB FMC SDRAM 基址。 */
#define MEM_SDRAM_SIZE               0x02000000UL
#define MEM_SDRAM_WT_BASE            MEM_SDRAM_BASE /**< 低 8 MiB：LVGL/DMA2D 写直达区。 */
#define MEM_SDRAM_WT_SIZE            0x00800000UL
#define MEM_SDRAM_CACHED_BASE        0xC0800000UL   /**< 中间 20 MiB：普通写回可缓存区。 */
#define MEM_SDRAM_CACHED_SIZE        0x01400000UL
#define MEM_SDRAM_NOCACHE_BASE       0xC1C00000UL   /**< 顶部 4 MiB：DMA 共享 NC 工作缓冲池。 */
#define MEM_SDRAM_NOCACHE_SIZE       0x00400000UL

/** Cortex-M7 D-缓存行固定为 32 字节。所有缓存维护均按此粒度进行。 */
#define MEM_CACHE_LINE_SIZE          32UL

/* ========================================================================== */
/*                             链接器段宏                               */
/* ========================================================================== */
/**
 * @brief 将 LVGL 原生 DMA2D 可能写入的绘制/图层/堆内存放到 8 MiB WT SDRAM。
 * @details 此区是 Cortex-M7 Cacheable 写直达、不可共享。CPU 写不会留下需要
 *          写回的脏缓存行；DMA2D 写完后仍需失效才让 CPU 丢弃旧副本。
 *          该宏不是普通业务大数组的默认选择，只用于已经审计过的 LVGL/DMA2D 共享内存。
 */
#define MEM_SDRAM_WT                 __attribute__((section(".bss.sdram_wt"), aligned(MEM_CACHE_LINE_SIZE)))

/**
 * @brief 将大型普通运行数据放到 20 MiB 写回可缓存 SDRAM。
 * @note  段在分散加载文件中为 UNINIT；不要写带非零 C 初始化器的对象。
 * @par 示例
 * @code
 * static uint16_t image_buffer[800 * 480] MEM_SDRAM_CACHED;
 * @endcode
 */
#define MEM_SDRAM_CACHED             __attribute__((section(".bss.sdram"), aligned(MEM_CACHE_LINE_SIZE)))

/**
 * @brief 将 DMA 共享数据放到顶部 4 MiB 不可缓存 SDRAM。
 * @details CPU 与 DMA1/2/MDMA 直接看到同一份物理数据，避免频繁写回/失效。
 * @par 示例
 * @code
 * static uint8_t uart_rx_dma[2048] MEM_SDRAM_NOCACHE;
 * @endcode
 */
#define MEM_SDRAM_NOCACHE            __attribute__((section(".bss.sdram_nc"), aligned(MEM_CACHE_LINE_SIZE)))

/** 推荐语义别名：DMA1/2/MDMA 共享 SDRAM 缓冲。 */
#define MEM_SDRAM_DMA                MEM_SDRAM_NOCACHE

/*
 * LVGL 业务开发的意图型别名。后续页面/资源代码优先使用这些名字表达“为什么放这里”，
 * 不需要重复理解 MPU 的 WT/WB/NC 细节；底层映射仍只有本文件这一份事实源。
 * - LVGL_MEM_DRAW: 可能被 CPU + 原生 DMA2D 混合写入的绘制/图层静态内存；
 * - LVGL_MEM_ASSET: 图集/图像/table 等构建后主要只读的容量型资源；
 * - LVGL_MEM_CAPACITY: CPU 管理的可变大状态/命令表等普通容量型资源；
 * - LVGL_MEM_DMA_SHARED: DMA1/2 与 CPU 长期共享、希望避免反复缓存 maintenance 的缓冲。
 */
#define LVGL_MEM_DRAW                MEM_SDRAM_WT
#define LVGL_MEM_ASSET               MEM_SDRAM_CACHED
#define LVGL_MEM_CAPACITY            MEM_SDRAM_CACHED
#define LVGL_MEM_DMA_SHARED          MEM_SDRAM_DMA
#define MEM_DMA12_BUFFER             MEM_SDRAM_NOCACHE
#define MEM_MDMA_BUFFER              MEM_SDRAM_NOCACHE

/** 显式放 DTCM。适合 CPU 高频小状态/工作数据；DMA1/2 不可达。 */
#define MEM_DTCM                     __attribute__((section(".dtcm")))
/** 显式放 ITCM 执行的热点代码。分散加载文件会把该段从 Flash 搬入 ITCM。 */
#define MEM_ITCM_CODE                __attribute__((section(".itcm_text")))
/** 显式放 AXI SRAM，自动 32-字节对齐。 */
#define MEM_AXISRAM                  __attribute__((section(".axisram"), aligned(MEM_CACHE_LINE_SIZE)))
/** D2 SRAM1/2/3。主 Keil Target 定义 `DATA_IN_D2_SRAM`，由 CubeMX 标准 SystemInit() 在 C 运行期前开启 D2 SRAM 时钟。 */
#define MEM_SRAM1                    __attribute__((section(".sram1"), aligned(MEM_CACHE_LINE_SIZE)))
#define MEM_SRAM2                    __attribute__((section(".sram2"), aligned(MEM_CACHE_LINE_SIZE)))
#define MEM_SRAM3                    __attribute__((section(".sram3"), aligned(MEM_CACHE_LINE_SIZE)))
/** SRAM4 当前 MPU 为不可缓存；可直接作为 BDMA 缓冲区。 */
#define MEM_SRAM4                    __attribute__((section(".sram4"), aligned(MEM_CACHE_LINE_SIZE)))
#define MEM_BDMA_BUFFER              MEM_SRAM4

/* 编译期检查：地址与长度如果被误改，尽量在编译阶段立即失败，而不是运行后才发现越界。 */
#define MEM_STATIC_ASSERT(cond, name) typedef char memory_static_assert_##name[(cond) ? 1 : -1]
MEM_STATIC_ASSERT((MEM_CACHE_LINE_SIZE & (MEM_CACHE_LINE_SIZE - 1UL)) == 0UL, cache_line_power_of_two);
MEM_STATIC_ASSERT((MEM_SRAM1_BASE + MEM_SRAM1_SIZE) == MEM_SRAM2_BASE, sram1_sram2_contiguous);
MEM_STATIC_ASSERT((MEM_SRAM2_BASE + MEM_SRAM2_SIZE) == MEM_SRAM3_BASE, sram2_sram3_contiguous);
MEM_STATIC_ASSERT(MEM_SDRAM_WT_BASE == MEM_SDRAM_BASE, sdram_wt_starts_at_base);
MEM_STATIC_ASSERT((MEM_SDRAM_WT_BASE + MEM_SDRAM_WT_SIZE) == MEM_SDRAM_CACHED_BASE, sdram_wt_cached_contiguous);
MEM_STATIC_ASSERT((MEM_SDRAM_CACHED_BASE + MEM_SDRAM_CACHED_SIZE) == MEM_SDRAM_NOCACHE_BASE, sdram_cached_nc_contiguous);
MEM_STATIC_ASSERT((MEM_SDRAM_WT_SIZE + MEM_SDRAM_CACHED_SIZE + MEM_SDRAM_NOCACHE_SIZE) == MEM_SDRAM_SIZE, sdram_partition_complete);
MEM_STATIC_ASSERT((MEM_SDRAM_WT_BASE & (MEM_SDRAM_WT_SIZE - 1UL)) == 0UL, sdram_wt_mpu_alignment);
MEM_STATIC_ASSERT((MEM_SDRAM_NOCACHE_BASE & (MEM_SDRAM_NOCACHE_SIZE - 1UL)) == 0UL, sdram_nc_mpu_alignment);
MEM_STATIC_ASSERT((MEM_SRAM4_BASE & (MEM_SRAM4_SIZE - 1UL)) == 0UL, sram4_mpu_alignment);
MEM_STATIC_ASSERT((MEM_SDRAM_BASE & (MEM_SDRAM_SIZE - 1UL)) == 0UL, sdram_full_mpu_alignment);

/*
 * ---------------------------------------------------------------------------
 * 常见选择表
 * ---------------------------------------------------------------------------
 * LVGL DMA2D 绘制/图层/堆       -> MEM_SDRAM_WT
 * CPU 大数组/图像/DSP历史数据      -> MEM_SDRAM_CACHED (WB)
 * DMA1/2 <-> CPU 大共享缓冲        -> MEM_DMA12_BUFFER
 * MDMA <-> CPU 大共享缓冲          -> MEM_MDMA_BUFFER
 * BDMA 外设缓冲                    -> MEM_BDMA_BUFFER(SRAM4)
 * CPU 极低延迟小工作区             -> MEM_DTCM
 * CPU/DMA 都可访问的内部高速区      -> MEM_AXISRAM（若可缓存则必须遵守所有权交接）
 *
 * 不推荐在业务层比较裸地址来判断区域；应使用本文件宏和 BSP_Memory_*可访问()，这样以后
 * 内存布局调整时只需改内存 BSP/分散加载文件/.ioc 合同，不用全工程追魔法地址。
 */

/* ========================================================================== */
/*                      DMA 可达性与缓存一致性接口                          */
/* ========================================================================== */
/**
 * @brief 判断 DMA1/DMA2 是否能从总线拓扑上访问整个 `[address,address+length)` 区间。
 * @param address 区间起点。
 * @param length 字节数；0 时实现按“仅查询起始地址所在区域”处理。
 * @return 1=完整区间位于 DMA1/2 可达白名单；0=越界、跨不可达区域或地址溢出。
 *
 * @details 当前白名单包括 Flash、AXI SRAM、D2 SRAM1/2/3、SRAM4 和 FMC SDRAM；不包括
 * ITCM/DTCM。这个函数只检查总线可达性，不检查缓存、DMA 对齐或外设配置。
 */

uint8_t BSP_Memory_DMA12CanAccess(const void *address, size_t length);

/**
 * @brief 判断 DMA2D/Chrom-ART 是否能从本工程允许的总线区域访问完整地址区间。
 * @param address 区间起点。
 * @param length 字节数。
 * @return 1=完整区间位于当前 DMA2D 白名单；0=越界、溢出或区域不允许。
 *
 * @details 图形链允许 DMA2D 在 Flash、AXI SRAM、D2 SRAM1/2/3 与 FMC SDRAM
 *          之间搬运/转换图像。ITCM/DTCM 与 SRAM4 不进入该白名单；即使未来硬件拓扑或应用需求
 *          发生变化，也应先更新工程级总线/缓存所有权合同，再扩大范围。
 * @note 该函数只检查“总线可达性白名单”；可缓存 SDRAM 上的 CPU<->DMA2D 所有权切换仍必须
 *       配合 BSP_Memory_PrepareDmaTx()/CleanInvalidate()/InvalidateDmaRx()。
 */
uint8_t BSP_Memory_DMA2DCanAccess(const void *address, size_t length);

/**
 * @brief 判断 MDMA 是否能从总线拓扑上访问整个指定区间。
 * @param address 起点。
 * @param length 字节数。
 * @return 1=可达；0=不在本工程允许的内存白名单或区间越界。
 * @details 相比 DMA1/2，当前 MDMA 白名单额外包含 ITCM/DTCM，且可以访问 FMC SDRAM；
 *          仍然不代表两个端点的数据宽度、缓存一致性交接、触发配置一定正确。
 */

uint8_t BSP_Memory_MDMACanAccess(const void *address, size_t length);

/**
 * @brief 判断指定区间是否适合作为本工程的 BDMA 直接访问缓冲。
 * @param address 起点。
 * @param length 字节数。
 * @return 1=整个区间位于 SRAM4；0=其他区域。
 * @details 为避免误用，本工程把 BDMA 可达策略收窄为 SRAM4。FMC SDRAM 不应直接交给 BDMA；
 *          需要大容量外存时使用“BDMA<->SRAM4，再由MDMA<->SDRAM”的两级搬运。
 */

uint8_t BSP_Memory_BDMACanAccess(const void *address, size_t length);

/**
 * @brief 判断整个区间是否位于阶段-2 LVGL/DMA2D 写直达 SDRAM。
 * @param address 待检查区间首地址。
 * @param length 区间长度，单位字节；0 长度或地址加法回绕均返回 0。
 * @return 1=完整区间位于低 8 MiB WT 区；0=其它区域/越界/溢出。
 * @note 该判断用于运行时验证链接/MPU 合同，不代表 DMA2D 自动取得该内存所有权。
 */
uint8_t BSP_Memory_IsWriteThroughSdram(const void *address, size_t length);

/**
 * @brief 运行时核对阶段-2 LVGL/DMA2D 所需 MPU Region3 是否真的按 WT 合同生效。
 * @return 1=MPU 已启用，Region3 精确覆盖 0xC0000000/8 MiB，且属性为
 *         普通内存、WT(Cacheable=1/Bufferable=0)、不可共享、XN、完整访问；
 *         0=任一条件不符。
 * @details
 * 这项检查与 `BSP_Memory_IsWriteThroughSdram()` 的“地址分类”不同：它直接读取 Cortex-M7
 * MPU 硬件寄存器，因此能够发现“分散加载文件/.ioc 已改，但忘记 CubeMX 生成，main.c 仍是旧 MPU”
 * 这类配置漂移。函数只暂时切换 `MPU->RNR` 选择寄存器并恢复原值，不修改任何区域内容。
 */
uint8_t BSP_Memory_IsLvglDma2dMpuReady(void);

/**
 * @brief 按本工程固定 MPU 合同判断整个区间是否位于不可缓存内存。
 * @param address 起点。
 * @param length 字节数。
 * @return 1=整个区间位于 ITCM/DTCM、顶部4MiB NC SDRAM 或 SRAM4 NC；否则0。
 * @note 这是根据工程内存布局做的快速分类，不是逐地址读取 MPU 寄存器动态解码；如果以后修改
 *       `.ioc` MPU 布局，必须同步更新本 BSP、分散加载文件与主 Keil 工程的内存合同。
 */

uint8_t BSP_Memory_IsNonCacheable(const void *address, size_t length);
/**
 * @brief 检查起始地址和长度是否都以 Cortex-M7 32-字节 D-缓存行为边界。
 * @param address 待检查起点。
 * @param length 待检查字节数。
 * @return 1=地址 32B 对齐且长度是32的整数倍；0=NULL、长度=0或未对齐。
 * @note 对可缓存 DMA RX 特别重要，因为安全失效不能随意向外吞掉相邻对象的脏行。
 */

uint8_t BSP_Memory_IsCacheLineAligned(const void *address, size_t length);

/**
 * @brief 在“CPU 已写完 -> DMA 即将读取”这个所有权交接点准备内存。
 * @param address DMA 即将读取的首地址。
 * @param length DMA 要读取的完整字节范围。
 *
 * @details
 * - 地址在 NC 区：不做写回，只执行 DSB，保证之前 CPU 写操作在启动 DMA 前完成；
 * - 地址在阶段-2 WT SDRAM：CPU 写入已同步到主存，不做无意义整段清理，只执行 DSB；
 * - 地址在普通写回可缓存区：向外对齐到完整 32B 缓存行后写回D-缓存，再 DSB；
 * - D-缓存未开启：只需要顺序屏障。
 *
 * @warning 本函数不会检查“具体 DMA 主设备是否能到这个地址”，必要时先调用对应可访问()。
 * @warning 调用后到 DMA 完成前，CPU 不应再修改同一发送范围，否则 DMA 看到的内容未定义。
 */

void BSP_Memory_PrepareDmaTx(const void *address, size_t length);

/**
 * @brief 在“DMA 已写完 -> CPU 准备读取”这个所有权交接点丢弃 CPU 旧缓存行。
 * @param address DMA 刚写入的首地址。
 * @param length DMA 刚写入的完整字节范围。
 * @return 1=已安全完成同步或该区域本来就是 NC；0=参数无效/缓存范围不安全。
 *
 * @details
 * NC 缓冲区无需失效，只执行必要屏障。可缓存缓冲区为避免把同一首/尾缓存行中
 * 其他 CPU 脏数据一起丢掉，**强制要求地址 32B 对齐且长度是32B整数倍**。
 *
 * @warning 必须在 DMA 确实完成写入以后调用；在 DMA 仍写缓冲区时失效不能建立正确所有权。
 * @warning 若可缓存 RX 缓冲区在启动 DMA 前可能已有脏缓存行，一般还应在启动 DMA 前对该
 *          独占缓冲区做 BSP_Memory_CleanInvalidate()，避免旧脏行之后写回覆盖 DMA 新数据。
 * @note 持续 RX 场景优先使用 MEM_SDRAM_DMA / MEM_BDMA_BUFFER，通常比频繁缓存维护更简单可靠。
 */

uint8_t BSP_Memory_InvalidateDmaRx(void *address, size_t length);

/**
 * @brief 对一个可缓存区间执行写回 + 失效，用于明确的双向所有权切换。
 * @param address 起点。
 * @param length 字节数。
 * @details 实现会把范围向外扩展到完整缓存行；NC/D-缓存关闭时只做屏障。
 * @warning 这是比单向写回或失效更重的操作，不应作为“遇到缓存问题就全刷一遍”的通用补丁。
 */

void BSP_Memory_CleanInvalidate(void *address, size_t length);

/**
 * @brief 把单个地址转换成人类可读的工程内存区域名称。
 * @param address 要查询的任意地址。
 * @return 指向静态字符串，如 "DTCM"、"AXI SRAM"、"SDRAM LVGL/DMA2D WT 8MiB"、
 *         "SDRAM 运行时 WB 可缓存 20MiB"；未知返回 "unknown"。
 * @note 只用于日志/状态，不应把返回字符串用于安全或 DMA 可达性判断。
 */

const char *BSP_Memory_RegionName(const void *address);
/**
 * @brief 读取 Cortex-M7 SCB->CCR，查询 I-缓存当前是否开启。
 * @return 1=I-缓存启用；0=禁用。
 * @note 主要供状态/审计使用，不负责改变缓存配置。
 */

uint8_t BSP_Memory_IsICacheEnabled(void);
/**
 * @brief 读取 Cortex-M7 SCB->CCR，查询 D-缓存当前是否开启。
 * @return 1=D-缓存启用；0=禁用。
 * @note DMA 缓存辅助函数会根据这个状态决定是否需要真正执行写回/失效。
 */

uint8_t BSP_Memory_IsDCacheEnabled(void);
/**
 * @brief 查询 MPU->CTRL.ENABLE 当前状态。
 * @return 1=MPU 已开启；0=未开启。
 * @note 只用于诊断；MPU 的配置源仍是 CubeMX `.ioc`，不要在内存 BSP 中临时重配 MPU。
 */

uint8_t BSP_Memory_IsMpuEnabled(void);

/* ========================================================================== */
/*                   W9825G6KH / FMC 固定运行配置档                         */
/* ========================================================================== */
/**
 * @details
 * 当前运行版使用已经在此板真机验证的高性能配置档：
 *
 *   HSE = 25 MHz
 *   PLL2: M=5, N=112, R=2 -> PLL2R/FMC 内核 = 280 MHz
 *   FMC SDRAM SDClockPeriod = /2 -> SDCLK = 140 MHz
 *   x16 数据宽度、4 个内部 Bank、CAS3、BL2、开启读突发、RPIPE1
 *   时序(TMRD/TXSR/TRAS/TRC/TWR/TRP/TRCD) = 2/7/4/7/3/2/2
 *   Refresh 数量 = 1074
 *
 * @warning
 * 140 MHz 是本板通过真机压力测试得到的经当前板卡验证的 overclock 配置档，超过
 * STM32H743 Rev V 数据手册对 FMC SDRAM 时钟的保证范围。它不等同于“所有 MCU批次、
 * 所有 W9825G6KH speed grade、全温全压下均由厂家保证”。更换 PCB、SDRAM料号/批次、
 * MCU 批次或环境范围后应重新验证。
 *
 * 本最终运行工程已经删除 SDRAM 基准测试/压力代码；不要把这里的常量误认为
 * 开机仍会进行破坏性内存测试。
 */
#define BSP_SDRAM_FMC_KERNEL_HZ       280000000UL
#define BSP_SDRAM_SDCLK_DIV           2UL
#define BSP_SDRAM_SDCLK_HZ            (BSP_SDRAM_FMC_KERNEL_HZ / BSP_SDRAM_SDCLK_DIV)
#define BSP_SDRAM_REFRESH_COUNT       1074UL

#if (BSP_SDRAM_SDCLK_HZ != 140000000UL)
#error "Board-qualified runtime FMC profile expects 140 MHz SDRAM SDCLK."
#endif
#if (BSP_SDRAM_REFRESH_COUNT != 1074UL)
#error "Unexpected SDRAM refresh count for the 140 MHz profile."
#endif

/**
 * @brief 在 CubeMX 的 HAL_SDRAM_Init() 之后执行 W9825G6KH 上电命令序列并编程刷新。
 * @param hsdram CubeMX 生成的 SDRAM 句柄，当前工程应传 `&hsdram1`。
 * @return HAL_OK=全部命令成功；其他 HAL_StatusTypeDef=某一步失败。
 *
 * @details 固定顺序：时钟 Enable -> 1ms -> Precharge All -> 8x Auto Refresh ->
 * 模式寄存器(BL2/Sequential/CAS3/单路写 Burst) -> Refresh 数量 1074。
 *
 * @pre FMC GPIO/时钟和 HAL SDRAM controller 时序已由 MX_FMC_Init()/HAL_SDRAM_Init() 配好。
 * @warning 本函数只初始化 SDRAM 芯片，不执行破坏性内存测试；最终运行版已删除所有 SDRAM 压力/基准测试。
 * @warning 140MHz/时序是本 PCB 真机筛选出的超规格配置档，更换板卡/器件批次后需要重新验证。
 */

HAL_StatusTypeDef BSP_SDRAM_Initialize(SDRAM_HandleTypeDef *hsdram);

#ifdef __cplusplus
}
#endif

#endif /* BSP_MEMORY_H：头文件保护结束。 */
