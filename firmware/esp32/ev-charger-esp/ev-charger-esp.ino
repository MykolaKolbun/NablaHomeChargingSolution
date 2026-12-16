#include <WiFi.h>
#include <time.h>
#include <MicroOcpp.h>
#include <PZEM004Tv30.h>   // Library Manager: «PZEM004Tv30» (Jakub Mandula)
#include <Adafruit_NeoPixel.h>   // Library Manager: «Adafruit NeoPixel»
#include <MicroOcpp/Core/Context.h>
#include <MicroOcpp/Core/Connection.h>
#include <MicroOcpp/Model/Model.h>
#include <MicroOcpp/Model/Boot/BootService.h>
#include <MicroOcpp/Model/ConnectorBase/Connector.h>
#include <MicroOcpp/Model/FirmwareManagement/FirmwareService.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <esp_ota_ops.h>
#include "secrets.h"

// Версія прошивки: іде в BootNotification (firmwareVersion). Міняти при КОЖНІЙ збірці для оновлення через сервер —
// за зміною версії MicroOcpp після перезапуску сам надсилає FirmwareStatusNotification «Installed».
#define FW_VERSION     "1.2.1"

// PZEM сидить на UART0 (GPIO16/17), а туди ж іде Serial, якщо лог не перенаправлено в USB
#if !ARDUINO_USB_CDC_ON_BOOT
#error "Arduino IDE: Tools -> USB CDC On Boot -> Enabled (UART0 на GPIO16/17 зайнятий лічильником PZEM)"
#endif

#define OCPP_BACKEND   "wss://home-ocpp.alternatiview.com.ua/ws"   // EVOCPP (Nabla Home); ID додасться сам
#define CHARGE_BOX_ID  "30011"

// ---- Зв'язок зі STM32 (плата CP) ----
// UART1: GPIO4 ← STM PA9 (TX), GPIO5 → STM PA10 (RX), 115200 8N1. Протокол — firmware/stm32/nabla-cp/Inc/esp_link.h:
//   STM → ESP кожні 250 мс:  "S c=B e=B p=1 ea=159 ca=159 lim=160 vh=842 vl=-1185 eh=835 el=-1115"
//   ESP → STM кожні 500 мс:  "L 160"  — ліміт струму для авто, А×10 (0 — заряджати не можна)
#define STM_RX_PIN     4
#define STM_TX_PIN     5
#define STM_BOOT0_PIN  2   // J1 «BOOT0 (дріт)»: 1 = STM стартує у вбудованому завантажувачі (для прошивки STM через ESP)
#define STM_NRST_PIN   3   // NRST STM, лише open-drain (на Blue Pill свій підтяг 10 кОм і кнопка)
#define MAX_AMPS       16.0f   // більше не даємо ніколи (зарядка 16 А, ліміт будинку)
#define FREE_CHARGE    0       // 1 — стенд: заряджати без OCPP-авторизації; 0 — лише коли OCPP дозволяє (є транзакція)

struct StmStatus {
  char car = 'A';      // стан авто: A B C D E F
  char evse = 'A';     // що STM показує зарядці: A B C
  bool pwm = false;    // зарядка дає ШІМ
  float evseA = 0;     // струм, який дозволяє зарядка, А
  float carA = 0;      // струм, який STM пропонує авто, А
  float lim = 0;       // ліміт, який STM отримала від нас, А
  float vh = 0, vl = 0, eh = 0, el = 0;   // рівні CP: авто верх/низ, зарядка верх/низ, В
  uint32_t at = 0;     // коли прийшов останній рядок, millis()
  char ver[12] = "";   // версія прошивки STM (v=), "" — стара прошивка без версії
} stm;
static volatile bool stmFlashing = false;   // Serial1 зайнятий прошивальником STM — stmLoop не чіпає порт

static float smartLimit = -1;   // ліміт з OCPP-профілів, А (< 0 — профілю нема)

// ---- Лічильник PZEM-004T v3 (роз'єм A3 на платі MCU) ----
// UART0: GPIO17 ← TX PZEM, GPIO16 → RX PZEM, Modbus RTU 9600. TTL-бік живиться від 3,3 В.
// Без 230 В на клемах L/N PZEM мовчить (його вимірювальна частина живиться від мережі).
#define PZEM_RX_PIN    17
#define PZEM_TX_PIN    16
PZEM004Tv30 pzem(Serial0, PZEM_RX_PIN, PZEM_TX_PIN);

struct MeterData {
  float wh = 0;        // лічильник енергії, Wh (зберігається в самому PZEM, не скидається)
  float w = 0, v = 0, a = 0, hz = 0, pf = 0;
  bool ok = false;     // остання спроба читання вдалася
  uint32_t fails = 0;  // невдалих читань поспіль
} meter;

static void govUpdate();   // захист від просідання — нижче, після stmFresh()

