/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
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
/*
 * NablaHomeLV, плата CP: генератор сигналу CP до авто і визначення стану авто.
 *
 * Як це працює (докладно — в коментарях нижче):
 *  - TIM1 рахує 0…999 мкс по колу (1 кГц).
 *    CH1 → PA8 → операційник → CP. PA8 = 0 дає +12 В, PA8 = 1 дає −12 В.
 *    CCR1 = скільки мікросекунд на початку періоду на CP +12 В.
 *  - CH3 і CH4 нікуди не виходять: це «будильники» для АЦП.
 *    CH3 запускає вимір посередині верхньої (+12 В) частини періоду,
 *    CH4 — посередині нижньої (−12 В) частини.
 *  - АЦП (PA0 = CP_CAR_ADC) складає результати в cp_raw / cp_raw_low у перериваннях.
 *  - Основний цикл кожні 20 мс перераховує їх у вольти, визначає стан A/B/C/D/E,
 *    вмикає ШІМ, коли авто є, і перевіряє діод авто (стан F — помилка).
 *
 * Захисти:
 *  - з першої інструкції PA8 = 0 (CP = +12 В, стан A) і ключі імітатора вимкнені — поки решта ще не налаштована;
 *  - сторожовий таймер IWDG (~1 с): основний цикл його «годує» лише тоді, коли АЦП живий;
 *    завис цикл, таймер чи АЦП → перезапуск (причина — у reset_cause);
 *  - будь-яка аварія (Error_Handler, HardFault …) → safety_stop(): CP = +12 В, станції — A, далі перезапуск від IWDG;
 *  - ESP мовчить > 3 с → ліміт 0 (esp_link.c); станція зняла ШІМ → авто без ШІМ (bridge()).
 * Захисту від витоку струму (RCD) у прошивці нема — він апаратний, у зарядці / щитку.
 */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "adc.h"
#include "tim.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "evse.h"
#include "esp_link.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
#define PWM_PERIOD   1000    // період ШІМ у тиках таймера (мкс) = Counter Period + 1
#define MIN_AMPS     6.0f    // менше 6 А стандарт не дозволяє: тоді заряджання нема

// Межі станів за верхнім рівнем CP, В (номінали: A 12, B 9, C 6, D 3, E 0)
#define CP_A_MIN     10.0f   // вище — A: авто не підключене
#define CP_B_MIN     7.5f    // B: авто підключене, не просить заряд
#define CP_C_MIN     4.5f    // C: авто просить заряд
#define CP_D_MIN     1.5f    // D: просить заряд з вентиляцією; нижче — E: CP замкнутий на землю

#define CP_LOW_MAX   (-10.5f) // нижній рівень має бути ≈ −12 В; вище — діода в авто нема (стан F)
#define FAULT_MS     3000     // скільки тримати стан F перед новою спробою, мс
#define WDG_HOLD_MS     30000   // після перезапуску від сторожового таймера: стільки мс авто без ШІМ
#define WDG_MAX_RESETS  3       // стільки перезапусків поспіль → заряджання заблоковане до вимкнення живлення / Reset
#define WDG_STABLE_MS   300000  // стільки мс без перезапуску → лічильник перезапусків обнуляється

// Що робить бік станції:
//  0 — самоперевірка: перемичка J3.1 (CP_CAR) → J3.2 (CP_EVSE), макетку від'єднати.
//      Наш генератор CP грає станцію, ключі SIM_B/SIM_C — авто; імітатор сам іде A → B → C кожні 5 с.
//  1 — ручний: станція на J3.2, імітатором керує змінна sim_cmd з відладчика.
//  2 — посередник: станція на J3.2, авто (або макетка) на J3.1; плата сама передає стан і струм.
#define EVSE_MODE    2
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */
// volatile: ці змінні пише переривання або читає відладчик (Live Expressions),
// тож компілятор не повинен «запам'ятовувати» їх у регістрах.
volatile uint16_t cp_raw;       // АЦП посередині верхньої (+12 В) частини періоду, 0…4095
volatile uint16_t cp_raw_low;   // АЦП посередині нижньої (−12 В) частини періоду
volatile float cp_high;         // верхній рівень CP, В
volatile float cp_low;          // нижній рівень CP, В (оновлюється лише коли є ШІМ)
volatile char cp_state = 'A';   // A/B/C/D/E — за рівнем; F — помилка (нема діода)
volatile char sim_cmd = 'A';    // режим 1: що показати станції (з відладчика): 65 = A, 66 = B, 67 = C
volatile float car_limit_a = 0.0f;  // ліміт струму для авто, А; задає ESP (esp_link.c), без ESP — 0
volatile float car_amps;        // скільки струму зараз пропонуємо авто, А (0 — ШІМ нема)

