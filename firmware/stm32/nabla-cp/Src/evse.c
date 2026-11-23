/*
 * Бік зарядної станції (CP_EVSE). Опис — в evse.h.
 *
 * Схема на CP-платі:
 *   CP_EVSE (J3.2) ── R20 100k ──┬── R21 24k ── +3V3        (той самий дільник, що й на боці авто)
 *                                ├── R22 30k ── GND
 *                                └── R23 1k ── CP_EVSE_MEAS → PA1 (ADC2 IN1) і PA6 (TIM3 CH1)
 *   CP_EVSE ──►|── D4 ──┬── R14 2,7k ── Q1 ── GND   (Q1: затвор від PB0 = SIM_B)
 *                       └── R15 1,3k ── Q2 ── GND   (Q2: затвор від PB1 = SIM_C)
 */
#include "evse.h"
#include "main.h"

volatile float evse_high, evse_low;
volatile uint8_t evse_present, evse_pwm;
volatile uint16_t evse_period_us, evse_high_us;
volatile float evse_duty, evse_amps;
volatile char evse_sim = 'A';

static ADC_HandleTypeDef hadc2;
static TIM_HandleTypeDef htim3;
static uint32_t last_period_ms;          // коли останній раз бачили повний період ШІМ

#define EVSE_PRESENT_MIN  4.5f           // В: вище — станція є (без станції вхід «висить» на ≈1,8 В)
#define PWM_TIMEOUT_MS    50             // скільки мс без періодів = ШІМ нема

void evse_init(void)
{
  // Тактування блоків і ніжки. CubeMX про ADC2 і TIM3 не знає, тому вмикаємо самі.
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_ADC2_CLK_ENABLE();
  __HAL_RCC_TIM3_CLK_ENABLE();

  GPIO_InitTypeDef g = {0};
  g.Pin = GPIO_PIN_1;                     // PA1 → ADC2 IN1
  g.Mode = GPIO_MODE_ANALOG;
  HAL_GPIO_Init(GPIOA, &g);
  g.Pin = GPIO_PIN_6;                     // PA6 → TIM3 CH1 (вхід)
  g.Mode = GPIO_MODE_INPUT;
  g.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(GPIOA, &g);

  // TIM3: 72 МГц / 72 = 1 МГц → один тик = 1 мкс, рахує до 65535.
  // PWM input: на кожному фронті вгору (−12 → +12 В) лічильник скидається в 0,
  //   CCR1 запам'ятовує значення лічильника на фронті вгору   = період, мкс;
  //   CCR2 запам'ятовує значення на фронті вниз (+12 → −12 В) = тривалість +12 В, мкс.
  htim3.Instance = TIM3;
  htim3.Init.Prescaler = 71;
  htim3.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim3.Init.Period = 0xFFFF;
  htim3.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim3.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  if (HAL_TIM_IC_Init(&htim3) != HAL_OK) Error_Handler();

  TIM_IC_InitTypeDef ic = {0};
  ic.ICPolarity = TIM_INPUTCHANNELPOLARITY_RISING;   // CH1: фронт вгору
  ic.ICSelection = TIM_ICSELECTION_DIRECTTI;         // зі своєї ніжки (TI1)
  ic.ICPrescaler = TIM_ICPSC_DIV1;
  ic.ICFilter = 15;                                  // фільтр завад: сигнал має триматися ≈3,5 мкс
  if (HAL_TIM_IC_ConfigChannel(&htim3, &ic, TIM_CHANNEL_1) != HAL_OK) Error_Handler();
  ic.ICPolarity = TIM_INPUTCHANNELPOLARITY_FALLING;  // CH2: фронт вниз
  ic.ICSelection = TIM_ICSELECTION_INDIRECTTI;       // з тієї самої ніжки TI1
  if (HAL_TIM_IC_ConfigChannel(&htim3, &ic, TIM_CHANNEL_2) != HAL_OK) Error_Handler();

  TIM_SlaveConfigTypeDef sl = {0};
  sl.SlaveMode = TIM_SLAVEMODE_RESET;                // фронт вгору скидає лічильник
  sl.InputTrigger = TIM_TS_TI1FP1;
  sl.TriggerPolarity = TIM_INPUTCHANNELPOLARITY_RISING;
  sl.TriggerFilter = 15;
  if (HAL_TIM_SlaveConfigSynchro(&htim3, &sl) != HAL_OK) Error_Handler();

  HAL_TIM_IC_Start(&htim3, TIM_CHANNEL_1);
  HAL_TIM_IC_Start(&htim3, TIM_CHANNEL_2);

  // ADC2: міряє безперервно, коли запустимо; без переривань, результат читаємо самі.
  hadc2.Instance = ADC2;
  hadc2.Init.ScanConvMode = ADC_SCAN_DISABLE;
  hadc2.Init.ContinuousConvMode = ENABLE;
  hadc2.Init.DiscontinuousConvMode = DISABLE;
  hadc2.Init.ExternalTrigConv = ADC_SOFTWARE_START;
  hadc2.Init.DataAlign = ADC_DATAALIGN_RIGHT;
  hadc2.Init.NbrOfConversion = 1;
  if (HAL_ADC_Init(&hadc2) != HAL_OK) Error_Handler();

  ADC_ChannelConfTypeDef ch = {0};
  ch.Channel = ADC_CHANNEL_1;                        // PA1
  ch.Rank = ADC_REGULAR_RANK_1;
  ch.SamplingTime = ADC_SAMPLETIME_28CYCLES_5;       // один вимір ≈3,4 мкс
  if (HAL_ADC_ConfigChannel(&hadc2, &ch) != HAL_OK) Error_Handler();
  HAL_ADCEx_Calibration_Start(&hadc2);

  evse_set_sim('A');
}