// Раз на секунду. Без відповіді PZEM повертає NaN — тоді енергію тримаємо останню відому
// (лічильник не може «відмотатися»), а потужність/струм вважаємо 0.
static void meterLoop() {
  static uint32_t last = 0;
  if (millis() - last < 1000) return;
  last = millis();
  float e = pzem.energy();            // кВт·год; читає всі регістри одним запитом
  if (isnan(e)) {
    meter.ok = false;
    meter.fails++;
    meter.w = meter.a = 0;
    return;
  }
  meter.ok = true;
  meter.fails = 0;
  meter.wh = e * 1000.f;
  meter.w  = pzem.power();            // далі — з того ж запиту (бібліотека кешує 200 мс)
  meter.v  = pzem.voltage();
  meter.a  = pzem.current();
  meter.hz = pzem.frequency();
  meter.pf = pzem.pf();
  govUpdate();
}

static bool stmFresh() { return stm.at != 0 && millis() - stm.at < 2000; }

// ---- Захист від просідання напруги (за PZEM) ----
// Tesla йде в помилку (червоний порт, скидається лише перепідключенням кабелю), коли напруга різко падає
// під час заряду — навіть якщо винні сусіди. Тож не даємо до цього дійти:
//   1. старт завжди з 6 А;
//   2. кожні 15 с вище: 6 → 8 → 10 → 13 → 16 А (не вище ліміту з OCPP);
//   3. напруга впала більш ніж на 8 В (від найвищої за останні 5 с) → назад на 6 А і знову п. 2;
//   4. нижче 170 В (2 заміри поспіль) → пауза: 3 с на 6 А, щоб авто саме скинуло струм, потім 0.
//      Вихід — коли ≥ 180 В тримається 30 с, далі з п. 1.
//   5. перші 10 хв після ввімкнення (повернулось світло — мережа найгірша) — лише 6 А, без підйому;
//   6. після просідання (п. 3) або паузи (п. 4) — 5 хв на 6 А, лише потім знову п. 2.
//   (2026-12-15: червоний порт через 4 хв після появи світла — підйом/скидання кожні 15 с на просілій мережі)
// PZEM мовчить → не більше 6 А.
#define V_PAUSE     170.f
#define V_RESUME    180.f
#define V_DROP      8.f
#define STEP_MS     15000
#define RESUME_MS   30000
#define SOFTSTOP_MS 3000
#define BOOT_HOLD_MS (10UL * 60 * 1000)   // п. 5
#define DROP_HOLD_MS (5UL * 60 * 1000)    // п. 6
static const float STEPS[] = {6, 8, 10, 13, 16};
static const int NSTEPS = sizeof(STEPS) / sizeof(STEPS[0]);

struct Governor {
  int step = 0;            // індекс у STEPS
  bool paused = false;
  uint32_t stepAt = 0;     // коли востаннє змінили крок
  uint32_t pausedAt = 0;   // коли стали на паузу
  uint32_t okSince = 0;    // з якого моменту під час паузи ≥ V_RESUME (0 — ще ні)
  int low = 0;             // скільки замірів поспіль нижче V_PAUSE
  uint32_t holdAt = 0;     // коли було просідання/пауза (0 — не було): до DROP_HOLD_MS після нього не піднімаємо
  float win[5] = {0};      // напруга за останні 5 с (кільце)
  int wi = 0;
} gov;

static float offeredA = 0;   // що зараз пропонуємо авто (для MeterValues: Current.Offered)

// Найбільший струм, який дозволяють OCPP і профіль з додатка (без захисту)
static float capA() {
  float a = (FREE_CHARGE || ocppPermitsCharge()) ? MAX_AMPS : 0.f;
  if (smartLimit >= 0 && smartLimit < a) a = smartLimit;
  return a;
}

// Подія захисту — на сервер (DataTransfer Nabla/GovEvent): після помилки авто видно, що було перед нею.
// Формат data: "pause v=168.2", "drop v=226.0>215.3", "resume v=181.0", "up a=10 v=221.4"
static void govEvent(const char *fmt, ...) {
  char buf[48];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (!getOcppContext()) return;
  String d = buf;
  sendRequest("DataTransfer", [d]() {
    auto doc = std::unique_ptr<MicroOcpp::JsonDoc>(new MicroOcpp::JsonDoc(JSON_OBJECT_SIZE(3) + 80));
    JsonObject r = doc->to<JsonObject>();
    r["vendorId"] = "Nabla";
    r["messageId"] = "GovEvent";
    r["data"] = d;
    return doc;
  }, [](JsonObject) {});
}

