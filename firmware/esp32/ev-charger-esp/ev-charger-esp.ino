#include <WiFi.h>
#include <time.h>
#include <MicroOcpp.h>
#include "secrets.h"

#define OCPP_BACKEND   "wss://home-ocpp.alternatiview.com.ua/ws"   // EVOCPP (Nabla Home); ID додасться сам
#define CHARGE_BOX_ID  "30011"

// ---- Зв'язок зі STM32 (плата CP) ----
// UART1: GPIO4 ← STM PA9 (TX), GPIO5 → STM PA10 (RX), 115200 8N1. Протокол — firmware/stm32/nabla-cp/Inc/esp_link.h:
//   STM → ESP кожні 250 мс:  "S c=B e=B p=1 ea=159 ca=159 lim=160 vh=842 vl=-1185 eh=835 el=-1115"
//   ESP → STM кожні 500 мс:  "L 160"  — ліміт струму для авто, А×10 (0 — заряджати не можна)
#define STM_RX_PIN     4
#define STM_TX_PIN     5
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
} stm;

static float smartLimit = -1;   // ліміт з OCPP-профілів, А (< 0 — профілю нема)

static bool stmFresh() { return stm.at != 0 && millis() - stm.at < 2000; }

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
  }
  stm.at = millis();
}

static void stmLoop() {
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

  // 2. Ліміт для STM: без дозволу OCPP — 0; з профілем OCPP — не більше профілю
  static uint32_t lastL = 0;
  if (millis() - lastL >= 500) {
    lastL = millis();
    float a = (FREE_CHARGE || ocppPermitsCharge()) ? MAX_AMPS : 0.f;
    if (smartLimit >= 0 && smartLimit < a) a = smartLimit;
    Serial1.printf("L %d\n", (int)(a * 10 + 0.5f));
  }

  // 3. Раз на 2 с — стан у монітор порту (USB), для перевірки
  static uint32_t lastP = 0;
  if (millis() - lastP >= 2000) {
    lastP = millis();
    Serial.printf("STM %s  car=%c evse=%c pwm=%d  evseA=%.1f carA=%.1f lim=%.1f  CP %.2f/%.2f  EVSE %.2f/%.2f\n",
                  stmFresh() ? "ok" : "--", stm.car, stm.evse, stm.pwm, stm.evseA, stm.carA, stm.lim,
                  stm.vh, stm.vl, stm.eh, stm.el);
  }
}

static void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Wi-Fi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.printf("\nIP: %s, RSSI: %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
}

static void syncTime() {
  configTzTime("EET-2EEST,M3.5.0/3,M10.5.0/4", "pool.ntp.org", "time.google.com");
  struct tm tm;
  while (!getLocalTime(&tm, 5000)) Serial.println("SNTP retry...");
  Serial.printf("Time: %04d-%02d-%02d %02d:%02d:%02d\n", tm.tm_year + 1900,
                tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

void setup() {
  Serial.begin(115200);
  Serial1.begin(115200, SERIAL_8N1, STM_RX_PIN, STM_TX_PIN);
  delay(2000);
  connectWiFi();
  syncTime();

  mocpp_initialize(OCPP_BACKEND, CHARGE_BOX_ID,
                   "DIY-Proxy",      // chargePointModel
                   "Home");          // chargePointVendor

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

  // Лічильника поки нема (PZEM підключимо згодом)
  setEnergyMeterInput([]() { return 0.f; });    // Wh
  setPowerMeterInput([]()  { return 0.f; });    // W

  Serial.println("OCPP started");
}

void loop() {
  mocpp_loop();
  stmLoop();

  static uint32_t last = 0;
  if (millis() - last > 1000) {           // блимання синім = прошивка жива
    last = millis();
    static bool on = false;
    on = !on;
    rgbLedWrite(8, 0, 0, on ? 30 : 0);
  }
}
