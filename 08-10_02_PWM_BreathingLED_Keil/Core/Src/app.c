/**
 ******************************************************************************
 * @file    app.c
 * @brief   实验4 应用逻辑：PWM 调光 + 按键循环切换三种灯效
 *          工程: 08-10_02_PWM_BreathingLED
 *
 *  结构职责划分（严格遵守实验"六、程序结构要求"）：
 *    - EXTI0 用户回调  : 只记录 PE0 候选边沿（置 g_key_edge），不延时、不做灯效
 *    - TIM6 周期回调    : 应用计数 g_app_ms++（判断事件来源 TIM6）
 *    - APP_Process()    : 取走事件、消抖、切换模式、按时间条件更新 CCR1
 *    - TIM10 硬件       : 按设定参数持续输出 PWM（CCR1 由主循环写入）
 *
 *  三种模式（按键循环 0->1->2->0）：
 *    0 常亮 : CCR1 = APP_PWM_MAX
 *    1 闪烁 : 每 500 ms 在 0/800 切换
 *    2 呼吸 : 每 APP_BREATH_UPDATE_TICKS ms 更新 CCR1 ± APP_BREATH_STEP
 *
 *  消抖状态机（1 ms 节拍采样 PE0）：
 *    IDLE --候选边沿--> PRESS_CHECK --连续20次低--> 切换模式 -> RELEASE_CHECK
 *     ^                    | 采到高                      | 连续20次高
 *     +--------------------+-----------------------------+
 ******************************************************************************
 */
#include "app.h"
#include "tim.h"

/* ------------------------------------------------------------------ */
/* 共享变量                                                            */
/* ------------------------------------------------------------------ */
volatile uint32_t g_app_ms   = 0u;
volatile uint8_t  g_key_edge = 0u;

/* ------------------------------------------------------------------ */
/* 内部状态                                                            */
/* ------------------------------------------------------------------ */
typedef enum {
    KEY_STATE_IDLE = 0,        /* 空闲：等待候选边沿 */
    KEY_STATE_PRESS_CHECK,     /* 按下确认：累计低电平 */
    KEY_STATE_RELEASE_CHECK    /* 释放确认：累计高电平（按住锁定阶段）*/
} KeyState_t;

static KeyState_t s_key_state    = KEY_STATE_IDLE;
static uint16_t   s_low_cnt      = 0u;
static uint16_t   s_high_cnt     = 0u;
static uint32_t   s_last_svc_ms  = 0u;   /* 上次 1ms 服务时间戳 */

static uint8_t    s_mode         = APP_MODE_ON;  /* 上电默认常亮 */

/* 闪烁模式 */
static uint32_t   s_last_blink_ms = 0u;  /* 上次翻转时间戳 */
static uint8_t    s_blink_on      = 0u;  /* 闪烁当前亮灭状态 */

/* 呼吸模式 */
static uint16_t   s_breath_ccr   = 0u;   /* 当前亮度（0~800） */
static uint8_t    s_breath_dir   = 0u;   /* 0=变亮(递增), 1=变暗(递减) */
static uint32_t   s_last_breath_ms = 0u; /* 上次呼吸更新时间戳 */

/* ------------------------------------------------------------------ */
/* 短临界区：取走并清零候选边沿标志                                     */
/* ------------------------------------------------------------------ */
static uint8_t APP_TakeKeyEdge(void)
{
    uint8_t  edge;
    uint32_t primask;

    primask = __get_PRIMASK();
    __disable_irq();
    edge       = g_key_edge;
    g_key_edge = 0u;
    __set_PRIMASK(primask);

    return edge;
}

/* ------------------------------------------------------------------ */
/* PWM 亮度设置：写入 TIM10_CCR1（预装载使能，下次更新事件生效）        */
/* ------------------------------------------------------------------ */
static void APP_PwmSet(uint16_t ccr)
{
    if (ccr > APP_PWM_MAX) {
        ccr = APP_PWM_MAX;
    }
    __HAL_TIM_SET_COMPARE(&APP_PWM_TIM, APP_PWM_CHANNEL, ccr);
}

