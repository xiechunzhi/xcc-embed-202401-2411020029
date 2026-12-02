/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : UART telemetry + phone web monitor (STM32F407ZET6)
  *
  * Builds on the experiment-6 project (FSMC ILI9341 LCD + DHT11 on PC13 +
  * TIM6 software clock + TIM7 digitron + 7-byte date-time calibration).
  *
  * WHAT CHANGED IN EXPERIMENT 7:
  *   1. The old single-byte binary ACK is replaced by TEXT messages so the
  *      host can frame every uplink line with LF:
  *        ENV,seq,temp,humi,OK\\n   - one valid DHT11 sample
  *        ERR,DHT11,code\\n         - sample failed (not faked as 0)
  *        ACK,n\\n                  - one byte received (n = running counter)
  *        TIME,OK\\n / TIME,INVALID\\n - result of a 7-byte date-time packet
  *   2. Downlink is still the same 7 raw bytes: YY MM DD WEEK HH MM SS.
  *   3. PE0/PE1/PE2 keys adjust hour/minute/second (was missing in exp-6).
  *
  * WHY binary ACK had to go: uplink now carries ENV/ERR/TIME text lines.
  * A raw ACK counter byte mixed into that ASCII stream breaks LF framing.
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "gpio.h"
#include "fsmc.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "lcd.h"
#include <stdio.h>
#include <string.h>
/* USER CODE END Includes */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
#define RXQ_SIZE        1024
#define DHT_PORT        GPIOC
#define DHT_PIN         GPIO_PIN_13
#define DWT_CYCLES_US   (SystemCoreClock / 1000000U)
#define KEY_DEBOUNCE_MS 3       /* polled every 5 ms -> ~15 ms */
/* USER CODE END PD */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN PV */
uint16_t *SEG_ADDR = (uint16_t *)(0x68000000);
uint8_t smgduan[11] = {0xc0,0xf9,0xa4,0xb0,0x99,0x92,0x82,0xf8,0x80,0x90,0xff};
uint8_t smgwei[6]   = {0xfe,0xfd,0xfb,0xf7,0xef,0xdf};

UART_HandleTypeDef huart1;
TIM_HandleTypeDef htim6;
TIM_HandleTypeDef htim7;

volatile uint8_t  rxq[RXQ_SIZE];
volatile uint16_t rxHead = 0, rxTail = 0;
uint8_t rxByte;

/* 7-byte calibration receiver */
uint8_t  packet[7];
uint8_t  pos = 0;
uint8_t  ack = 0;               /* running ACK counter 0..255 (wraps) */
uint16_t envSeq = 0;            /* ENV sample sequence */

volatile uint8_t  year2 = 26, month = 11, day = 28, week = 6;
volatile uint8_t  hour = 12, minute = 0, second = 0;

volatile uint8_t  dhtOk = 0;
volatile uint8_t  humiInt = 0, humiDec = 0, tempInt = 0, tempDec = 0;

/* key state: PE0 hour, PE1 minute, PE2 second */
static uint8_t  keyPrev = 0;
static uint8_t  keyDebounce = 0;

static const char *WeekName[8] = {"", "Monday", "Tuesday", "Wednesday",
                                  "Thursday", "Friday", "Saturday", "Sunday"};
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */
void MX_USART1_UART_Init(void);
void MX_TIM6_Init(void);
void MX_TIM7_Init(void);
void DWT_Init(void);
void delay_us(uint32_t us);
uint8_t DHT11_Read(void);
void App_Byte(uint8_t b);
void App_Packet(void);
static void TX_Line(const char *s);
static void TX_ACK(void);
static void TX_TIME(uint8_t ok);
static void TX_ENV(void);
static void TX_ERR(void);
static void Key_Process(void);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
void HAL_UART_MspInit(UART_HandleTypeDef *huart)
{
  GPIO_InitTypeDef g = {0};
  if (huart->Instance == USART1)
  {
    __HAL_RCC_USART1_CLK_ENABLE();
    __HAL_RCC_GPIOA_CLK_ENABLE();
    g.Pin = GPIO_PIN_9 | GPIO_PIN_10;
    g.Mode = GPIO_MODE_AF_PP;
    g.Pull = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_HIGH;
    g.Alternate = GPIO_AF7_USART1;
    HAL_GPIO_Init(GPIOA, &g);
    HAL_NVIC_SetPriority(USART1_IRQn, 5, 0);
    HAL_NVIC_EnableIRQ(USART1_IRQn);
  }
}

