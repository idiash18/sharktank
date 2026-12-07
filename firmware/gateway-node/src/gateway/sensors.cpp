// Gateway sensors (sensorTask): DS18B20 water temperature, HC-SR04 food / water level,
// and the heartbeat to latest/gateway.
#include <algorithm>
#include <WiFi.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include "gateway.h"

// ---------- Water temperature (DS18B20) ----------
// The sensor node has no probe: rxTask puts this value into each node reading.
static OneWire           oneWire(PIN_WATER_TEMP);
static DallasTemperature tempSensor(&oneWire);
static float    waterTempC  = NAN;   // guarded by tempMutex
static uint32_t waterTempAt = 0;
constexpr uint32_t TEMP_CONVERT_MS = 800;   // 12-bit conversion takes 750 ms

static void readWaterTemp() {
  tempSensor.requestTemperatures();
  vTaskDelay(pdMS_TO_TICKS(TEMP_CONVERT_MS));   // sleep while it converts; other tasks run

  float t = tempSensor.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t == 85.0) {   // -127 = no sensor, 85 = power-on value
    static uint32_t lastErr = 0;
    if (millis() - lastErr > 30000) {
      lastErr = millis();
      logLine("TEMP", "read error (%.0f) - check D%d wiring / 4.7k pull-up", t, PIN_WATER_TEMP);
    }
    return;
  }
  xSemaphoreTake(tempMutex, portMAX_DELAY);   // value and time change together
  waterTempC = t;
  waterTempAt = millis();
  xSemaphoreGive(tempMutex);
}

// rxTask: latest water temperature; false if none or stale
bool getWaterTemp(float &t) {
  xSemaphoreTake(tempMutex, portMAX_DELAY);
  bool ok = waterTempAt != 0 && millis() - waterTempAt < TEMP_STALE_MS;
  t = waterTempC;
  xSemaphoreGive(tempMutex);
  return ok;
}

// ---------- HC-SR04 echo timed by an interrupt (E2) ----------
// pulseIn() would spin the CPU for up to 30 ms (busy polling). Instead:
//  1. sensorTask fires TRIG and sleeps on a task notification (no CPU used)
//  2. onEcho() ISR: rising edge -> save micros(); falling edge -> save width, wake the task
//  3. sensorTask turns the width into mm (deferred processing)
// The ISR timestamps the edges, so the result stays right even if a higher-priority task
// runs while the echo is in flight.
constexpr uint32_t ECHO_MAX_US  = 30000;   // longer = out of range (~5 m)
constexpr uint32_t ECHO_WAIT_MS = 50;      // no falling edge by then = no echo

struct Sonar { int trig, echo; };
static const Sonar foodSonar  = {PIN_FOOD_TRIG,  PIN_FOOD_ECHO};
static const Sonar waterSonar = {PIN_WATER_TRIG, PIN_WATER_ECHO};

static const Sonar *volatile activeSonar = nullptr;   // the ISR ignores the other sonar
static volatile TaskHandle_t sonarWaiter = nullptr;
static volatile uint32_t     echoRiseUs  = 0;
static volatile uint32_t     echoWidthUs = 0;
volatile uint32_t            echoIsrCount = 0;        // shown in the stats as proof the ISR runs

static void IRAM_ATTR onEcho(void *arg) {
  const Sonar *s = (const Sonar *)arg;
  if (s != activeSonar) return;
  echoIsrCount++;
  uint32_t now = micros();
  if (digitalRead(s->echo)) { echoRiseUs = now; return; }   // rising edge
  if (echoRiseUs == 0) return;                               // falling edge without a rising one
  echoWidthUs = now - echoRiseUs;
  activeSonar = nullptr;                                     // one measurement per ping
  BaseType_t woken = pdFALSE;
  vTaskNotifyGiveFromISR(sonarWaiter, &woken);
  portYIELD_FROM_ISR(woken);   // run sensorTask now if it outranks the interrupted task
}

// From setup() on core 1, so the ISR runs on core 1, away from Wi-Fi on core 0
static void sonarSetup(const Sonar &s) {
  pinMode(s.trig, OUTPUT);
  digitalWrite(s.trig, LOW);
  pinMode(s.echo, INPUT);
  attachInterruptArg(s.echo, onEcho, (void *)&s, CHANGE);
}

// One ping: distance in mm, -1 = no echo or closer than 2 cm
static long sonarPingMm(const Sonar &s) {
  ulTaskNotifyTake(pdTRUE, 0);   // clear a late wake-up from the previous ping
  echoRiseUs  = 0;
  echoWidthUs = 0;
  sonarWaiter = xTaskGetCurrentTaskHandle();
  activeSonar = &s;

  digitalWrite(s.trig, LOW);
  delayMicroseconds(2);
  digitalWrite(s.trig, HIGH);
  delayMicroseconds(10);
  digitalWrite(s.trig, LOW);

  bool woke = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ECHO_WAIT_MS)) > 0;   // sleep until the ISR
  activeSonar = nullptr;
  uint32_t us = echoWidthUs;
  if (!woke || us == 0 || us > ECHO_MAX_US) return -1;
  long mm = (long)(us * 0.343f / 2);   // sound: 0.343 mm/us, there and back
  return mm < 20 ? -1 : mm;
}

// Median of 3 pings 60 ms apart, -1 if none came back
static long sonarReadMm(const Sonar &s) {
  long v[3];
  int got = 0;
  for (int i = 0; i < 3; i++) {
    long mm = sonarPingMm(s);
    if (mm > 0) v[got++] = mm;
    vTaskDelay(pdMS_TO_TICKS(60));
  }
  if (got == 0) return -1;
  std::sort(v, v + got);
  return v[got / 2];
}

