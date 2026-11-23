/*
 * Зв'язок STM ↔ ESP по USART1: PA9 (TX) → ESP GPIO4 (RX), PA10 (RX) ← ESP GPIO5 (TX). 115200 8N1.
 * Текстові рядки, що закінчуються '\n' (зручно дивитися будь-яким терміналом).
 *
 * STM → ESP, кожні 250 мс:
 *   S c=B e=B p=1 ea=159 ca=159 lim=160 vh=842 vl=-1185 eh=835 el=-1115 r=P   (r — причина старту STM: W/P/O/S)
 *     c   — стан авто (A B C D E F)            e   — що показуємо станції (A B C)
 *     p   — 1, якщо станція дає ШІМ            ea  — струм від станції, А×10
 *     ca  — струм, який пропонуємо авто, А×10  lim — ліміт від ESP, А×10
 *     vh, vl — верх/низ CP до авто, В×100      eh, el — верх/низ сигналу станції, В×100
 *
 * ESP → STM:
 *   L 160     — ліміт струму для авто, А×10 (0 — заряджати не можна).
 *               Має приходити хоча б раз на 3 с, інакше STM вважає, що ESP нема, і ставить ліміт 0.
 *
 * USART1 налаштовано в esp_link.c, а не в CubeMX: у .ioc PA9/PA10 вільні, не займайте їх там.
 */
#ifndef ESP_LINK_H
#define ESP_LINK_H

#include <stdint.h>

void esp_link_init(void);
void esp_link_poll(void);              // у кожному проході основного циклу

extern volatile uint32_t esp_rx_lines; // скільки рядків прийнято від ESP (для відладки)
extern volatile uint8_t esp_online;    // 1 — ESP присилав ліміт за останні 3 с

#endif