/*
 * Струм за заповненням ШІМ станції (IEC 61851-1, додаток A).
 * 5 % — «цифровий зв'язок» (ISO 15118), ми його не підтримуємо, тож це «заряджати не можна».
 */
static float duty_to_amps(float d)
{
  if (d < 8.0f)   return 0.0f;
  if (d < 10.0f)  return 6.0f;
  if (d <= 85.0f) return d * 0.6f;
  if (d <= 96.0f) return (d - 64.0f) * 2.5f;
  return 0.0f;
}

// Рівні: ≈600 вимірів підряд за ≈2 мс (два періоди ШІМ), беремо найбільший і найменший.
static void measure_levels(void)
{
  uint16_t mn = 4095, mx = 0;
  HAL_ADC_Start(&hadc2);
  for (int i = 0; i < 600; i++) {
    uint32_t guard = 2000;
    while (!(ADC2->SR & ADC_SR_EOC) && --guard) {}   // чекаємо наступний вимір (з запобіжником)
    uint16_t r = (uint16_t)ADC2->DR;                  // читання DR скидає прапорець EOC
    if (r < mn) mn = r;
    if (r > mx) mx = r;
  }
  HAL_ADC_Stop(&hadc2);
  evse_high = cp_volts(mx);
  evse_low = cp_volts(mn);
  evse_present = evse_high > EVSE_PRESENT_MIN;
}

// ШІМ: якщо з минулого разу таймер захопив новий повний період — беремо його.
static void measure_pwm(void)
{
  uint32_t now = HAL_GetTick();
  if (TIM3->SR & TIM_SR_CC1IF) {                     // був фронт вгору, CCR1 оновився
    uint16_t per = (uint16_t)TIM3->CCR1;             // читання CCR1 скидає CC1IF
    uint16_t hi = (uint16_t)TIM3->CCR2;
    if (per > 900 && per < 1100 && hi < per) {       // 1 кГц ±10 %, інакше це завада
      evse_period_us = per;
      evse_high_us = hi;
      evse_duty = hi * 100.0f / per;
      last_period_ms = now;
    }
  }
  evse_pwm = (now - last_period_ms) < PWM_TIMEOUT_MS;
  if (!evse_pwm) evse_duty = 0.0f;
  evse_amps = evse_pwm ? duty_to_amps(evse_duty) : 0.0f;
}

void evse_poll(void)
{
  measure_levels();
  measure_pwm();
}

void evse_set_sim(char s)
{
  evse_sim = s;
  HAL_GPIO_WritePin(GPIOB, GPIO_PIN_0, (s == 'B' || s == 'C') ? GPIO_PIN_SET : GPIO_PIN_RESET); // 2,7 кОм
  HAL_GPIO_WritePin(GPIOB, GPIO_PIN_1, (s == 'C') ? GPIO_PIN_SET : GPIO_PIN_RESET);             // + 1,3 кОм
}