volatile char reset_cause = '?';    // чому стартували: W — сторожовий таймер, P — кнопка/відладчик, O — живлення, S — програмно
volatile uint8_t wdg_test;          // 1 з відладчика → імітація зависання (перевірка IWDG)
volatile uint16_t wdg_resets;       // перезапусків від IWDG поспіль (зберігається в BKP->DR1, переживає скидання)
volatile uint8_t wdg_lockout;       // 1 — заряджання заблоковане: забагато перезапусків поспіль
volatile uint32_t adc_ticks;       // лічильник вимірів АЦП (обидва колбеки): росте — значить таймер і АЦП працюють

static uint16_t pwm = PWM_PERIOD;  // поточне CCR1: 1000 = постійні +12 В, 267 = 16 А, 0 = постійні −12 В
static uint16_t offer = PWM_PERIOD; // CCR1, яке дати авто в станах B/C (рахує bridge())
static const float VDD = 3.17f;     // виміряне +3V3: від нього живляться АЦП і дільник (R9)
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */
static void cp_extra_init(void);
static void set_cp(char s);
static void apply_pwm(uint16_t ticks);
static void bridge(void);
static void safe_pins_early(void);
static void watchdog_start(void);
static void wdg_resets_update(void);
static uint8_t charge_allowed(void);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */
/*
 * Число АЦП → напруга на CP.
 * Вузол дільника з'єднаний з CP через R8 100k, з +3V3 через R9 24k, з GND через R10 30k.
 * Сума струмів у вузол = 0:  (U_CP − v)/100 + (VDD − v)/24 − v/30 = 0  (опори в кОм)
 * Звідси:  U_CP = v·100·(1/100 + 1/24 + 1/30) − VDD·100/24 = v·8,5 − VDD·4,1667
 */