/* ------------------------------------------------------------------ */
/* 模式切换：循环 0->1->2->0，重置各模式计时基准                        */
/* ------------------------------------------------------------------ */
static void APP_ModeNext(void)
{
    s_mode = (s_mode + 1u) % APP_MODE_COUNT;

    switch (s_mode) {
    case APP_MODE_ON:
        /* 切到常亮：CCR1 直接拉满 */
        APP_PwmSet(APP_PWM_MAX);
        break;

    case APP_MODE_BLINK:
        /* 切到闪烁：先亮，500ms 后灭 */
        s_blink_on = 1u;
        s_last_blink_ms = g_app_ms;
        APP_PwmSet(APP_PWM_MAX);
        break;

    case APP_MODE_BREATH:
        /* 切到呼吸：从最亮开始变暗（或从 0 开始变亮），
         * 这里选择从 0 开始变亮，重置方向和时间基准 */
        s_breath_ccr = 0u;
        s_breath_dir = 0u;       /* 先变亮 */
        s_last_breath_ms = g_app_ms;
        APP_PwmSet(0u);
        break;

    default:
        s_mode = APP_MODE_ON;
        APP_PwmSet(APP_PWM_MAX);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 按键消抖状态机（每个 1 ms 应用节拍调用一次）                         */
/* ------------------------------------------------------------------ */
static void APP_KeyService(uint8_t edge)
{
    GPIO_PinState pin = HAL_GPIO_ReadPin(APP_KEY_GPIO_PORT, APP_KEY_PIN);

    switch (s_key_state) {
    case KEY_STATE_IDLE:
        if (edge != 0u) {
            s_low_cnt   = 0u;
            s_key_state = KEY_STATE_PRESS_CHECK;
        }
        break;

    case KEY_STATE_PRESS_CHECK:
        if (pin == GPIO_PIN_RESET) {             /* 采样到低电平 */
            s_low_cnt++;
            if (s_low_cnt >= APP_DEBOUNCE_SAMPLES) {
                s_low_cnt   = 0u;
                APP_ModeNext();                   /* 确认有效按下，切换一次 */
                s_high_cnt  = 0u;
                s_key_state = KEY_STATE_RELEASE_CHECK;
            }
        } else {
            s_low_cnt   = 0u;
            s_key_state = KEY_STATE_IDLE;
        }
        break;

    case KEY_STATE_RELEASE_CHECK:
        if (pin == GPIO_PIN_SET) {               /* 采样到高电平 */
            s_high_cnt++;
            if (s_high_cnt >= APP_DEBOUNCE_SAMPLES) {
                s_high_cnt  = 0u;
                s_key_state = KEY_STATE_IDLE;    /* 稳定释放 */
            }
        } else {                                  /* 仍在按住：不重复切换 */
            s_high_cnt = 0u;
        }
        break;

    default:
        s_key_state = KEY_STATE_IDLE;
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 灯效更新（非阻塞，按时间差判断）                                     */
/* ------------------------------------------------------------------ */
static void APP_LedService(void)
{
    switch (s_mode) {
    case APP_MODE_ON:
        /* 常亮：CCR1 保持最大，无需时间更新 */
        break;

    case APP_MODE_BLINK:
        /* 每 APP_BLINK_TOGGLE_TICKS 在 0/800 切换 */
        if ((g_app_ms - s_last_blink_ms) >= APP_BLINK_TOGGLE_TICKS) {
            s_last_blink_ms = g_app_ms;
            s_blink_on = s_blink_on ? 0u : 1u;
            APP_PwmSet(s_blink_on ? APP_PWM_MAX : 0u);
        }
        break;

    case APP_MODE_BREATH:
        /* 每 APP_BREATH_UPDATE_TICKS 更新 CCR1 ± APP_BREATH_STEP */
        if ((g_app_ms - s_last_breath_ms) >= APP_BREATH_UPDATE_TICKS) {
            s_last_breath_ms = g_app_ms;
            if (s_breath_dir == 0u) {            /* 变亮 */
                if (s_breath_ccr + APP_BREATH_STEP >= APP_PWM_MAX) {
                    s_breath_ccr = APP_PWM_MAX;
                    s_breath_dir = 1u;            /* 到顶，转变暗 */
                } else {
                    s_breath_ccr += APP_BREATH_STEP;
                }
            } else {                              /* 变暗 */
                if (s_breath_ccr <= APP_BREATH_STEP) {
                    s_breath_ccr = 0u;
                    s_breath_dir = 0u;            /* 到底，转变亮 */
                } else {
                    s_breath_ccr -= APP_BREATH_STEP;
                }
            }
            APP_PwmSet(s_breath_ccr);
        }
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */
void APP_Init(void)
{
    g_app_ms          = 0u;
    g_key_edge        = 0u;
    s_key_state       = KEY_STATE_IDLE;
    s_low_cnt         = 0u;
    s_high_cnt        = 0u;
    s_last_svc_ms     = 0u;

    s_mode            = APP_MODE_ON;        /* 上电默认常亮 */
    s_last_blink_ms   = 0u;
    s_blink_on        = 0u;
    s_breath_ccr      = 0u;
    s_breath_dir      = 0u;
    s_last_breath_ms  = 0u;

    APP_PwmSet(APP_PWM_MAX);               /* 常亮：CCR1=800 */
}

void APP_Process(void)
{
    uint8_t edge;

    /* 基于 1 ms 应用节拍的服务时机：取事件 + 采样消抖 */
    if ((g_app_ms - s_last_svc_ms) >= 1u) {
        s_last_svc_ms = g_app_ms;
        edge = APP_TakeKeyEdge();
        APP_KeyService(edge);
    }

    /* 每次循环都检查灯效时间条件，保证呼吸/闪烁期间按键仍可响应 */
    APP_LedService();
}

/* ------------------------------------------------------------------ */
/* HAL 回调适配函数（在 main.c 的同名回调里合并调用，全工程仅一份回调） */
/* ------------------------------------------------------------------ */
void APP_TIM6_PeriodElapsed(TIM_HandleTypeDef *htim)
{
    if (htim->Instance == TIM6) {
        g_app_ms++;
    }
}

void APP_EXTI0_Callback(uint16_t GPIO_Pin)
{
    if (GPIO_Pin == APP_KEY_PIN) {
        g_key_edge = 1u;             /* 只记录候选边沿 */
    }
}
