/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    tim.c
  * @brief   定时器配置（实验4 PWM 呼吸灯）。
  *
  *  TIM6（基本定时器，APB1，84 MHz）：
  *    f_cnt = 84 MHz / (PSC+1) = 84 MHz / 84 = 1 MHz
  *    T     = (ARR+1) / f_cnt  = 1000 / 1 MHz = 1 ms   -> 应用节拍
  *    使能更新中断，回调中 g_app_ms++
  *
  *  TIM10（通用定时器，APB2，168 MHz）：
  *    f_cnt   = 168 MHz / (PSC+1) = 168 MHz / 21 = 8 MHz
  *    f_PWM   = f_cnt / (ARR+1)   = 8 MHz / 800 = 10 kHz
  *    PWM Mode 1，OC 极性 Low（LED 低电平点亮 -> CCR1 越大越亮）
  *    CCR1 预装载使能，写入后在下次更新事件生效，避免运行中突变。
  *    CH1 经 PF6 的 AF3 复用输出。
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "tim.h"

/* -------------------------------------------------------------------------- */
/* TIM6：1 ms 应用节拍                                                         */
/* -------------------------------------------------------------------------- */
TIM_HandleTypeDef htim6;

void MX_TIM6_Init(void)
{
  __HAL_RCC_TIM6_CLK_ENABLE();

  htim6.Instance               = TIM6;
  htim6.Init.Prescaler         = 83;     /* 84MHz / (83+1) = 1MHz */
  htim6.Init.CounterMode       = TIM_COUNTERMODE_UP;
  htim6.Init.Period            = 999;    /* (999+1) / 1MHz = 1ms */
  htim6.Init.ClockDivision     = TIM_CLOCKDIVISION_DIV1;
  htim6.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_Base_Init(&htim6) != HAL_OK)
  {
    Error_Handler();
  }

  /* TIM6 更新中断优先级与使能（TIM6 与 DAC 共用 TIM6_DAC_IRQn） */
  HAL_NVIC_SetPriority(TIM6_DAC_IRQn, 0, 1);
  HAL_NVIC_EnableIRQ(TIM6_DAC_IRQn);
}

/* -------------------------------------------------------------------------- */
/* TIM10：10 kHz PWM 输出（CH1 -> PF6 AF3）                                    */
/* -------------------------------------------------------------------------- */
TIM_HandleTypeDef htim10;

void MX_TIM10_Init(void)
{
  TIM_OC_InitTypeDef sConfigOC = {0};

  __HAL_RCC_TIM10_CLK_ENABLE();

  /* 时基：PSC=20, ARR=799 -> 168MHz/(20+1)/(799+1) = 10kHz */
  htim10.Instance               = TIM10;
  htim10.Init.Prescaler         = 20;     /* 168MHz / (20+1) = 8MHz */
  htim10.Init.CounterMode       = TIM_COUNTERMODE_UP;
  htim10.Init.Period            = 799;    /* 8MHz / (799+1) = 10kHz */
  htim10.Init.ClockDivision     = TIM_CLOCKDIVISION_DIV1;
  htim10.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;
  if (HAL_TIM_PWM_Init(&htim10) != HAL_OK)
  {
    Error_Handler();
  }

  /* PWM 通道配置：Mode1 + Low 极性（低电平点亮 LED） */
  sConfigOC.OCMode     = TIM_OCMODE_PWM1;
  sConfigOC.Pulse      = 0;               /* 初始 CCR1=0（熄灭） */
  sConfigOC.OCPolarity = TIM_OCPOLARITY_LOW;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  if (HAL_TIM_PWM_ConfigChannel(&htim10, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
}
