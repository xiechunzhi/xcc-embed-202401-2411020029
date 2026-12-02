/**
 ******************************************************************************
 * @file    app.h
 * @brief   实验4 PWM 调光与按键控制呼吸灯 —— 应用头文件
 *          工程: 08-10_02_PWM_BreathingLED
 *          芯片: STM32F407ZET6 / HAL 库 / MDK-ARM
 *
 *          硬件: K1  -> PE0 (上拉, 下降沿 EXTI0, 按下为低)
 *                L7  -> PF6 (AF3_TIM10_CH1, PWM 输出, 低电平点亮)
 *                TIM6  -> 应用节拍 1 ms  (PSC=83, ARR=999, 84 MHz)
 *                TIM10 -> PWM 10 kHz    (PSC=20, ARR=799, 168 MHz)
 *
 *          三种模式（按键循环切换 0->1->2->0）：
 *            0 常亮 : CCR1 = APP_PWM_MAX (800)
 *            1 闪烁 : 每 500 ms 在 CCR1=0/800 切换，完整周期约 1 s
 *            2 呼吸 : 每 5 ms 更新 CCR1 ±4，范围 0~800，完整周期约 2 s
 *
 *          任务4（4 s 版本）：把 APP_BREATH_UPDATE_TICKS 改为 10，
 *                            步长和范围不变，完整呼吸周期变为约 4 s。
 ******************************************************************************
 */
#ifndef __APP_H__
#define __APP_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "stm32f4xx_hal.h"

/* ------------------------------------------------------------------ */
/* 硬件引脚定义                                                        */
/* ------------------------------------------------------------------ */
#define APP_KEY_GPIO_PORT        GPIOE
#define APP_KEY_PIN              GPIO_PIN_0        /* K1, 按下为低电平 */

/* PWM 定时器与通道（PF6 = TIM10_CH1, AF3） */
#define APP_PWM_TIM              htim10
#define APP_PWM_CHANNEL          TIM_CHANNEL_1

/* ------------------------------------------------------------------ */
/* PWM 参数                                                            */
/* ------------------------------------------------------------------ */
/* ARR=799 -> 周期计数 800；CCR1 范围 0~800
 *   CCR1=0   -> 0%   低电平 -> 熄灭
 *   CCR1=800 -> 100% 低电平 -> 最亮（常亮）
 *   (PWM Mode1 + Low 极性：CNT<CCR1 时输出低电平=点亮) */
#define APP_PWM_MAX              800u

/* ------------------------------------------------------------------ */
/* 灯效参数                                                            */
/* ------------------------------------------------------------------ */
/* 闪烁：500 ms 翻转一次，完整周期约 1 s */
#define APP_BLINK_TOGGLE_TICKS   500u

/* 呼吸：每 N 个 1ms 节拍更新一次 CCR1，每次 ±APP_BREATH_STEP
 *   基础 2 s 版本：APP_BREATH_UPDATE_TICKS = 5
 *     800/4 = 200 步变亮 + 200 步变暗 = 400 步 × 5 ms = 2000 ms = 2 s
 *   4 s 验证版本：APP_BREATH_UPDATE_TICKS = 10（步长不变）
 *     400 步 × 10 ms = 4000 ms = 4 s */
#ifndef APP_BREATH_UPDATE_TICKS
#define APP_BREATH_UPDATE_TICKS  5u
#endif
#define APP_BREATH_STEP          4u

/* 消抖：连续 20 次 1ms 采样确认按下/释放，约 20 ms */
#ifndef APP_DEBOUNCE_SAMPLES
#define APP_DEBOUNCE_SAMPLES     20u
#endif

/* ------------------------------------------------------------------ */
/* 模式编号                                                            */
/* ------------------------------------------------------------------ */
#define APP_MODE_COUNT           3u
#define APP_MODE_ON              0u    /* 常亮 */
#define APP_MODE_BLINK           1u    /* 闪烁 */
#define APP_MODE_BREATH          2u    /* 呼吸 */

/* ------------------------------------------------------------------ */
/* 中断与主循环共享变量（volatile 保证每次访问都从内存读写）            */
/* ------------------------------------------------------------------ */
extern volatile uint32_t g_app_ms;     /* TIM6 每更新一次 +1 */
extern volatile uint8_t  g_key_edge;   /* EXTI0 候选边沿标志 */

/* ------------------------------------------------------------------ */
/* 接口函数                                                            */
/* ------------------------------------------------------------------ */
void APP_Init(void);                                   /* 上电初始化应用状态 */
void APP_Process(void);                                /* 主循环调用 */

/* 供 HAL 回调调用（在 main.c 的同名回调中合并，避免重复定义） */
void APP_TIM6_PeriodElapsed(TIM_HandleTypeDef *htim);  /* TIM6 周期回调中调用 */
void APP_EXTI0_Callback(uint16_t GPIO_Pin);            /* EXTI 回调中调用 */

#ifdef __cplusplus
}
#endif

#endif /* __APP_H__ */
