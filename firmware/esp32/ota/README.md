# Оновлення прошивки ESP (DIY 30011) через сервер

Механізм — стандартний OCPP 1.6 `UpdateFirmware`. Станція сама качає файл по HTTPS з EVOCPP і перезапускається
лише коли немає заряду.

## Як це влаштовано

| Де | Що |
|---|---|
| ESP (`ev-charger-esp.ino`, блок «Оновлення прошивки через сервер») | качає `.bin` у вільний слот (app0/app1), `esp_ota_end` перевіряє образ, перезапуск — без активного заряду |
| ESP, відкат | нова версія стартує «на випробуванні»; підтверджується, коли є зв'язок з OCPP **і** з STM. Не вийшла за 10 хв або впала раніше → завантажувач повертає попередню |
| EVOCPP `GET /fw/{key}/{file}.bin` | віддає файли з `~/NablaHome/firmware` на Pi (volume тільки на читання) |
| EVOCPP `FirmwareStatusNotification` | пише статус у трейси (`Downloading` → `Downloaded` → `Installing` → після перезапуску `Installed`) |
| `command.dev.call` / застосунок (Dev) | `UpdateFirmware` у списку дозволених; `location` лише https |

**Ключ у адресі (`HOME_FIRMWARE_KEY`) — секрет**: у `.bin` зашиті пароль Wi-Fi і токен станції (`secrets.h`).
Без ключа (порожній) завантаження вимкнене. Неправильний ключ або файл → 404.

## Перший раз — по USB

Стара прошивка не вміє оновлюватись. Прошити один раз кабелем (Arduino IDE або arduino-cli, розділи `min_spiffs`).
У Serial має бути `Firmware 1.1.0, слот app0`.

## Налаштування Pi (один раз)

```bash
mkdir -p ~/NablaHome/firmware
# ключ: 32 випадкові hex-символи, лише в .env, нікуди не друкувати
grep -q '^HOME_FIRMWARE_KEY=' ~/NablaHome/.env || echo "HOME_FIRMWARE_KEY=$(openssl rand -hex 16)" >> ~/NablaHome/.env
cd ~/NablaHome && docker compose up -d evocpp
```

## Кожне оновлення

1. У скетчі підняти `FW_VERSION` (саме за зміною версії станція після перезапуску повідомляє `Installed`).
2. Зібрати: Arduino IDE → Sketch → Export Compiled Binary, або
   `arduino-cli compile -b esp32:esp32:esp32c6:CDCOnBoot=cdc,PartitionScheme=min_spiffs --build-path <dir> .`
   Потрібен файл `ev-charger-esp.ino.bin` (**не** `merged.bin`).
3. Скопіювати на Pi з назвою з версією:
   `scp ev-charger-esp.ino.bin <pi>:~/NablaHome/firmware/ev-charger-esp-1.2.0.bin`
4. Надіслати команду (застосунок → Dev → `UpdateFirmware`, або `command.dev.call`):
   ```json
   { "location": "https://home-ocpp.alternatiview.com.ua/fw/<KEY>/ev-charger-esp-1.2.0.bin",
     "retrieveDate": "2026-12-15T10:00:00Z", "retries": 2, "retryInterval": 60 }
   ```
   `retrieveDate` — «не раніше ніж» (можна минулий час = одразу).
5. Дивитись трейси EVOCPP (`Firmware`) і BootNotification: `firmwareVersion` має стати новою.

Під час оновлення станція «Unavailable» (так робить MicroOcpp). Якщо оновлення не вдалося, через 3 хв вона сама
повертається в «Available».

## Перевірка відкату (один раз, на столі)

Зібрати версію, яка не підключиться до OCPP (наприклад, з неправильним `OCPP_URL`), оновити нею → через 10 хв
у Serial `повертаємо попередню`, станція знову онлайн зі старою `firmwareVersion`.

## Прошивка STM (з ESP 1.2.0)

Та сама команда `UpdateFirmware`, але файл з назвою **`nabla-cp*.bin`** — за назвою ESP розуміє, що це для STM.

1. У `firmware/stm32/nabla-cp/Src/esp_link.c` підняти `STM_FW_VERSION`, зібрати (CubeIDE або `make` у `Debug`),
   `arm-none-eabi-objcopy -O binary nabla-cp.elf nabla-cp.bin`.
2. `scp nabla-cp.bin <pi>:~/NablaHome/firmware/nabla-cp-1.2.bin`, команда як вище з цим файлом.
3. ESP качає образ у пам'ять (до 64 КБ), перевіряє, що це STM32 (вектор стеку й старту), ставить BOOT0 = 1, смикає
   NRST → STM у вбудованому завантажувачі (AN3155, USART1 8E1): стирання, запис, читання назад, звірка; потім BOOT0 = 0
   і NRST. 3 спроби, ~8 с на 25 КБ. Станція на цей час `Faulted InternalError` (STM мовчить) — так і має бути.
4. Після старту STM шле `v=` у рядку стану, ESP передає її на сервер `DataTransfer Nabla/StmFirmware` — у трейсах EVOCPP
   `Firmware: 30011: STM firmware 1.2`.

Потрібно на платі: дріт J1 (ESP GPIO2) на середній контакт перемички BOOT0 Blue Pill, перемичка знята, замість неї
10 кОм між середнім і «0»; NRST (GPIO3) — на вивід R. Завантажувач STM у ROM, тож невдала прошивка плату не псує:
досить повторити команду.

## Перевірено 2026-12-16

- ESP 1.1.0 → 1.1.1 по повітрю: 28 с від команди до `Installed`.
- Відкат: версія з неправильною адресою сервера → рівно через 10 хв ESP сам повернувся на 1.1.1.
- ESP 1.1.1 → 1.2.0, далі STM → 1.1 через ESP: `Installed` і версія STM на сервері.
