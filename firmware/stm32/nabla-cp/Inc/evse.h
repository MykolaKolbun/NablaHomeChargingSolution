/*
 * Бік зарядної станції (CP_EVSE): що каже станція і що ми їй показуємо.
 *
 *  - Рівні сигналу станції міряє ADC2 на PA1 (CP_EVSE_MEAS): серія вимірів ≈2 мс, мінімум і максимум.
 *  - ШІМ станції (період і тривалість +12 В) міряє TIM3 на PA6 у режимі PWM input.
 *    Із заповнення виходить струм, який станція дозволяє (IEC 61851-1).
 *  - Імітатор авто для станції: PB0 = SIM_B (2,7 кОм через діод), PB1 = SIM_C (ще 1,3 кОм).
 *
 * Файл не генерується CubeMX: ADC2 і TIM3 налаштовано в evse.c, у .ioc їх нема.
 */
#ifndef EVSE_H
#define EVSE_H

#include <stdint.h>

void evse_init(void);           // один раз після MX_..._Init()
void evse_poll(void);           // у кожному проході основного циклу (займає ≈2 мс)
void evse_set_sim(char s);      // що показати станції: 'A' — авто нема, 'B' — підключене, 'C' — просить заряд

float cp_volts(uint16_t raw);   // число АЦП → вольти на CP (main.c; дільники на обох боках однакові)

extern volatile float evse_high;        // верхній рівень сигналу станції, В
extern volatile float evse_low;         // нижній рівень, В (≈ −12, коли є ШІМ; = верхньому, коли нема)
extern volatile uint8_t evse_present;   // 1 — станція підключена (є сигнал +12 / +9 / +6 В)
extern volatile uint8_t evse_pwm;       // 1 — станція дає ШІМ 1 кГц
extern volatile uint16_t evse_period_us;// період ШІМ станції, мкс (≈1000)
extern volatile uint16_t evse_high_us;  // тривалість +12 В у періоді, мкс
extern volatile float evse_duty;        // заповнення, %
extern volatile float evse_amps;        // струм, який дозволяє станція, А (0 — не дозволяє)
extern volatile char evse_sim;          // що зараз показує імітатор: 'A', 'B' або 'C'

#endif
