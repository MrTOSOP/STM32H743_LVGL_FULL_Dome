/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * 文件名             : FMC.c
  * 功能说明           : 本文件由 CubeMX 生成 FMC/SDRAM 控制器的底层初始化配置。
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/**
 * 中文维护说明：当前 .ioc 生成 x16/4bank/CAS3/SDCLK÷2/ReadBurst/RPIPE1，
 * 时序=2/7/4/7/3/2/2，PLL2R/FMC 内核=280MHz、SDCLK=140MHz。
 * SDRAM 芯片命令序列由 BSP_SDRAM_Initialize() 完成。140 MHz 是本板已经验证的超频配置档。
 */
/* USER CODE END Header */

/*
 * 重要：`USER CODE BEGIN/END` 是 CubeMX 识别用户代码保护区的机器标记，必须保持原文；
 * STMicroelectronics 版权/许可段也保持官方英文原文。除此之外，本文件的人类维护说明全部使用中文。
 */

/* 头文件 --------------------------------------------------------------------*/
#include "fmc.h"

/* USER CODE BEGIN 0 */
#include "bsp_memory.h"
/* USER CODE END 0 */

SDRAM_HandleTypeDef hsdram1; /**< CubeMX 生成的 SDRAM1 HAL 句柄；全工程 FMC/SDRAM 初始化和 BSP 芯片命令均引用同一实例。 */

/**
 * @brief 初始化 FMC1/SDRAM1 控制器参数，并在 HAL 控制器初始化完成后执行 SDRAM 芯片上电命令序列。
 * @details `hsdram1.Init` 和 `SdramTiming` 属于 CubeMX `.ioc` 生成配置；W9825G6KH 的时钟使能、
 *          预充电、自动刷新、模式寄存器和刷新编程由 USER CODE 区中的 `BSP_SDRAM_Initialize()` 完成。
 * @warning 修改 FMC 时钟/时序/引脚时应从 `.ioc` 修改并重新生成，不要只手改生成字段。
 */
void MX_FMC_Init(void)
{
  /* USER CODE BEGIN FMC_Init 0 */
  /* 中文说明：本函数中的 `hsdram1.Init` 与 `SdramTiming` 来自 .ioc。
   * 当前配置档：x16/4bank/CAS3/SDCLK÷2/ReadBurst/RPIPE1，时序2/7/4/7/3/2/2。
   * 不要只手改下面生成字段；要改请从 CubeMX `.ioc` 修改后重新生成代码。 */

  /* USER CODE END FMC_Init 0 */

  /* 局部变量：`SdramTiming`：CubeMX 生成的 SDRAM 时序结构；字段单位均为 FMC SDCLK 周期，随后传给 `HAL_SDRAM_Init()`。 */
  FMC_SDRAM_TimingTypeDef SdramTiming = {0};

  /* USER CODE BEGIN FMC_Init 1 */

  /* USER CODE END FMC_Init 1 */

  /** 配置 SDRAM1 控制器初始化参数并调用 HAL 初始化序列。 */
  hsdram1.Instance = FMC_SDRAM_DEVICE;
  /* SDRAM1 的总线宽度、行列地址、Bank、CAS、时钟分频和读突发配置。 */
  hsdram1.Init.SDBank = FMC_SDRAM_BANK1;
  hsdram1.Init.ColumnBitsNumber = FMC_SDRAM_COLUMN_BITS_NUM_9;
  hsdram1.Init.RowBitsNumber = FMC_SDRAM_ROW_BITS_NUM_13;
  hsdram1.Init.MemoryDataWidth = FMC_SDRAM_MEM_BUS_WIDTH_16;
  hsdram1.Init.InternalBankNumber = FMC_SDRAM_INTERN_BANKS_NUM_4;
  hsdram1.Init.CASLatency = FMC_SDRAM_CAS_LATENCY_3;
  hsdram1.Init.WriteProtection = FMC_SDRAM_WRITE_PROTECTION_DISABLE;
  hsdram1.Init.SDClockPeriod = FMC_SDRAM_CLOCK_PERIOD_2;
  hsdram1.Init.ReadBurst = FMC_SDRAM_RBURST_ENABLE;
  hsdram1.Init.ReadPipeDelay = FMC_SDRAM_RPIPE_DELAY_1;
  /* SDRAM 时序参数；数值单位是 FMC/SDRAM 时钟周期，必须与当前 140 MHz SDCLK 配套验证。 */
  SdramTiming.LoadToActiveDelay = 2;
  SdramTiming.ExitSelfRefreshDelay = 7;
  SdramTiming.SelfRefreshTime = 4;
  SdramTiming.RowCycleDelay = 7;
  SdramTiming.WriteRecoveryTime = 3;
  SdramTiming.RPDelay = 2;
  SdramTiming.RCDDelay = 2;

  if (HAL_SDRAM_Init(&hsdram1, &SdramTiming) != HAL_OK)
  {
    Error_Handler( );
  }

  /* USER CODE BEGIN FMC_Init 2 */
  /* HAL_SDRAM_Init 只完成 FMC 控制器配置；下面继续给 SDRAM 芯片发送上电命令：
   * 时钟使能 -> 全 Bank 预充电 -> 8 次自动刷新 -> 加载模式寄存器(BL2/CAS3) -> 刷新=1074。 */
  if (BSP_SDRAM_Initialize(&hsdram1) != HAL_OK)
  {
    Error_Handler();
  }

  /* USER CODE END FMC_Init 2 */
}