// Раз на секунду, після вдалого читання PZEM
static void govUpdate() {
  const uint32_t now = millis();
  const float v = meter.v;

  float vmax = v;                                   // найвища за останні 5 с — від неї рахуємо падіння
  for (float x : gov.win) if (x > vmax) vmax = x;
  gov.win[gov.wi] = v;
  gov.wi = (gov.wi + 1) % 5;

  if (gov.paused) {
    if (v >= V_RESUME) {
      if (!gov.okSince) gov.okSince = now ? now : 1;
      if (now - gov.okSince >= RESUME_MS) {
        gov.paused = false;
        gov.step = 0;
        gov.stepAt = now;
        gov.holdAt = now ? now : 1;
        Serial.printf("GOV: %.1f V ≥ %.0f В 30 с — продовжуємо: 5 хв на 6 А\n", v, V_RESUME);
        govEvent("resume v=%.1f", v);
      }
    } else gov.okSince = 0;
    return;
  }

  gov.low = (v < V_PAUSE) ? gov.low + 1 : 0;
  if (gov.low >= 2) {
    gov.paused = true;
    gov.pausedAt = now;
    gov.okSince = 0;
    gov.step = 0;
    Serial.printf("GOV: %.1f V < %.0f В — пауза\n", v, V_PAUSE);
    govEvent("pause v=%.1f", v);
    return;
  }

  if (vmax - v > V_DROP && gov.step > 0) {
    Serial.printf("GOV: просідання %.1f → %.1f В — 5 хв на 6 А\n", vmax, v);
    govEvent("drop v=%.1f>%.1f a=%.0f", vmax, v, STEPS[gov.step]);
    gov.step = 0;
    gov.stepAt = now;
    gov.holdAt = now ? now : 1;
    return;
  }

  const bool charging = stmFresh() && stm.car == 'C' && capA() > 0;
  if (!charging) {                                  // авто не заряджається — наступний старт знову з 6 А
    gov.step = 0;
    gov.stepAt = now;
    return;
  }
  if (now < BOOT_HOLD_MS) return;                    // п. 5: щойно ввімкнулись
  if (gov.holdAt) {                                 // п. 6: недавно просідало
    if (now - gov.holdAt < DROP_HOLD_MS) return;
    gov.holdAt = 0;
    gov.stepAt = now;
  }
  if (gov.step < NSTEPS - 1 && STEPS[gov.step] < capA() && now - gov.stepAt >= STEP_MS) {
    gov.step++;
    gov.stepAt = now;
    Serial.printf("GOV: %.1f V — піднімаємо до %.0f А\n", v, STEPS[gov.step]);
    govEvent("up a=%.0f v=%.1f", STEPS[gov.step], v);
  }
}

// Скільки дозволяє захист
static float govLimit() {
  if (!meter.ok && meter.fails >= 5) {             // PZEM мовчить — напруги не знаємо
    gov.paused = false;
    gov.step = 0;
    return STEPS[0];
  }
  if (gov.paused) return (millis() - gov.pausedAt < SOFTSTOP_MS) ? STEPS[0] : 0.f;
  return STEPS[gov.step];
}

// "S c=B e=B p=1 ea=159 ..." → stm
static void parseStatus(char *line) {
  for (char *tok = strtok(line + 2, " "); tok; tok = strtok(nullptr, " ")) {
    char *eq = strchr(tok, '=');
    if (!eq) continue;
    *eq = 0;
    const char *k = tok, *v = eq + 1;
    if      (!strcmp(k, "c"))   stm.car = v[0];
    else if (!strcmp(k, "e"))   stm.evse = v[0];
    else if (!strcmp(k, "p"))   stm.pwm = atoi(v) != 0;
    else if (!strcmp(k, "ea"))  stm.evseA = atoi(v) / 10.f;
    else if (!strcmp(k, "ca"))  stm.carA = atoi(v) / 10.f;
    else if (!strcmp(k, "lim")) stm.lim = atoi(v) / 10.f;
    else if (!strcmp(k, "vh"))  stm.vh = atoi(v) / 100.f;
    else if (!strcmp(k, "vl"))  stm.vl = atoi(v) / 100.f;
    else if (!strcmp(k, "eh"))  stm.eh = atoi(v) / 100.f;
    else if (!strcmp(k, "el"))  stm.el = atoi(v) / 100.f;
    else if (!strcmp(k, "v"))   { strncpy(stm.ver, v, sizeof(stm.ver) - 1); stm.ver[sizeof(stm.ver) - 1] = 0; }
  }
  stm.at = millis();
}

static void stmLoop() {
  if (stmFlashing) return;               // порт у прошивальника STM
  // 1. Рядки від STM
  static char buf[160];
  static size_t n = 0;
  while (Serial1.available()) {
    char ch = (char)Serial1.read();
    if (ch == '\n') {
      buf[n] = 0;
      if (n > 2 && buf[0] == 'S' && buf[1] == ' ') parseStatus(buf);
      n = 0;
    } else if (ch != '\r') {
      if (n < sizeof(buf) - 1) buf[n++] = ch; else n = 0;   // задовгий рядок — сміття
    }
  }

  // 2. Ліміт для STM: без дозволу OCPP — 0; не більше профілю OCPP і захисту від просідання
  static uint32_t lastL = 0;
  if (millis() - lastL >= 500) {
    lastL = millis();
    float a = capA();
    float g = govLimit();
    if (g < a) a = g;
    offeredA = a;
    Serial1.printf("L %d\n", (int)(a * 10 + 0.5f));
  }

  // 3. Раз на 2 с — стан у монітор порту (USB), для перевірки
  static uint32_t lastP = 0;
  if (millis() - lastP >= 2000) {
    lastP = millis();
    Serial.printf("STM %s  car=%c evse=%c pwm=%d  evseA=%.1f carA=%.1f lim=%.1f  CP %.2f/%.2f  EVSE %.2f/%.2f\n",
                  stmFresh() ? "ok" : "--", stm.car, stm.evse, stm.pwm, stm.evseA, stm.carA, stm.lim,
                  stm.vh, stm.vl, stm.eh, stm.el);
    if (meter.ok)
      Serial.printf("PZEM ok  %.1f V  %.2f A  %.0f W  pf %.2f  %.1f Hz  E %.3f kWh\n",
                    meter.v, meter.a, meter.w, meter.pf, meter.hz, meter.wh / 1000.f);
    else
      Serial.printf("PZEM --  нема відповіді (%lu спроб): 230 В на L/N? RX/TX не переплутані?\n",
                    (unsigned long)meter.fails);
    Serial.printf("GOV %s  крок %.0f А  пропонуємо %.1f А\n",
                  gov.paused ? "ПАУЗА" : "ok", STEPS[gov.step], offeredA);
  }
}