void HAL_TIM_Base_MspInit(TIM_HandleTypeDef *htim)
{
  if (htim->Instance == TIM6)
  {
    __HAL_RCC_TIM6_CLK_ENABLE();
    HAL_NVIC_SetPriority(TIM6_DAC_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(TIM6_DAC_IRQn);
  }
  else if (htim->Instance == TIM7)
  {
    __HAL_RCC_TIM7_CLK_ENABLE();
    HAL_NVIC_SetPriority(TIM7_IRQn, 7, 0);
    HAL_NVIC_EnableIRQ(TIM7_IRQn);
  }
}

void MX_USART1_UART_Init(void)
{
  huart1.Instance = USART1;
  huart1.Init.BaudRate = 115200;
  huart1.Init.WordLength = UART_WORDLENGTH_8B;
  huart1.Init.StopBits = UART_STOPBITS_1;
  huart1.Init.Parity = UART_PARITY_NONE;
  huart1.Init.Mode = UART_MODE_TX_RX;
  huart1.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  huart1.Init.OverSampling = UART_OVERSAMPLING_16;
  if (HAL_UART_Init(&huart1) != HAL_OK)
  {
    Error_Handler();
  }
}

/* TIM6: PSC=8399, ARR=9999 @ 84MHz -> 1 Hz (1 s software clock tick) */
void MX_TIM6_Init(void)
{
  htim6.Instance = TIM6;
  htim6.Init.Prescaler = 8399;
  htim6.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim6.Init.Period = 9999;
  htim6.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  if (HAL_TIM_Base_Init(&htim6) != HAL_OK)
  {
    Error_Handler();
  }
}

/* TIM7: PSC=83, ARR=1999 @ 84MHz -> 500 Hz digitron scan */
void MX_TIM7_Init(void)
{
  htim7.Instance = TIM7;
  htim7.Init.Prescaler = 83;
  htim7.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim7.Init.Period = 1999;
  htim7.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  if (HAL_TIM_Base_Init(&htim7) != HAL_OK)
  {
    Error_Handler();
  }
}

void DWT_Init(void)
{
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CYCCNT = 0;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

void delay_us(uint32_t us)
{
  uint32_t start = DWT->CYCCNT;
  while ((DWT->CYCCNT - start) < us * DWT_CYCLES_US) { }
}

/* DHT11 single-wire read on PC13 (open-drain + pull-up), DWT timing. */
uint8_t DHT11_Read(void)
{
  uint8_t data[5] = {0};
  uint32_t t0, us;
  uint8_t i, chk;

  HAL_GPIO_WritePin(DHT_PORT, DHT_PIN, GPIO_PIN_RESET);
  delay_us(20000);
  HAL_GPIO_WritePin(DHT_PORT, DHT_PIN, GPIO_PIN_SET);
  delay_us(30);

  t0 = DWT->CYCCNT;
  while (HAL_GPIO_ReadPin(DHT_PORT, DHT_PIN) == GPIO_PIN_SET)
    if (DWT->CYCCNT - t0 > 300 * DWT_CYCLES_US) return 0;
  t0 = DWT->CYCCNT;
  while (HAL_GPIO_ReadPin(DHT_PORT, DHT_PIN) == GPIO_PIN_RESET)
    if (DWT->CYCCNT - t0 > 300 * DWT_CYCLES_US) return 0;
  t0 = DWT->CYCCNT;
  while (HAL_GPIO_ReadPin(DHT_PORT, DHT_PIN) == GPIO_PIN_SET)
    if (DWT->CYCCNT - t0 > 300 * DWT_CYCLES_US) return 0;

  for (i = 0; i < 40; i++)
  {
    t0 = DWT->CYCCNT;
    while (HAL_GPIO_ReadPin(DHT_PORT, DHT_PIN) == GPIO_PIN_RESET)
      if (DWT->CYCCNT - t0 > 200 * DWT_CYCLES_US) return 0;
    t0 = DWT->CYCCNT;
    while (HAL_GPIO_ReadPin(DHT_PORT, DHT_PIN) == GPIO_PIN_SET)
      if (DWT->CYCCNT - t0 > 200 * DWT_CYCLES_US) return 0;
    us = (DWT->CYCCNT - t0) / DWT_CYCLES_US;
    data[i / 8] <<= 1;
    if (us > 40) data[i / 8] |= 1;
  }

  chk = (uint8_t)(data[0] + data[1] + data[2] + data[3]);
  if (chk != data[4]) return 0;

  humiInt = data[0];
  humiDec = data[1];
  tempInt = data[2] & 0x7F;
  tempDec = data[3];
  return 1;
}

/* ---- telemetry text messages -------------------------------------------- */
static void TX_Line(const char *s)
{
  /* fire-and-forget: a disconnected USB must never block local functions */
  HAL_UART_Transmit(&huart1, (uint8_t *)s, (uint16_t)strlen(s), 20);
}

static void TX_ACK(void)
{
  char s[16];
  int n = snprintf(s, sizeof(s), "ACK,%u\n", ack);
  HAL_UART_Transmit(&huart1, (uint8_t *)s, (uint16_t)n, 20);
}

static void TX_TIME(uint8_t ok)
{
  TX_Line(ok ? "TIME,OK\n" : "TIME,INVALID\n");
}

static void TX_ENV(void)
{
  char s[48];
  int n = snprintf(s, sizeof(s), "ENV,%u,%u.%u,%u.%u,OK\n",
                   envSeq, tempInt, tempDec, humiInt, humiDec);
  HAL_UART_Transmit(&huart1, (uint8_t *)s, (uint16_t)n, 20);
}

static void TX_ERR(void)
{
  TX_Line("ERR,DHT11,3\n");   /* code 3 = read/timeout/checksum failure */
}

/* Validate the 7-byte packet; only a legal packet updates the clock. */
void App_Packet(void)
{
  uint8_t y = packet[0], m = packet[1], d = packet[2], w = packet[3];
  uint8_t hh = packet[4], mm = packet[5], ss = packet[6];
  const uint8_t mdays[13] = {0,31,28,31,30,31,30,31,31,30,31,30,31};
  uint8_t md = mdays[m];
  uint8_t ok;

  if (m == 2 && ((y % 4) == 0)) md = 29;
  ok = (m >= 1 && m <= 12 && d >= 1 && d <= md && w >= 1 && w <= 7 &&
        hh < 24 && mm < 60 && ss < 60);

  if (ok)
  {
    year2 = y; month = m; day = d; week = w;
    hour = hh; minute = mm; second = ss;
  }
  TX_TIME(ok);   /* TIME,OK or TIME,INVALID -> host decides success */
}

/* One received downlink byte. ACK is now TEXT (was a raw counter byte). */
void App_Byte(uint8_t b)
{
  packet[pos++] = b;
  ack++;
  TX_ACK();
  if (pos == 7)
  {
    pos = 0;
    App_Packet();
  }
}

/* PE0/PE1/PE2 -> hour/minute/second +1, debounced, one step per press. */
static void Key_Process(void)
{
  uint8_t cur = 0;
  if (HAL_GPIO_ReadPin(GPIOE, GPIO_PIN_0) == GPIO_PIN_RESET) cur |= 1;
  if (HAL_GPIO_ReadPin(GPIOE, GPIO_PIN_1) == GPIO_PIN_RESET) cur |= 2;
  if (HAL_GPIO_ReadPin(GPIOE, GPIO_PIN_2) == GPIO_PIN_RESET) cur |= 4;

  if (cur != keyPrev)
  {
    keyPrev = cur;
    keyDebounce = 0;
    return;
  }
  if (keyDebounce < KEY_DEBOUNCE_MS)
  {
    keyDebounce++;
    if (keyDebounce == KEY_DEBOUNCE_MS && cur != 0)
    {
      if (cur & 1) hour   = (uint8_t)((hour   + 1) % 24);
      if (cur & 2) minute = (uint8_t)((minute + 1) % 60);
      if (cur & 4) second = (uint8_t)((second + 1) % 60);
    }
  }
}
/* USER CODE END 0 */

int main(void)
{
  /* USER CODE BEGIN 1 */
  char buf[48];
  uint32_t lcdTick, dhtTick, keyTick;
  /* USER CODE END 1 */

  HAL_Init();
  SystemClock_Config();

  MX_GPIO_Init();
  MX_FSMC_Init();
  /* USER CODE BEGIN 2 */
  MX_USART1_UART_Init();
  MX_TIM6_Init();
  MX_TIM7_Init();
  DWT_Init();

  /* DHT11 data pin: open-drain with pull-up, idle high */
  GPIO_InitTypeDef gd = {0};
  HAL_GPIO_WritePin(DHT_PORT, DHT_PIN, GPIO_PIN_SET);
  gd.Pin = DHT_PIN;
  gd.Mode = GPIO_MODE_OUTPUT_OD;
  gd.Pull = GPIO_PULLUP;
  gd.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(DHT_PORT, &gd);

  /* Keys PE0/PE1/PE2: pulled-up inputs, pressed = low */
  GPIO_InitTypeDef gk = {0};
  gk.Pin = GPIO_PIN_0 | GPIO_PIN_1 | GPIO_PIN_2;
  gk.Mode = GPIO_MODE_INPUT;
  gk.Pull = GPIO_PULLUP;
  gk.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOE, &gk);

  HAL_TIM_Base_Start_IT(&htim6);
  HAL_TIM_Base_Start_IT(&htim7);
  HAL_UART_Receive_IT(&huart1, &rxByte, 1);

  LCD_Init();
  LCD_Clear(WHITE);
  LCD_PrintCenter(0, 24, (u8 *)"USART Clock + DHT11 Monitor", BLACK, WHITE, 16, 0);
  LCD_Fill(80, 64, 207, 95, GREEN);
  LCD_ShowString(80, 64, (u8 *)"12:00:00", BLACK, GREEN, 32, 0);
  LCD_PrintCenter(0, 100, (u8 *)"2026-11-28   Saturday", BLACK, WHITE, 16, 0);
  LCD_Fill(0, 116, 320, 240, BLUE);
  LCD_ShowString(8, 120, (u8 *)"Temp: --.- C", WHITE, BLUE, 24, 0);
  LCD_ShowString(8, 144, (u8 *)"Humi: --.- %RH", WHITE, BLUE, 24, 0);
  LCD_ShowString(8, 208, (u8 *)"DHT11: --", WHITE, BLUE, 16, 0);

  lcdTick = HAL_GetTick();
  dhtTick = HAL_GetTick();
  keyTick = HAL_GetTick();
  /* USER CODE END 2 */

  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* 1. drain UART RX queue -> byte handler -> ACK/TIME messages */
    while (rxTail != rxHead)
    {
      uint8_t b = rxq[rxTail++];
      if (rxTail >= RXQ_SIZE) rxTail = 0;
      App_Byte(b);
    }

    /* 2. key scan ~every 5 ms */
    if (HAL_GetTick() - keyTick >= 5)
    {
      keyTick = HAL_GetTick();
      Key_Process();
    }

    /* 3. LCD refresh ~every 200 ms */
    if (HAL_GetTick() - lcdTick >= 200)
    {
      lcdTick = HAL_GetTick();
      sprintf(buf, "%02u:%02u:%02u", hour, minute, second);
      LCD_ShowString(80, 64, (u8 *)buf, BLACK, GREEN, 32, 0);
      sprintf(buf, "20%02u-%02u-%02u   %s", year2, month, day, WeekName[week]);
      LCD_PrintCenter(0, 100, (u8 *)buf, BLACK, WHITE, 16, 0);
    }

    /* 4. DHT11 sample every 2 s; wait >=2 s after power-on */
    if (HAL_GetTick() - dhtTick >= 2000)
    {
      dhtTick = HAL_GetTick();
      if (HAL_GetTick() > 2000)
      {
        dhtOk = DHT11_Read();
        if (dhtOk)
        {
          envSeq++;
          sprintf(buf, "Temp: %2u.%u C", tempInt, tempDec);
          LCD_ShowString(8, 120, (u8 *)buf, WHITE, BLUE, 24, 0);
          sprintf(buf, "Humi: %2u.%u %%RH", humiInt, humiDec);
          LCD_ShowString(8, 144, (u8 *)buf, WHITE, BLUE, 24, 0);
          TX_ENV();
        }
        else
        {
          /* keep the last valid reading on screen, only mark the status */
          TX_ERR();
        }
        LCD_Fill(0, 208, 320, 224, BLUE);
        sprintf(buf, "DHT11: %s", dhtOk ? "OK  " : "ERR ");
        LCD_ShowString(8, 208, (u8 *)buf, WHITE, BLUE, 16, 0);
      }
    }
    HAL_Delay(5);
    /* USER CODE END WHILE */
  }
  /* USER CODE END 3 */
}

