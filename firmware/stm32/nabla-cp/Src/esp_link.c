/*
 * Зв'язок STM ↔ ESP. Протокол — в esp_link.h.
 *
 * Приймання: кожен байт викликає переривання USART1, обробник складає байти в рядок,
 *   і коли приходить '\n', позначає рядок готовим. Розбирає його основний цикл (esp_link_poll).
 * Передавання: рядок кладемо в буфер, а переривання «передавач вільний» (TXE) віддає байти по одному,
 *   тож основний цикл не чекає, поки 80 байт підуть по лінії (≈7 мс на 115200).
 */
#include "esp_link.h"
#include "evse.h"
#include "main.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define ESP_TIMEOUT_MS  3000     // без ліміту від ESP довше — заряджати не можна
#define ESP_REQUIRED    1        // 0: стенд без ESP — ліміт не обнуляється, його можна задати з відладчика
#define STATUS_MS       250      // як часто надсилати стан
#define STM_FW_VERSION  "1.1"    // версія цієї прошивки: іде в рядку стану (v=), ESP передає її на сервер

// Змінні з main.c
extern volatile char cp_state;
extern volatile float cp_high, cp_low, car_limit_a, car_amps;
extern volatile char reset_cause;   // W — сторожовий таймер, P — кнопка, O — живлення, S — програмно (main.c)

volatile uint32_t esp_rx_lines;
volatile uint8_t esp_online;

static char rx_buf[64];          // рядок, що зараз приймається
static uint8_t rx_len;
static char rx_line[64];         // готовий рядок для основного циклу
static volatile uint8_t rx_ready;

static char tx_buf[128];         // рядок, що зараз передається
static volatile uint8_t tx_len, tx_pos;

static uint32_t last_limit_ms;

void esp_link_init(void)
{
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_USART1_CLK_ENABLE();

  GPIO_InitTypeDef g = {0};
  g.Pin = GPIO_PIN_9;                       // PA9 = USART1 TX
  g.Mode = GPIO_MODE_AF_PP;
  g.Speed = GPIO_SPEED_FREQ_HIGH;
  HAL_GPIO_Init(GPIOA, &g);
  g.Pin = GPIO_PIN_10;                      // PA10 = USART1 RX
  g.Mode = GPIO_MODE_INPUT;
  g.Pull = GPIO_PULLUP;                     // поки ESP не під'єднаний, лінія не «висить»
  HAL_GPIO_Init(GPIOA, &g);

  // USART1 напряму через регістри (бібліотеки HAL для UART у проєкті нема: CubeMX її не копіював).
  // Швидкість: USART1 тактується від APB2 = 72 МГц; 72 000 000 / 115 200 = 625.
  USART1->BRR = HAL_RCC_GetPCLK2Freq() / 115200;
  USART1->CR2 = 0;                          // 1 стоп-біт
  USART1->CR3 = 0;                          // без апаратного керування потоком
  USART1->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE   // увімкнути, передавач, приймач; 8 біт, без парності
              | USART_CR1_RXNEIE;                            // переривання на кожен прийнятий байт
  HAL_NVIC_SetPriority(USART1_IRQn, 1, 0);  // нижче за АЦП (0): вимір CP важливіший
  HAL_NVIC_EnableIRQ(USART1_IRQn);
}

// Обробник переривання USART1 (у stm32f1xx_it.c його нема, бо CubeMX про USART1 не знає).
void USART1_IRQHandler(void)
{
  uint32_t sr = USART1->SR;

  if (sr & (USART_SR_RXNE | USART_SR_ORE)) {          // прийшов байт (або попередній затерся)
    char ch = (char)USART1->DR;                       // читання DR скидає RXNE і ORE
    if (ch == '\n' || ch == '\r') {
      if (rx_len > 0 && !rx_ready) {                  // готовий рядок ще не розібрали — новий пропускаємо
        memcpy(rx_line, rx_buf, rx_len);
        rx_line[rx_len] = 0;
        rx_ready = 1;
      }
      rx_len = 0;
    } else if (rx_len < sizeof(rx_buf) - 1) {
      rx_buf[rx_len++] = ch;
    } else {
      rx_len = 0;                                     // задовгий рядок — сміття, починаємо заново
    }
  }

  if ((USART1->CR1 & USART_CR1_TXEIE) && (sr & USART_SR_TXE)) {   // передавач вільний
    if (tx_pos < tx_len) USART1->DR = (uint8_t)tx_buf[tx_pos++];
    else USART1->CR1 &= ~USART_CR1_TXEIE;            // усе передали
  }
}

static void send_line(const char *s)
{
  if (USART1->CR1 & USART_CR1_TXEIE) return;          // попередній рядок ще йде — цей пропустимо
  size_t n = strlen(s);
  if (n > sizeof(tx_buf)) n = sizeof(tx_buf);
  memcpy(tx_buf, s, n);
  tx_len = (uint8_t)n;
  tx_pos = 0;
  USART1->CR1 |= USART_CR1_TXEIE;                     // далі байти віддає переривання
}

// Число з плаваючою комою → ціле, помножене на k (printf з float у прошивці не вмикаємо: він великий)
static int fx(float v, float k) { return (int)(v * k + (v >= 0 ? 0.5f : -0.5f)); }

void esp_link_poll(void)
{
  uint32_t now = HAL_GetTick();

  // 1. Розібрати рядок від ESP
  if (rx_ready) {
    esp_rx_lines++;
    if (rx_line[0] == 'L' && rx_line[1] == ' ') {     // "L 160" — ліміт, А×10
      long v = strtol(rx_line + 2, NULL, 10);
      if (v < 0) v = 0;
      if (v > 800) v = 800;                           // більше 80 А стандарт не передбачає
      car_limit_a = v / 10.0f;
      last_limit_ms = now;
    }
    rx_ready = 0;
  }

  // 2. Давно нема ліміту — ESP зник або завис: заряджання не дозволяємо
  esp_online = (now - last_limit_ms) < ESP_TIMEOUT_MS && last_limit_ms != 0;
#if ESP_REQUIRED
  if (!esp_online) car_limit_a = 0.0f;
#endif

  // 3. Стан для ESP
  static uint32_t last_status_ms;
  if (now - last_status_ms >= STATUS_MS) {
    last_status_ms = now;
    char s[128];
    snprintf(s, sizeof s, "S c=%c e=%c p=%d ea=%d ca=%d lim=%d vh=%d vl=%d eh=%d el=%d r=%c v=" STM_FW_VERSION "\n",
             cp_state, evse_sim, evse_pwm, fx(evse_amps, 10), fx(car_amps, 10), fx(car_limit_a, 10),
             fx(cp_high, 100), fx(cp_low, 100), fx(evse_high, 100), fx(evse_low, 100), reset_cause);
    send_line(s);
  }
}