float cp_volts(uint16_t raw)              // не static: її використовує й evse.c
{
  float v = raw * VDD / 4095.0f;        // напруга на ніжці PA0
  return v * 8.5f - VDD * 4.1667f;      // напруга на CP
}
/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */
  safe_pins_early();                        // CP = +12 В і ключі імітатора вимкнені — ще до HAL і тактування
  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_TIM1_Init();
  MX_ADC1_Init();
  /* USER CODE BEGIN 2 */
  cp_extra_init();                          // CH4 таймера і інжектований канал АЦП (їх нема в .ioc)
  HAL_ADCEx_Calibration_Start(&hadc1);      // самокалібрування АЦП, один раз після старту
  set_cp('A');                              // CCR1/CCR2/CCR4 для стану A: постійні +12 В

  HAL_ADC_Start_IT(&hadc1);                 // регулярна група: чекає CH3, після виміру — переривання
  HAL_ADCEx_InjectedStart_IT(&hadc1);       // інжектована група: чекає CH4
  HAL_TIM_PWM_Start(&htim1, TIM_CHANNEL_1); // сигнал на PA8 → CP
  HAL_TIM_PWM_Start(&htim1, TIM_CHANNEL_3); // «будильник» АЦП: верхня частина (CH3, бо вихід CH2 — це PA9, там UART)
  HAL_TIM_PWM_Start(&htim1, TIM_CHANNEL_4); // «будильник» АЦП: нижня частина

  evse_init();                              // бік станції: ADC2, TIM3, ключі імітатора (evse.c)
  esp_link_init();                          // зв'язок з ESP: USART1 на PA9/PA10 (esp_link.c)
  wdg_resets_update();                      // скільки разів поспіль нас перезапускав IWDG (до запуску IWDG)
  watchdog_start();                         // останнім: усе вже налаштоване, далі цикл має «годувати» його
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
    HAL_Delay(20);                          // цикл 50 разів на секунду

    cp_high = cp_volts(cp_raw);
    cp_low  = cp_volts(cp_raw_low);

    // static усередині функції: значення зберігається між проходами циклу
    static char last = 'A';                 // стан за останнім виміром
    static int same = 0;                    // скільки разів поспіль він повторився
    static int pwm_on = 0;                  // скільки проходів поспіль увімкнений ШІМ
    static uint32_t fault_until = 0;        // до якого моменту (мс від старту) тримати F

    if (cp_state == 'F') {
      // Помилка: на CP постійні −12 В. Чекаємо і пробуємо знову з чистого стану A.
      if (HAL_GetTick() >= fault_until) {
        set_cp('A');
        same = 0;
        pwm_on = 0;
      }
    } else {
      // 1. Стан за верхнім рівнем
      char s = cp_high > CP_A_MIN ? 'A'
             : cp_high > CP_B_MIN ? 'B'
             : cp_high > CP_C_MIN ? 'C'
             : cp_high > CP_D_MIN ? 'D'
             :                      'E';

      // 2. Фільтр: новий стан приймаємо лише після 5 однакових вимірів поспіль (≈100 мс)
      if (s == last) { if (same < 5) same++; } else { last = s; same = 0; }
      if (same == 5 && s != cp_state) set_cp(s);

      // 3. Перевірка діода: коли ШІМ іде вже ≥100 мс, низ має бути ≈ −12 В
      pwm_on = (pwm < PWM_PERIOD) ? pwm_on + 1 : 0;
      if (pwm_on > 5 && cp_low > CP_LOW_MAX) {
        set_cp('F');
        fault_until = HAL_GetTick() + FAULT_MS;
      }
    }

    // Бік станції: рівні, ШІМ, дозволений струм (≈2 мс)
    evse_poll();
    esp_link_poll();                        // рядки від ESP (ліміт) і стан для ESP
#if EVSE_MODE == 0
    static uint32_t sim_t = 0;
    static int sim_k = 0;
    if (HAL_GetTick() - sim_t >= 5000) {
      sim_t = HAL_GetTick();
      sim_k = (sim_k + 1) % 3;
      evse_set_sim("ABC"[sim_k]);           // A → B → C → A …
    }
#elif EVSE_MODE == 1
    // Ручне керування: змінили sim_cmd у відладчику → перемикаємо ключі імітатора
    if (sim_cmd != evse_sim && (sim_cmd == 'A' || sim_cmd == 'B' || sim_cmd == 'C'))
      evse_set_sim(sim_cmd);
#else
    bridge();                               // посередник між станцією і авто
#endif

    // Світлодіод PC13 (горить, коли на ніжці 0): C — горить, F — швидко блимає, інакше не горить
    GPIO_PinState led = GPIO_PIN_SET;
    if (cp_state == 'C') led = GPIO_PIN_RESET;
    if (cp_state == 'F') led = (HAL_GetTick() / 100) % 2 ? GPIO_PIN_RESET : GPIO_PIN_SET;
    if (wdg_lockout)      led = (HAL_GetTick() / 1000) % 2 ? GPIO_PIN_RESET : GPIO_PIN_SET;   // повільно — заблоковано
    HAL_GPIO_WritePin(GPIOC, GPIO_PIN_13, led);

    // Перевірка сторожового таймера: записати wdg_test = 1 у Live Expressions → цикл «зависає» → за ~1 с перезапуск,
    // після нього reset_cause = 'W' (87).
    while (wdg_test) { }

    // Сторожовий таймер: «годуємо» лише коли з минулого проходу АЦП щось виміряв.
    // Завис цикл або зупинився TIM1/АЦП (виміри CP застаріли) → за ~1 с перезапуск.
    static uint32_t last_adc_ticks;
    if (adc_ticks != last_adc_ticks) {
      last_adc_ticks = adc_ticks;
      IWDG->KR = 0xAAAA;
    }
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};
  RCC_PeriphCLKInitTypeDef PeriphClkInit = {0};

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_ON;
  RCC_OscInitStruct.HSEPredivValue = RCC_HSE_PREDIV_DIV1;
  RCC_OscInitStruct.HSIState = RCC_HSI_ON;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLMUL = RCC_PLL_MUL9;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV2;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV1;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
  {
    Error_Handler();
  }
  PeriphClkInit.PeriphClockSelection = RCC_PERIPHCLK_ADC;
  PeriphClkInit.AdcClockSelection = RCC_ADCPCLK2_DIV6;
  if (HAL_RCCEx_PeriphCLKConfig(&PeriphClkInit) != HAL_OK)
  {
    Error_Handler();
  }
}