// ---- LED-стрічка індикації (WS2812B, 6 шт.) ----
// LED_DATA: GPIO18 (пін 14 модуля) → 74HCT125 → DIN стрічки. Живлення 5 В слабке → яскравість ≤ LED_MAX.
//   0 — мережа:   червоний — нема Wi-Fi; жовтий блимає — Wi-Fi є, OCPP-сервер ні; зелений — на зв'язку
//   1 — модулі:   зелений — STM і PZEM відповідають; помаранчевий — PZEM мовчить; червоний блимає — STM мовчить
//   2…5 — заряд: тьмяний білий — вільна; синій — авто підключене; жовтий — пауза (SuspendedEV/EVSE);
//                зелені «біжать», кількість ∝ струму авто — заряджання; блакитний — завершення;
//                червоні блимають — помилка (Faulted); фіолетовий — недоступна
#define LED_PIN   18
#define LED_N     6
#define LED_MAX   40              // з 255: ~2–3 мА на канал, вся стрічка ≲ 50 мА
Adafruit_NeoPixel strip(LED_N, LED_PIN, NEO_GRB + NEO_KHZ800);

static uint32_t rgb(uint8_t r, uint8_t g, uint8_t b) {   // кольори задаємо 0…255, масштаб до LED_MAX
  return strip.Color(r * LED_MAX / 255, g * LED_MAX / 255, b * LED_MAX / 255);
}

static void ledLoop() {
  static uint32_t last = 0;
  if (millis() - last < 50) return;
  last = millis();
  const uint32_t t = millis();
  const bool blinkFast = (t / 150) % 2, blinkSlow = (t / 500) % 2;
  const uint32_t OFF = 0, RED = rgb(255, 0, 0), GREEN = rgb(0, 255, 0), YELLOW = rgb(255, 160, 0),
                 ORANGE = rgb(255, 70, 0), BLUE = rgb(0, 60, 255), CYAN = rgb(0, 200, 200),
                 WHITE = rgb(60, 60, 60), PURPLE = rgb(160, 0, 255);

  // 0 — мережа
  bool ocpp = getOcppContext() && getOcppContext()->getConnection().isConnected();
  strip.setPixelColor(0, WiFi.status() != WL_CONNECTED ? RED : ocpp ? GREEN : (blinkSlow ? YELLOW : OFF));

  // 1 — STM і PZEM
  strip.setPixelColor(1, !stmFresh() ? (blinkFast ? RED : OFF) : !meter.ok ? ORANGE : GREEN);

  // 2…5 — стан заряду (з MicroOcpp)
  uint32_t c[4] = {OFF, OFF, OFF, OFF};
  switch (getChargePointStatus()) {
    case ChargePointStatus_Available:     for (auto &x : c) x = WHITE; break;
    case ChargePointStatus_Preparing:     for (auto &x : c) x = BLUE; break;
    case ChargePointStatus_SuspendedEV:
    case ChargePointStatus_SuspendedEVSE: for (auto &x : c) x = YELLOW; break;
    case ChargePointStatus_Finishing:     for (auto &x : c) x = CYAN; break;
    case ChargePointStatus_Unavailable:   for (auto &x : c) x = PURPLE; break;
    case ChargePointStatus_Faulted:       for (auto &x : c) x = blinkFast ? RED : OFF; break;
    case ChargePointStatus_Charging: {
      int n = (int)(stm.carA / MAX_AMPS * 4 + 0.99f);           // 6 А → 2 світлодіоди, 16 А → 4
      n = n < 1 ? 1 : n > 4 ? 4 : n;
      int run = (t / 250) % n;                                   // «біжить» один яскравіший
      for (int i = 0; i < n; i++) c[i] = (i == run) ? GREEN : rgb(0, 90, 0);
      break;
    }
    default: break;
  }
  for (int i = 0; i < 4; i++) strip.setPixelColor(2 + i, c[i]);
  strip.show();
}
// ---- Оновлення прошивки через сервер (OCPP UpdateFirmware) ----
// Сервер шле UpdateFirmware з https-адресою файлу .bin. MicroOcpp чекає retrieveDate і кінця заряду, далі:
//   1. onDownload: окрема задача качає файл по HTTPS (сертифікат сервера перевіряється вбудованим набором
//      кореневих CA) і пише його в другий слот (app0/app1). esp_ota_end перевіряє цілісність образу (SHA-256).
//   2. onInstall: робимо цей слот завантажувальним і через 5 с перезапускаємось.
//   3. Нова версія стартує «на випробуванні»: якщо за 10 хв не підключилась до OCPP-сервера й не побачила STM
//      (або перезапустилась раніше) — завантажувач ESP повертає попередню версію.
#define OTA_CONFIRM_MS (10UL * 60 * 1000)

