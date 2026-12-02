/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    tim.h
  * @brief   定时器配置头文件（实验4 PWM 呼吸灯）。
  *
  *  TIM6 : 应用节拍 1 ms（APB1 定时器时钟 84 MHz, PSC=83, ARR=999）
  *  TIM10: PWM 输出 10 kHz（APB2 定时器时钟 168 MHz, PSC=20, ARR=799）
  *         CH1 经 PF6 的 AF3 复用输出，PWM Mode 1，Low 极性（LED 低电平点亮）
  ******************************************************************************
  */
/* USER CODE END Header */

#ifndef __TIM_H__
#define __TIM_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"

/* TIM6 句柄：1 ms 应用节拍 */
extern TIM_HandleTypeDef htim6;
/* TIM10 句柄：PWM 输出 */
extern TIM_HandleTypeDef htim10;

void MX_TIM6_Init(void);
void MX_TIM10_Init(void);

#ifdef __cplusplus
}
#endif

#endif /* __TIM_H__ */