// ---------- Levels ----------
// Calibration (sensor distance at empty / full) comes from the dashboard's "Calibrate"
// in settings/levels: cloudTask writes it with setLevelCalibration(), sensorTask reads
// a copy. Both go through calMux.
struct Level {
  const char *alertType, *alertLevel;
  const char *lowFmt, *okFmt, *field;   // alert texts, %d = percent
  LevelCal cal;                         // guarded by calMux
  int  lowPct;
  long mm;                              // last reading, -1 = no echo (sensorTask only)
  Watch low;
};
static Level food  = {"food_low", "warn", "Food container is low (%d%%)", "Food container refilled (%d%%)",
                      "Food left", {FOOD_EMPTY_MM, FOOD_FULL_MM}, FOOD_LOW_PCT, -1, Watch()};
static Level water = {"tanks", "crit", "Aquarium water level is low (%d%%) - check for leaks",
                      "Aquarium water level is back to normal (%d%%)", "Water level",
                      {AQUARIUM_EMPTY_MM, AQUARIUM_FULL_MM}, AQUARIUM_LOW_PCT, -1, Watch()};
static portMUX_TYPE calMux = portMUX_INITIALIZER_UNLOCKED;

static LevelCal calOf(const Level &l) {
  taskENTER_CRITICAL(&calMux);
  LevelCal c = l.cal;
  taskEXIT_CRITICAL(&calMux);
  return c;
}

// cloudTask: new calibration from settings/levels; true if it changed
bool setLevelCalibration(const LevelCal &aquarium, const LevelCal &foodCal) {
  taskENTER_CRITICAL(&calMux);
  bool changed = memcmp(&water.cal, &aquarium, sizeof(LevelCal)) || memcmp(&food.cal, &foodCal, sizeof(LevelCal));
  water.cal = aquarium;
  food.cal = foodCal;
  taskEXIT_CRITICAL(&calMux);
  return changed;
}

static long aboveEmpty(const Level &l) { return std::max(0L, calOf(l).emptyMm - l.mm); }

// % full, -1 if no reading or not calibrated (no full level, or full >= empty)
static int percent(const Level &l) {
  LevelCal c = calOf(l);
  if (l.mm <= 0 || c.emptyMm <= 0 || c.fullMm <= 0 || c.fullMm >= c.emptyMm) return -1;
  float p = (float)(c.emptyMm - l.mm) / (c.emptyMm - c.fullMm) * 100;
  return constrain((int)lroundf(p), 0, 100);
}

static void checkLevel(Level &l) {
  int pct = percent(l);
  if (pct < 0) return;   // "low" needs a %
  int limit = l.low.active ? l.lowPct + LEVEL_HYST_PCT : l.lowPct;
  int e = updateWatch(l.low, pct < limit, 2);
  if (e == 0) return;
  char title[96];
  snprintf(title, sizeof(title), e > 0 ? l.lowFmt : l.okFmt, pct);
  raiseAlert(l.alertType, e > 0 ? l.alertLevel : "info", title, {{l.field, levelBar(pct)}});
}

static void readLevels() {
  food.mm  = sonarReadMm(foodSonar);
  water.mm = sonarReadMm(waterSonar);
  logLine("LEVEL", "food %ld mm  water %ld mm  (-1 = no echo)", food.mm, water.mm);
  checkLevel(food);
  checkLevel(water);
}

// Heartbeat: the dashboard shows "Gateway online" while latest/gateway.ts is < 30 s old
static void uploadGatewayStatus() {
  JsonDocument doc;
  doc["node"] = "gateway";
  doc["rssi"] = WiFi.RSSI();
  doc["uptime_s"] = millis() / 1000;
  // Raw distance (for calibrating), height above empty, % only when calibrated
  if (water.mm > 0) {
    doc["water_dist_mm"]  = water.mm;
    doc["water_level_mm"] = aboveEmpty(water);
    int pct = percent(water);
    if (pct >= 0) doc["water_level_pct"] = pct;
  }
  if (food.mm > 0) {
    doc["food_dist_mm"]  = food.mm;
    doc["food_level_mm"] = aboveEmpty(food);
    int pct = percent(food);
    if (pct >= 0) doc["food_level_pct"] = pct;
  }
  cloudWrite("PUT", "latest/gateway", doc);
}

// ---------- sensorTask (priority 2) ----------
void sensorsSetup() {
  sonarSetup(foodSonar);
  sonarSetup(waterSonar);
  pinMode(PIN_WATER_TEMP, INPUT_PULLUP);
  tempSensor.begin();
  tempSensor.setWaitForConversion(false);   // requestTemperatures() returns at once; the task sleeps
  int n = tempSensor.getDeviceCount();
  logLine("TEMP", "%d DS18B20 on D%d%s", n, PIN_WATER_TEMP, n == 0 ? "  <-- not found: check wiring + 4.7k" : "");
}

// Water temp about once a second; levels + heartbeat every GATEWAY_STATUS_MS
void sensorTask(void *) {
  uint32_t lastStatus = 0;
  bool first = true;
  for (;;) {
    readWaterTemp();   // sleeps ~800 ms
    if (first || millis() - lastStatus >= GATEWAY_STATUS_MS) {
      first = false;
      lastStatus = millis();
      readLevels();
      uploadGatewayStatus();
    }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}