enum : int { OTA_IDLE, OTA_DOWNLOADING, OTA_DOWNLOADED, OTA_FAILED };
static volatile int otaDl = OTA_IDLE;
static volatile bool otaInstallFailed = false;
static const esp_partition_t *otaPart = nullptr;
static char otaUrl[300];
static uint32_t otaRebootAt = 0;      // коли перезапуститись після встановлення (0 — не треба)
static uint32_t otaFailedAt = 0;      // коли оновлення востаннє не вдалося (щоб повернути станцію в роботу)

// Прошивка для STM: файл з назвою nabla-cp*.bin — качаємо в пам'ять ESP, а не в слот ESP (див. «Прошивка STM» нижче)
#define STM_FLASH_MAX (64UL * 1024)   // STM32F103C8: 64 КБ флешу
static bool otaIsStm = false;
static uint8_t *stmImg = nullptr;
static size_t stmImgLen = 0;
static volatile bool stmInstalled = false;
static uint32_t stmDoneAt = 0;        // коли STM прошито (щоб повернути станцію в роботу)
static void stmFlashTask(void *);

// Чи схоже на образ STM32F1: перше слово — вершина стеку в RAM, друге — адреса старту у флеші (непарна, Thumb)
static bool stmImageOk(const uint8_t *p, size_t len) {
  if (len < 8 || len > STM_FLASH_MAX) return false;
  uint32_t sp = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
  uint32_t pc = p[4] | p[5] << 8 | p[6] << 16 | (uint32_t)p[7] << 24;
  return (sp & 0xFFF00000) == 0x20000000 && (pc & 0xFF000000) == 0x08000000 && (pc & 1) && pc < 0x08000000 + len;
}

// Прочитати len байт відповіді, віддаючи шматки в sink
static bool httpRead(HTTPClient &http, int len, std::function<bool(const uint8_t *, int)> sink) {
  NetworkClient *s = http.getStreamPtr();
  static uint8_t buf[2048];
  int left = len;
  uint32_t lastData = millis();
  while (left > 0) {
    int n = s->available();
    if (n > 0) {
      int r = s->readBytes(buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf));
      if (r <= 0 || r > left || !sink(buf, r)) return false;
      left -= r;
      lastData = millis();
    } else if (!http.connected() || millis() - lastData > 30000) {
      return false;
    } else {
      delay(5);
    }
  }
  return true;
}

static void otaTask(void *) {
  int result = OTA_FAILED;
  NetworkClientSecure *tls = new NetworkClientSecure;
  tls->useBuiltinCACertBundle();
  HTTPClient http;
  http.setTimeout(20000);
  if (http.begin(*tls, otaUrl)) {
    int code = http.GET();
    int len = http.getSize();
    if (otaIsStm) {
      Serial.printf("OTA STM: HTTP %d, %d байт\n", code, len);
      free(stmImg);
      stmImg = nullptr;
      stmImgLen = 0;
      if (code == 200 && len >= 8 && (uint32_t)len <= STM_FLASH_MAX && (stmImg = (uint8_t *)malloc(len))) {
        bool ok = httpRead(http, len, [](const uint8_t *b, int r) {
          memcpy(stmImg + stmImgLen, b, r);
          stmImgLen += r;
          return true;
        });
        if (ok && stmImageOk(stmImg, stmImgLen)) result = OTA_DOWNLOADED;
      }
      Serial.printf("OTA STM: %s\n", result == OTA_DOWNLOADED ? "завантажено, образ схожий на STM32" : "помилка завантаження або це не прошивка STM");
    } else {
      otaPart = esp_ota_get_next_update_partition(nullptr);
      Serial.printf("OTA: HTTP %d, %d байт, слот %s\n", code, len, otaPart ? otaPart->label : "-");
      esp_ota_handle_t h;
      if (code == 200 && len > 0 && otaPart && (uint32_t)len <= otaPart->size &&
          esp_ota_begin(otaPart, len, &h) == ESP_OK) {
        bool ok = httpRead(http, len, [h](const uint8_t *b, int r) { return esp_ota_write(h, b, r) == ESP_OK; });
        if (ok && esp_ota_end(h) == ESP_OK) result = OTA_DOWNLOADED;   // esp_ota_end перевіряє образ
        else if (!ok) esp_ota_abort(h);
        Serial.printf("OTA: %s\n", result == OTA_DOWNLOADED ? "завантажено й перевірено" : "помилка завантаження/перевірки");
      }
    }
    http.end();
  } else {
    Serial.println("OTA: неправильна адреса");
  }
  delete tls;
  otaDl = result;
  if (result == OTA_FAILED) otaFailedAt = millis();
  vTaskDelete(nullptr);
}