/* USER CODE BEGIN 4 */
/*
 * Канал 4 таймера і інжектована група АЦП для виміру нижньої частини періоду.
 * Їх налаштовано тут, а не в CubeMX, тож у .ioc їх не видно, і генерація їх не зітре.
 */
static void cp_extra_init(void)
{
  // TIM1 CH4 без виходу на ніжку: у режимі PWM mode 2 дає фронт, коли лічильник доходить до CCR4.
  // Цей фронт запускає інжектовану групу АЦП.
  TIM_OC_InitTypeDef oc = {0};
  oc.OCMode = TIM_OCMODE_PWM2;
  oc.Pulse = PWM_PERIOD;                    // 1000: лічильник сюди не доходить → не міряти
  oc.OCPolarity = TIM_OCPOLARITY_HIGH;
  oc.OCNPolarity = TIM_OCNPOLARITY_HIGH;
  oc.OCFastMode = TIM_OCFAST_DISABLE;
  oc.OCIdleState = TIM_OCIDLESTATE_RESET;
  oc.OCNIdleState = TIM_OCNIDLESTATE_RESET;
  if (HAL_TIM_PWM_ConfigChannel(&htim1, &oc, TIM_CHANNEL_4) != HAL_OK) Error_Handler();

  // Інжектована група: окрема «черга» АЦП зі своїм запуском (TIM1 CC4) і своїм результатом.
  // Той самий вхід PA0 (канал 0), що й регулярна група, яка міряє верх.
  ADC_InjectionConfTypeDef inj = {0};
  inj.InjectedChannel = ADC_CHANNEL_0;
  inj.InjectedRank = ADC_INJECTED_RANK_1;
  inj.InjectedSamplingTime = ADC_SAMPLETIME_28CYCLES_5;
  inj.InjectedOffset = 0;
  inj.InjectedNbrOfConversion = 1;
  inj.InjectedDiscontinuousConvMode = DISABLE;
  inj.AutoInjectedConv = DISABLE;
  inj.ExternalTrigInjecConv = ADC_EXTERNALTRIGINJECCONV_T1_CC4;
  if (HAL_ADCEx_InjectedConfigChannel(&hadc1, &inj) != HAL_OK) Error_Handler();
}

/*
 * Перейти в стан s: виставити сигнал CP і моменти вимірів.
 * Нові значення таймер бере з наступного періоду, тож поточний період не ламається.
 */
static void set_cp(char s)
{
  cp_state = s;
  if (s == 'B' || s == 'C') apply_pwm(offer);         // авто є → стільки, скільки дозволяє bridge()
  else if (s == 'F')        apply_pwm(0);             // помилка → постійні −12 В
  else                      apply_pwm(PWM_PERIOD);    // A, D, E → постійні +12 В, заряджання нема
}

// Виставити сигнал CP до авто: ticks мкс +12 В на початку кожного періоду, і моменти вимірів.
static void apply_pwm(uint16_t ticks)
{
  pwm = ticks;
  __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_1, pwm);                       // скільки мкс +12 В
  __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_3, pwm / 2);                   // вимір посередині +12 В
  __HAL_TIM_SET_COMPARE(&htim1, TIM_CHANNEL_4, (pwm + PWM_PERIOD) / 2);    // вимір посередині −12 В
}

// Струм → заповнення ШІМ (IEC 61851-1): до 51 А — А / 0,6 %, від 51 до 80 А — А / 2,5 + 64 %.
static uint16_t amps_to_ticks(float a)
{
  float duty = (a <= 51.0f) ? a / 0.6f : a / 2.5f + 64.0f;   // %
  return (uint16_t)(duty * PWM_PERIOD / 100.0f + 0.5f);
}