void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 4;
  RCC_OscInitStruct.PLL.PLLN = 168;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
  RCC_OscInitStruct.PLL.PLLQ = 4;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_5) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
  if (huart->Instance == USART1)
  {
    uint16_t next = (uint16_t)((rxHead + 1) % RXQ_SIZE);
    if (next != rxTail)
    {
      rxq[rxHead] = rxByte;
      rxHead = next;
    }
    HAL_UART_Receive_IT(&huart1, &rxByte, 1);
  }
}

void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
  if (huart->Instance == USART1)
  {
    HAL_UART_Receive_IT(&huart1, &rxByte, 1);
  }
}

void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
  if (htim->Instance == TIM6)
  {
    second++;
    if (second >= 60) { second = 0; minute++; }
    if (minute >= 60) { minute = 0; hour++; }
    if (hour >= 24)   { hour = 0; }
  }
  else if (htim->Instance == TIM7)
  {
    static uint8_t idx = 0;
    uint8_t d;
    uint8_t dp = 0xFF;
    switch (idx)
    {
      case 0: d = hour / 10;   break;
      case 1: d = hour % 10;   dp = 0x7F; break;
      case 2: d = minute / 10; break;
      case 3: d = minute % 10; dp = 0x7F; break;
      case 4: d = second / 10; break;
      default: d = second % 10; break;
    }
    *SEG_ADDR = (uint16_t)((smgwei[idx] << 8) | (smgduan[d] & dp));
    idx = (uint8_t)((idx + 1) % 6);
  }
}
/* USER CODE END 4 */

void Error_Handler(void)
{
  __disable_irq();
  while (1)
  {
  }
}

#ifdef  USE_FULL_ASSERT
void assert_failed(uint8_t *file, uint32_t line)
{
}
#endif