static void otaSetup() {
  auto fw = getFirmwareService();
  fw->setBuildNumber(FW_VERSION);
  fw->setOnDownload([](const char *location) {
    if (otaDl == OTA_DOWNLOADING) return false;                       // попереднє ще качається
    if (strncmp(location, "https://", 8) != 0 || strlen(location) >= sizeof(otaUrl)) {
      Serial.println("OTA: лише https:// і не довше 300 символів");
      otaDl = OTA_FAILED;
      otaFailedAt = millis();
      return false;
    }
    strcpy(otaUrl, location);
    const char *name = strrchr(otaUrl, '/');
    otaIsStm = name && strncmp(name + 1, "nabla-cp", 8) == 0;      // файл для STM, а не для ESP
    otaDl = OTA_DOWNLOADING;
    otaInstallFailed = false;
    stmInstalled = false;
    otaFailedAt = 0;
    Serial.printf("OTA: завантаження почалося (%s)\n", otaIsStm ? "прошивка STM" : "прошивка ESP");
    if (xTaskCreate(otaTask, "ota", 12288, nullptr, 1, nullptr) != pdPASS) {
      otaDl = OTA_FAILED;
      otaFailedAt = millis();
      return false;
    }
    return true;
  });
  fw->setDownloadStatusInput([]() {
    return otaDl == OTA_DOWNLOADED ? MicroOcpp::DownloadStatus::Downloaded
         : otaDl == OTA_FAILED     ? MicroOcpp::DownloadStatus::DownloadFailed
         :                           MicroOcpp::DownloadStatus::NotDownloaded;
  });
  fw->setOnInstall([](const char *) {                                 // MicroOcpp кличе лише без активного заряду
    if (otaIsStm) {
      if (otaDl != OTA_DOWNLOADED || !stmImg || stmFlashing ||
          xTaskCreate(stmFlashTask, "stmflash", 6144, nullptr, 1, nullptr) != pdPASS) {
        Serial.println("OTA STM: прошити не вдалося запустити");
        otaInstallFailed = true;
        otaFailedAt = millis();
        return false;
      }
      return true;
    }
    if (otaDl != OTA_DOWNLOADED || !otaPart || esp_ota_set_boot_partition(otaPart) != ESP_OK) {
      Serial.println("OTA: встановити не вдалося");
      otaInstallFailed = true;
      otaFailedAt = millis();
      return false;
    }
    Serial.printf("OTA: наступний старт — зі слота %s, перезапуск за 5 с\n", otaPart->label);
    otaRebootAt = millis() + 5000;                                    // встигнути надіслати «Installing»
    return true;
  });
  fw->setInstallationStatusInput([]() {
    return otaInstallFailed ? MicroOcpp::InstallationStatus::InstallationFailed
         : stmInstalled     ? MicroOcpp::InstallationStatus::Installed        // STM прошито (ESP не перезапускається)
         :                    MicroOcpp::InstallationStatus::NotInstalled;    // ESP: «Installed» — після перезапуску
  });
}

// ---- Прошивка STM через ESP (вбудований завантажувач STM32, ST AN3155) ----
// BOOT0 = 1 і короткий NRST → STM стартує у завантажувачі з ROM на USART1 (PA9/PA10 — наш звичайний зв'язок),
// 8E1. Стираємо флеш, пишемо по 256 байт, читаємо назад і звіряємо, далі BOOT0 = 0 і NRST → нова прошивка.
// Завантажувач у ROM зіпсувати не можна: якщо щось пішло не так, повторюємо (3 спроби). Поки STM у завантажувачі,
// вона не керує ні CP, ні реле — тому лише без заряду (MicroOcpp кличе onInstall лише без транзакції).
#define BL_ACK  0x79
#define BL_NACK 0x1F