/*
 * Посередник між станцією (J3.2) і авто (J3.1), викликається кожні ≈20 мс.
 *  1. Станції показуємо стан авто: A → A, B/D → B, C → C (але C — лише коли станція вже дозволяє струм).
 *     E (замикання) і F (нема діода) → A: станція не бачить авто й не вмикає реле.
 *  2. Авто пропонуємо менший зі струмів: від станції і наш ліміт car_limit_a.
 *     Станція без ШІМ (ще не готова або заборонила) → авто без ШІМ: «зачекай».
 */
static void bridge(void)
{
  // 1. Скільки струму запропонувати авто
  float a = 0.0f;
  if (evse_present && evse_pwm) a = (evse_amps < car_limit_a) ? evse_amps : car_limit_a;
  if (a < MIN_AMPS) a = 0.0f;
  if (!charge_allowed()) a = 0.0f;         // після перезапуску від IWDG — пауза / блокування
  car_amps = a;
  offer = (a > 0.0f) ? amps_to_ticks(a) : PWM_PERIOD;

  // 2. Що показати станції. C — лише коли ми самі дозволяємо авто струм (a > 0):
  //    якщо ESP заборонив або зник, станція бачить B і розмикає реле.
  char want = 'A';
  if (evse_present) {
    if (cp_state == 'B' || cp_state == 'D') want = 'B';
    else if (cp_state == 'C') want = (a > 0.0f) ? 'C' : 'B';
  }
  if (want != evse_sim) evse_set_sim(want);

  // Авто в B/C — оновити ШІМ, якщо змінився більше ніж на 0,3 % (дрібне тремтіння вимірів не чіпаємо)
  if ((cp_state == 'B' || cp_state == 'C') && (pwm > offer ? pwm - offer : offer - pwm) >= 3)
    apply_pwm(offer);
}

// АЦП закінчив вимір від CH3 (верх). Викликається з переривання ADC1_2_IRQHandler.
void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *hadc)
{
  cp_raw = HAL_ADC_GetValue(hadc);
  adc_ticks++;
}

// АЦП закінчив вимір від CH4 (низ).
// Хоч один із двох вимірів іде завжди: у стані A (CCR1 = 1000) немає нижнього, у стані F (CCR1 = 0) — верхнього.
void HAL_ADCEx_InjectedConvCpltCallback(ADC_HandleTypeDef *hadc)
{
  cp_raw_low = HAL_ADCEx_InjectedGetValue(hadc, ADC_INJECTED_RANK_1);
  adc_ticks++;
}

/*
 * Перші інструкції після скидання: ще немає ні HAL, ні тактування 72 МГц, усі ніжки — входи «в повітрі».
 * PA8 «в повітрі» дає на CP ≈2,4 В (на v1 R13 слабкий) — це не безпечний стан. Тож одразу:
 *  - PA8 = вихід 0 → операційник дає на CP +12 В (стан A: заряджання не дозволене);
 *  - PB0/PB1 (ключі імітатора) = вихід 0 → станція бачить A і не вмикає реле.
 * Потім MX_TIM1_Init переведе PA8 на таймер, а MX_GPIO_Init/evse_init — ключі, з тими самими рівнями.
 * Тут же запам'ятовуємо причину старту (прапорці в RCC->CSR) і стираємо їх.
 */
static void safe_pins_early(void)
{
  RCC->APB2ENR |= RCC_APB2ENR_IOPAEN | RCC_APB2ENR_IOPBEN;
  GPIOA->BRR = GPIO_PIN_8;                                  // спершу рівень 0, потім вмикаємо вихід
  GPIOA->CRH = (GPIOA->CRH & ~0x0000000FU) | 0x00000002U;   // PA8: вихід push-pull 2 МГц
  GPIOB->BRR = GPIO_PIN_0 | GPIO_PIN_1;
  GPIOB->CRL = (GPIOB->CRL & ~0x000000FFU) | 0x00000022U;   // PB0, PB1: вихід push-pull 2 МГц

  uint32_t csr = RCC->CSR;
  reset_cause = (csr & RCC_CSR_IWDGRSTF) ? 'W'
              : (csr & RCC_CSR_SFTRSTF)  ? 'S'
              : (csr & RCC_CSR_PORRSTF)  ? 'O'
              : (csr & RCC_CSR_PINRSTF)  ? 'P' : '?';
  RCC->CSR |= RCC_CSR_RMVF;
}