static uint32_t FMC_Initialized = 0; /**< FMC MSP 是否已经完成时钟/GPIO 初始化；防止 HAL 重复进入 MSP 初始化时重复配置。 */

/**
 * @brief FMC/SDRAM MSP 底层初始化：配置 PLL2R/FMC 内核时钟、使能 FMC 时钟并建立全部 SDRAM GPIO 复用。
 */
static void HAL_FMC_MspInit(void){
  /* USER CODE BEGIN FMC_MspInit 0 */
  /* PLL2R=280 MHz/FMC 内核，SDClockPeriod=/2 后 SDRAM SDCLK=140 MHz。
   * 该配置是本板已经真机签字验证的超频运行档。 */

  /* USER CODE END FMC_MspInit 0 */
  /* 局部变量：`GPIO_InitStruct`：CubeMX 生成的 GPIO 复用配置暂存结构；复用于批量初始化 FMC 地址线、数据线和控制引脚。 */
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  if (FMC_Initialized) {
    return;
  }
  FMC_Initialized = 1;
  /* 局部变量：`PeriphClkInitStruct`：CubeMX 生成的外设时钟配置结构；本函数用它选择 PLL2R 作为 FMC 内核时钟源。 */
  RCC_PeriphCLKInitTypeDef PeriphClkInitStruct = {0};

  /** 配置 FMC 外设内核时钟：当前从 PLL2R 获取 280 MHz。 */
    PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_FMC;
    PeriphClkInitStruct.PLL2.PLL2M = 5;
    PeriphClkInitStruct.PLL2.PLL2N = 112;
    PeriphClkInitStruct.PLL2.PLL2P = 2;
    PeriphClkInitStruct.PLL2.PLL2Q = 2;
    PeriphClkInitStruct.PLL2.PLL2R = 2;
    PeriphClkInitStruct.PLL2.PLL2RGE = RCC_PLL2VCIRANGE_2;
    PeriphClkInitStruct.PLL2.PLL2VCOSEL = RCC_PLL2VCOWIDE;
    PeriphClkInitStruct.FmcClockSelection = RCC_FMCCLKSOURCE_PLL2;
    if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct) != HAL_OK)
    {
      Error_Handler();
    }

  /* 使能 FMC 外设时钟。 */
  __HAL_RCC_FMC_CLK_ENABLE();

  /** FMC GPIO 复用映射如下；箭头右侧均为 FMC 硬件信号名：
  PE1   ------> FMC_NBL1
  PE0   ------> FMC_NBL0
  PG15   ------> FMC_SDNCAS
  PD0   ------> FMC_D2
  PD1   ------> FMC_D3
  PG8   ------> FMC_SDCLK
  PF2   ------> FMC_A2
  PF1   ------> FMC_A1
  PF0   ------> FMC_A0
  PG5   ------> FMC_BA1
  PF3   ------> FMC_A3
  PG4   ------> FMC_BA0
  PG2   ------> FMC_A12
  PF5   ------> FMC_A5
  PF4   ------> FMC_A4
  PC0   ------> FMC_SDNWE
  PH2   ------> FMC_SDCKE0
  PE10   ------> FMC_D7
  PH3   ------> FMC_SDNE0
  PF13   ------> FMC_A7
  PF14   ------> FMC_A8
  PE9   ------> FMC_D6
  PE11   ------> FMC_D8
  PD15   ------> FMC_D1
  PD14   ------> FMC_D0
  PF12   ------> FMC_A6
  PF15   ------> FMC_A9
  PE12   ------> FMC_D9
  PE15   ------> FMC_D12
  PF11   ------> FMC_SDNRAS
  PG0   ------> FMC_A10
  PE8   ------> FMC_D5
  PE13   ------> FMC_D10
  PD10   ------> FMC_D15
  PD9   ------> FMC_D14
  PG1   ------> FMC_A11
  PE7   ------> FMC_D4
  PE14   ------> FMC_D11
  PD8   ------> FMC_D13
  */
  /* 配置这一组 GPIO 为 FMC AF12、推挽、无上下拉，并使用最高 GPIO 速度等级（`GPIO_SPEED_FREQ_VERY_HIGH`）。 */
  GPIO_InitStruct.Pin = GPIO_PIN_1|GPIO_PIN_0|GPIO_PIN_10|GPIO_PIN_9
                          |GPIO_PIN_11|GPIO_PIN_12|GPIO_PIN_15|GPIO_PIN_8
                          |GPIO_PIN_13|GPIO_PIN_7|GPIO_PIN_14;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF12_FMC;

  HAL_GPIO_Init(GPIOE, &GPIO_InitStruct);

  /* 配置这一组 GPIO 为 FMC AF12、推挽、无上下拉，并使用最高 GPIO 速度等级（`GPIO_SPEED_FREQ_VERY_HIGH`）。 */
  GPIO_InitStruct.Pin = GPIO_PIN_15|GPIO_PIN_8|GPIO_PIN_5|GPIO_PIN_4
                          |GPIO_PIN_2|GPIO_PIN_0|GPIO_PIN_1;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF12_FMC;

  HAL_GPIO_Init(GPIOG, &GPIO_InitStruct);

  /* 配置这一组 GPIO 为 FMC AF12、推挽、无上下拉，并使用最高 GPIO 速度等级（`GPIO_SPEED_FREQ_VERY_HIGH`）。 */
  GPIO_InitStruct.Pin = GPIO_PIN_0|GPIO_PIN_1|GPIO_PIN_15|GPIO_PIN_14
                          |GPIO_PIN_10|GPIO_PIN_9|GPIO_PIN_8;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF12_FMC;

  HAL_GPIO_Init(GPIOD, &GPIO_InitStruct);

  /* 配置这一组 GPIO 为 FMC AF12、推挽、无上下拉，并使用最高 GPIO 速度等级（`GPIO_SPEED_FREQ_VERY_HIGH`）。 */
  GPIO_InitStruct.Pin = GPIO_PIN_2|GPIO_PIN_1|GPIO_PIN_0|GPIO_PIN_3
                          |GPIO_PIN_5|GPIO_PIN_4|GPIO_PIN_13|GPIO_PIN_14
                          |GPIO_PIN_12|GPIO_PIN_15|GPIO_PIN_11;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF12_FMC;

  HAL_GPIO_Init(GPIOF, &GPIO_InitStruct);

  /* 配置这一组 GPIO 为 FMC AF12、推挽、无上下拉，并使用最高 GPIO 速度等级（`GPIO_SPEED_FREQ_VERY_HIGH`）。 */
  GPIO_InitStruct.Pin = GPIO_PIN_0;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF12_FMC;

  HAL_GPIO_Init(GPIOC, &GPIO_InitStruct);

  /* 配置这一组 GPIO 为 FMC AF12、推挽、无上下拉，并使用最高 GPIO 速度等级（`GPIO_SPEED_FREQ_VERY_HIGH`）。 */
  GPIO_InitStruct.Pin = GPIO_PIN_2|GPIO_PIN_3;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF12_FMC;

  HAL_GPIO_Init(GPIOH, &GPIO_InitStruct);

  /* USER CODE BEGIN FMC_MspInit 1 */

  /* USER CODE END FMC_MspInit 1 */
}