static int blRead(uint32_t ms) {
  uint32_t t = millis();
  while (millis() - t < ms) {
    if (Serial1.available()) return Serial1.read();
    delay(1);
  }
  return -1;
}
static bool blAck(uint32_t ms = 1000) { return blRead(ms) == BL_ACK; }
static bool blCmd(uint8_t c) { uint8_t b[2] = {c, (uint8_t)~c}; Serial1.write(b, 2); return blAck(); }
static bool blAddr(uint32_t a) {
  uint8_t b[5] = {(uint8_t)(a >> 24), (uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a, 0};
  b[4] = b[0] ^ b[1] ^ b[2] ^ b[3];
  Serial1.write(b, 5);
  return blAck();
}

// Перезапустити STM: boot = true — у завантажувач, false — у її прошивку
static void stmReset(bool boot) {
  digitalWrite(STM_BOOT0_PIN, boot ? HIGH : LOW);
  delay(5);
  pinMode(STM_NRST_PIN, OUTPUT);           // open-drain: лише тягнемо до 0 і відпускаємо
  digitalWrite(STM_NRST_PIN, LOW);
  delay(20);
  pinMode(STM_NRST_PIN, INPUT);
  delay(boot ? 100 : 20);
}

static bool stmFlashOnce(const uint8_t *img, size_t len) {
  stmReset(true);
  while (Serial1.available()) Serial1.read();
  Serial1.write((uint8_t)0x7F);                                 // завантажувач підлаштовує швидкість і відповідає ACK
  if (blRead(500) != BL_ACK) { Serial.println("STM BL: немає відповіді (дріт BOOT0? NRST?)"); return false; }

  // Які команди є: стирання 0x43 (старе) чи 0x44 (розширене)
  uint8_t erase = 0x43;
  if (!blCmd(0x00)) return false;
  int n = blRead(200);
  if (n < 0) return false;
  for (int i = 0; i <= n; i++) { int c = blRead(200); if (c == 0x44) erase = 0x44; }
  if (!blAck()) return false;

  if (!blCmd(erase)) { Serial.println("STM BL: стирання відхилено (захист від читання?)"); return false; }
  if (erase == 0x44) { uint8_t b[3] = {0xFF, 0xFF, 0x00}; Serial1.write(b, 3); }
  else               { uint8_t b[2] = {0xFF, 0x00};       Serial1.write(b, 2); }
  if (!blAck(30000)) { Serial.println("STM BL: стирання не вдалося"); return false; }

  static uint8_t blk[256], rd[256];
  for (size_t off = 0; off < len; off += 256) {
    size_t cnt = len - off < 256 ? len - off : 256;
    size_t padded = (cnt + 3) & ~3u;                          // кратно 4, решта — 0xFF (як стертий флеш)
    memset(blk, 0xFF, sizeof blk);
    memcpy(blk, img + off, cnt);
    uint8_t cs = (uint8_t)(padded - 1);
    for (size_t i = 0; i < padded; i++) cs ^= blk[i];
    if (!blCmd(0x31) || !blAddr(0x08000000 + off)) { Serial.printf("STM BL: запис 0x%05X відхилено\n", (unsigned)off); return false; }
    Serial1.write((uint8_t)(padded - 1));
    Serial1.write(blk, padded);
    Serial1.write(cs);
    if (!blAck(2000)) { Serial.printf("STM BL: запис 0x%05X не вдався\n", (unsigned)off); return false; }
  }
  for (size_t off = 0; off < len; off += 256) {                // перевірка: читаємо назад
    size_t cnt = len - off < 256 ? len - off : 256;
    if (!blCmd(0x11) || !blAddr(0x08000000 + off)) return false;
    uint8_t b[2] = {(uint8_t)(cnt - 1), (uint8_t)~(cnt - 1)};
    Serial1.write(b, 2);
    if (!blAck()) return false;
    for (size_t i = 0; i < cnt; i++) { int c = blRead(200); if (c < 0) return false; rd[i] = (uint8_t)c; }
    if (memcmp(rd, img + off, cnt) != 0) { Serial.printf("STM BL: не збігається на 0x%05X\n", (unsigned)off); return false; }
  }
  return true;
}

static void stmFlashTask(void *) {
  stmFlashing = true;
  delay(50);                                                    // stmLoop перестав читати порт
  Serial.printf("OTA STM: прошиваємо %u байт\n", (unsigned)stmImgLen);
  Serial1.end();
  Serial1.begin(115200, SERIAL_8E1, STM_RX_PIN, STM_TX_PIN);
  bool ok = false;
  for (int attempt = 1; attempt <= 3 && !ok; attempt++) {
    ok = stmFlashOnce(stmImg, stmImgLen);
    Serial.printf("OTA STM: спроба %d — %s\n", attempt, ok ? "прошито й перевірено" : "невдало");
  }
  Serial1.end();
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  stmReset(false);                                              // стартує нова прошивка STM
  stm.ver[0] = 0;                                               // версію STM повідомить сама
  free(stmImg);
  stmImg = nullptr;
  stmFlashing = false;
  if (ok) { stmInstalled = true; stmDoneAt = millis(); }
  else    { otaInstallFailed = true; otaFailedAt = millis(); }
  vTaskDelete(nullptr);
}

// Версію STM — на сервер (DataTransfer Nabla/StmFirmware), коли з'явилась або змінилась
static void stmVersionReport() {
  static char sent[12] = "";
  if (!stm.ver[0] || !strcmp(sent, stm.ver) || !stmFresh()) return;
  if (!getOcppContext() || !getOcppContext()->getConnection().isConnected()) return;
  strcpy(sent, stm.ver);
  Serial.printf("STM: прошивка %s\n", sent);
  String v = sent;
  sendRequest("DataTransfer", [v]() {
    auto doc = std::unique_ptr<MicroOcpp::JsonDoc>(new MicroOcpp::JsonDoc(JSON_OBJECT_SIZE(3) + 64));
    JsonObject r = doc->to<JsonObject>();
    r["vendorId"] = "Nabla";
    r["messageId"] = "StmFirmware";
    r["data"] = v;
    return doc;
  }, [](JsonObject) {});
}

// Нова версія ще «на випробуванні»?
static bool otaPendingVerify() {
  esp_ota_img_states_t st;
  return esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
}

// Викликати часто (і з циклів очікування Wi-Fi / часу в setup)
static void otaGuard() {
  static bool checked = false, pending = false;
  if (!checked) { pending = otaPendingVerify(); checked = true; }
  if (!pending) return;
  bool ocpp = getOcppContext() && getOcppContext()->getConnection().isConnected();
  if (ocpp && stmFresh()) {
    esp_ota_mark_app_valid_cancel_rollback();
    pending = false;
    Serial.println("OTA: нова версія " FW_VERSION " підтверджена (OCPP і STM на зв'язку)");
  } else if (millis() > OTA_CONFIRM_MS) {
    Serial.println("OTA: нова версія за 10 хв не вийшла на зв'язок — повертаємо попередню");
    delay(100);
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

static void otaLoop() {
  otaGuard();
  stmVersionReport();
  if (otaRebootAt && (int32_t)(millis() - otaRebootAt) >= 0) ESP.restart();
  // STM прошито, ESP не перезапускається — повернути станцію в роботу (MicroOcpp сам цього не робить)
  if (stmDoneAt && millis() - stmDoneAt > 5000) {
    stmDoneAt = 0;
    if (getOcppContext()) {
      auto c0 = getOcppContext()->getModel().getConnector(0);
      if (c0) c0->setAvailabilityVolatile(true);
    }
    Serial.println("OTA STM: готово — станція знову доступна");
  }
  // MicroOcpp на час оновлення робить станцію «недоступною» і після невдачі назад не повертає —
  // якщо 3 хв не було нової спроби, повертаємо самі
  if (otaFailedAt && millis() - otaFailedAt > 3UL * 60 * 1000 && otaDl != OTA_DOWNLOADING) {
    otaFailedAt = 0;
    if (getOcppContext()) {
      auto c0 = getOcppContext()->getModel().getConnector(0);
      if (c0) c0->setAvailabilityVolatile(true);
    }
    Serial.println("OTA: оновлення не вдалося — станція знову доступна");
  }
}

// Ядро Arduino: не підтверджувати нову версію одразу при старті — це робить otaGuard()
extern "C" bool verifyRollbackLater() { return true; }

static void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); otaGuard(); }
  Serial.printf("\nIP: %s, RSSI: %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
}

static void syncTime() {
  configTzTime("EET-2EEST,M3.5.0/3,M10.5.0/4", "pool.ntp.org", "time.google.com");
  struct tm tm;
  while (!getLocalTime(&tm, 5000)) { Serial.println("SNTP retry..."); otaGuard(); }
  Serial.printf("Time: %04d-%02d-%02d %02d:%02d:%02d\n", tm.tm_year + 1900,
                tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

void setup() {
  pinMode(STM_BOOT0_PIN, OUTPUT);           // тримати BOOT0 у 0: STM при перезапуску стартує зі своєї прошивки
  digitalWrite(STM_BOOT0_PIN, LOW);         // (при ввімкненні живлення не допомагає — потрібен резистор BOOT0→GND)
  pinMode(STM_NRST_PIN, INPUT);             // NRST не чіпаємо (open-drain лише під час прошивки STM)
  Serial.begin(115200);
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  strip.begin();
  strip.fill(rgb(255, 0, 0));   // до Wi-Fi — усе червоне: прошивка стартувала, мережі ще нема
  strip.show();
  delay(2000);
  Serial.printf("Firmware " FW_VERSION ", слот %s%s\n", esp_ota_get_running_partition()->label,
                otaPendingVerify() ? " (нова, на випробуванні)" : "");
  connectWiFi();
  syncTime();

  mocpp_initialize(OCPP_BACKEND, CHARGE_BOX_ID,
                   "DIY-Proxy",      // chargePointModel
                   "Home");          // chargePointVendor
  // BootNotification з версією прошивки (зручний mocpp_initialize для Arduino її не приймає)
  getOcppContext()->getModel().getBootService()->setChargePointCredentials(
      ChargerCredentials("DIY-Proxy", "Home", FW_VERSION));
  otaSetup();

  // Що бачить OCPP — зі стану STM
  setConnectorPluggedInput([]() { return stmFresh() && (stm.car == 'B' || stm.car == 'C' || stm.car == 'D'); });
  setEvReadyInput([]()          { return stmFresh() && stm.car == 'C'; });          // авто просить заряд
  setEvseReadyInput([]()        { return stmFresh() && stm.pwm && stm.carA > 0; }); // струм авто дозволено
  addErrorCodeInput([]() -> const char* {
    if (!stmFresh()) return "InternalError";                               // STM мовчить
    if (stm.car == 'E' || stm.car == 'F') return "EVCommunicationError";   // замикання CP / нема діода
    return nullptr;
  });
  setSmartChargingCurrentOutput([](float a) { smartLimit = a; });   // ліміт з OCPP-профілів, А

  // Лічильник PZEM: енергія й потужність — у MeterValues / Start / StopTransaction
  setEnergyMeterInput([]() { return (int)meter.wh; });   // Wh
  setPowerMeterInput([]()  { return meter.w; });          // W
  // Додатково (надсилаються, якщо сервер увімкне їх у MeterValuesSampledData)
  addMeterValueInput([]() { return meter.a; }, "Current.Import", "A");
  addMeterValueInput([]() { return meter.v; }, "Voltage", "V");
  addMeterValueInput([]() { return offeredA; }, "Current.Offered", "A");   // з урахуванням захисту від просідання

  Serial.println("OCPP started");
}

void loop() {
  mocpp_loop();
  stmLoop();
  meterLoop();
  ledLoop();
  otaLoop();

  static uint32_t last = 0;
  if (millis() - last > 1000) {           // блимання синім = прошивка жива
    last = millis();
    static bool on = false;
    on = !on;
    rgbLedWrite(8, 0, 0, on ? 30 : 0);
  }
}