/*
 * Незалежний сторожовий таймер (IWDG): тактується окремим LSI ≈40 кГц (30…60 кГц, неточний).
 * /64 → ≈625 Гц, перезавантаження 625 → ≈1 с (0,67…1,3 с). Основний цикл проходить за ≈25…75 мс.
 * Увімкнений IWDG вимкнути неможливо до наступного скидання.
 * DBG_IWDG_STOP: поки відладчик тримає ядро на паузі (брейкпойнт), таймер теж стоїть — інакше перезапуск.
 */
static void watchdog_start(void)
{
  DBGMCU->CR |= DBGMCU_CR_DBG_IWDG_STOP;
  IWDG->KR = 0xCCCC;          // запуск
  IWDG->KR = 0x5555;          // дозволити запис PR/RLR
  IWDG->PR = 4;               // дільник /64
  IWDG->RLR = 625;
  while (IWDG->SR) { }        // дочекатися, поки нові PR/RLR потраплять у домен LSI
  IWDG->KR = 0xAAAA;          // перше «годування»
}

/*
 * Аварійна зупинка: викликається з Error_Handler і обробників збоїв (stm32f1xx_it.c), назад не повертається.
 * Працює навіть коли таймер не налаштований: PA8 повертається з таймера на звичайний вихід 0.
 * Далі нескінченний цикл → IWDG (якщо вже запущений) перезапустить плату за ~1 с.
 */
void safety_stop(void)
{
  __disable_irq();
  GPIOB->BRR = GPIO_PIN_0 | GPIO_PIN_1;                     // станції — A: реле розмикається
  GPIOA->BRR = GPIO_PIN_8;
  GPIOA->CRH = (GPIOA->CRH & ~0x0000000FU) | 0x00000002U;   // PA8: вихід 0 → CP = +12 В
  while (1) { }
}

/*
 * Захист від перезапусків по колу. Якщо збій повторюється, IWDG перезапускав би плату щосекунди,
 * і реле станції (та контактор авто) клацали б так само часто.
 * Лічильник перезапусків живе в резервному регістрі BKP->DR1: він переживає скидання,
 * а при вимкненні живлення обнуляється (на Blue Pill VBAT з'єднаний з +3V3).
 *  - перезапуск від IWDG → лічильник +1, WDG_HOLD_MS авто без ШІМ;
 *  - WDG_MAX_RESETS поспіль → заряджання заблоковане до вимкнення живлення або кнопки Reset (PC13 блимає повільно);
 *  - будь-який інший старт (живлення, кнопка, відладчик) → лічильник 0;
 *  - WDG_STABLE_MS роботи без перезапусків → лічильник 0 (рідкі поодинокі збої не накопичуються).
 */
static void wdg_resets_update(void)
{
  RCC->APB1ENR |= RCC_APB1ENR_PWREN | RCC_APB1ENR_BKPEN;
  PWR->CR |= PWR_CR_DBP;                    // дозволити запис у резервний домен
  uint16_t n = (reset_cause == 'W') ? (uint16_t)(BKP->DR1 + 1) : 0;
  BKP->DR1 = n;
  wdg_resets = n;
  wdg_lockout = (n >= WDG_MAX_RESETS);
}

// Чи можна зараз давати авто струм з погляду захисту від перезапусків.
static uint8_t charge_allowed(void)
{
  uint32_t t = HAL_GetTick();
  if (wdg_resets && t >= WDG_STABLE_MS && !wdg_lockout) {   // довго працюємо без збоїв — забути минулі
    wdg_resets = 0;
    BKP->DR1 = 0;
  }
  if (wdg_lockout) return 0;
  if (wdg_resets && t < WDG_HOLD_MS) return 0;
  return 1;
}
/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  safety_stop();             // CP = +12 В, станції — A; далі перезапуск від IWDG
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