/**
 * @brief HAL SDRAM MSP 入口；复用统一 `HAL_FMC_MspInit()` 完成 FMC 时钟和 GPIO 初始化。
 * @param sdramHandle HAL 传入的 SDRAM 句柄；当前实现不区分实例，只触发统一 FMC MSP 初始化/去初始化。
 */
void HAL_SDRAM_MspInit(SDRAM_HandleTypeDef* sdramHandle){
  /* USER CODE BEGIN SDRAM_MspInit 0 */

  /* USER CODE END SDRAM_MspInit 0 */
  HAL_FMC_MspInit();
  /* USER CODE BEGIN SDRAM_MspInit 1 */

  /* USER CODE END SDRAM_MspInit 1 */
}

static uint32_t FMC_DeInitialized = 0; /**< FMC MSP 是否已经完成去初始化；防止 HAL 重复关闭同一组时钟/GPIO。 */

/**
 * @brief FMC MSP 去初始化：关闭 FMC 时钟并把 SDRAM 相关 GPIO 从 AF12 释放。
 */
static void HAL_FMC_MspDeInit(void){
  /* USER CODE BEGIN FMC_MspDeInit 0 */

  /* USER CODE END FMC_MspDeInit 0 */
  if (FMC_DeInitialized) {
    return;
  }
  FMC_DeInitialized = 1;
  /* 关闭 FMC 外设时钟。 */
  __HAL_RCC_FMC_CLK_DISABLE();

  /** FMC GPIO 复用映射如下；箭头右侧均为 FMC 硬件信号名：
  PE1   ------> FMC_NBL1
  PE0   ------> FMC_NBL0
  PG15   ------> FMC_SDNCAS
  PD0   ------> FMC_D2
  PD1   ------> FMC_D3
  PG8   ------> FMC_SDCLK
  PF2   ------> FMC_A2
  PF1   ------> FMC_A1
  PF0   ------> FMC_A0
  PG5   ------> FMC_BA1
  PF3   ------> FMC_A3
  PG4   ------> FMC_BA0
  PG2   ------> FMC_A12
  PF5   ------> FMC_A5
  PF4   ------> FMC_A4
  PC0   ------> FMC_SDNWE
  PH2   ------> FMC_SDCKE0
  PE10   ------> FMC_D7
  PH3   ------> FMC_SDNE0
  PF13   ------> FMC_A7
  PF14   ------> FMC_A8
  PE9   ------> FMC_D6
  PE11   ------> FMC_D8
  PD15   ------> FMC_D1
  PD14   ------> FMC_D0
  PF12   ------> FMC_A6
  PF15   ------> FMC_A9
  PE12   ------> FMC_D9
  PE15   ------> FMC_D12
  PF11   ------> FMC_SDNRAS
  PG0   ------> FMC_A10
  PE8   ------> FMC_D5
  PE13   ------> FMC_D10
  PD10   ------> FMC_D15
  PD9   ------> FMC_D14
  PG1   ------> FMC_A11
  PE7   ------> FMC_D4
  PE14   ------> FMC_D11
  PD8   ------> FMC_D13
  */

  HAL_GPIO_DeInit(GPIOE, GPIO_PIN_1|GPIO_PIN_0|GPIO_PIN_10|GPIO_PIN_9
                          |GPIO_PIN_11|GPIO_PIN_12|GPIO_PIN_15|GPIO_PIN_8
                          |GPIO_PIN_13|GPIO_PIN_7|GPIO_PIN_14);

  HAL_GPIO_DeInit(GPIOG, GPIO_PIN_15|GPIO_PIN_8|GPIO_PIN_5|GPIO_PIN_4
                          |GPIO_PIN_2|GPIO_PIN_0|GPIO_PIN_1);

  HAL_GPIO_DeInit(GPIOD, GPIO_PIN_0|GPIO_PIN_1|GPIO_PIN_15|GPIO_PIN_14
                          |GPIO_PIN_10|GPIO_PIN_9|GPIO_PIN_8);

  HAL_GPIO_DeInit(GPIOF, GPIO_PIN_2|GPIO_PIN_1|GPIO_PIN_0|GPIO_PIN_3
                          |GPIO_PIN_5|GPIO_PIN_4|GPIO_PIN_13|GPIO_PIN_14
                          |GPIO_PIN_12|GPIO_PIN_15|GPIO_PIN_11);

  HAL_GPIO_DeInit(GPIOC, GPIO_PIN_0);

  HAL_GPIO_DeInit(GPIOH, GPIO_PIN_2|GPIO_PIN_3);

  /* USER CODE BEGIN FMC_MspDeInit 1 */

  /* USER CODE END FMC_MspDeInit 1 */
}

/**
 * @brief HAL SDRAM MSP 去初始化入口；复用统一 `HAL_FMC_MspDeInit()` 释放 FMC 资源。
 * @param sdramHandle HAL 传入的 SDRAM 句柄；当前实现不区分实例，只触发统一 FMC MSP 初始化/去初始化。
 */
void HAL_SDRAM_MspDeInit(SDRAM_HandleTypeDef* sdramHandle){
  /* USER CODE BEGIN SDRAM_MspDeInit 0 */

  /* USER CODE END SDRAM_MspDeInit 0 */
  HAL_FMC_MspDeInit();
  /* USER CODE BEGIN SDRAM_MspDeInit 1 */

  /* USER CODE END SDRAM_MspDeInit 1 */
}
/**
  * @}
  */

/**
  * @}
  */
