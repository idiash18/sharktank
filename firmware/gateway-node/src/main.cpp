// Smart Aquarium - gateway. Settings: include/config.h, modules: src/gateway/.
#include <WiFi.h>
#include <esp_wifi.h>
#include <stdarg.h>
#include <sys/time.h>
#include "gateway.h"
#include "secrets.h"   // WIFI_SSID, WIFI_PASS

// ======================= FreeRTOS design (E1) =======================
//  Task         Prio  Stack   Job                                         File
//  controlTask   4    4096    relays, feeder, e-stop, pump safety timers   actuators.cpp
//  rxTask        3    6144    sensor-node readings, alerts, uploads        node_rx.cpp
//  sensorTask    2    4096    DS18B20, 2x HC-SR04 (E2), heartbeat          sensors.cpp
//  cloudTask     1    12288   the ONLY task using HTTPS (Firebase, Discord) cloud.cpp
//  loopTask      1    8192    loop(): stats every 30 s                     main.cpp
//
//  Why: safety (4) must never wait for the network; node data (3) arrives every 2 s
//  and its queue must not overflow; gateway sensors (2) are slow anyway; each HTTPS
//  call (1) blocks for 0.3-5 s, so everything else may preempt it.
//  All tasks run on core 1; core 0 runs the Wi-Fi stack.
//
//  ESP-NOW callback --- rxQueue (NodeReading, 16) ----> rxTask
//  any task ---------- cloudQueue (CloudJob*, 32) ----> cloudTask
//  controlTask ------- urgentQueue (CloudJob*, 16) ---> cloudTask (sent first)
//  cloudTask --------- actuatorQueue (ActuatorCmd, 8) -> controlTask
//  sensorTask -------- water temp + tempMutex --------> rxTask
//  echo ISR (E2) ----- task notification ------------> sensorTask
//  cloudTask --------- resyncDevices flag (E4) -------> controlTask
//  Only cloudTask touches HTTP, the token and the flash buffer; only controlTask
//  touches relays, servo and e-stop, so those need no lock.
// ====================================================================
constexpr BaseType_t  APP_CORE = 1;
constexpr UBaseType_t PRIO_CONTROL = 4, PRIO_RX = 3, PRIO_SENSOR = 2, PRIO_CLOUD = 1;
constexpr int RX_QUEUE_LEN = 16, CLOUD_QUEUE_LEN = 32, URGENT_QUEUE_LEN = 16, ACTUATOR_QUEUE_LEN = 8;

QueueHandle_t     rxQueue, cloudQueue, urgentQueue, actuatorQueue;
SemaphoreHandle_t tempMutex;
TaskHandle_t      hControl, hRx, hSensor, hCloud;

std::atomic<uint32_t> jobsDropped{0}, readingsDropped{0}, jobsOffline{0};

void logLine(const char *tag, const char *fmt, ...) {
  char line[256];
  int n = snprintf(line, sizeof(line), " %-9s: ", tag);
  va_list ap;
  va_start(ap, fmt);
  n += vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
  va_end(ap);
  n = min(n, (int)sizeof(line) - 2);   // cut a too-long line, keep room for "\n"
  line[n++] = '\n';
  Serial.write((const uint8_t *)line, n);   // one write per line, so tasks don't mix their output
}

uint64_t nowMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

bool clockSynced() { return time(nullptr) > 1700000000; }

[[noreturn]] void restart(const char *why) {
  logLine("BOOT", "%s - restarting...", why);
  delay(1000);
  ESP.restart();
  for (;;) {}
}

void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);   // power save makes the radio miss ESP-NOW packets
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  logLine("WIFI", "connecting to '%s'...", WIFI_SSID);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_CONNECT_MS) delay(300);

  if (WiFi.status() == WL_CONNECTED) {
    logLine("WIFI", "OK  IP %s  channel %d", WiFi.localIP().toString().c_str(), WiFi.channel());
  } else {
    logLine("WIFI", "not connected - will keep retrying");
    esp_wifi_set_promiscuous(true);   // ESP-NOW still needs a fixed channel
    esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
  }
}

void printBanner() {
  Serial.println(" ==================================================");
  Serial.println(" SMART AQUARIUM - GATEWAY");
  logLine("MAC", "%s  (= GATEWAY_MAC in sensor-node)", WiFi.macAddress().c_str());
  logLine("ESP-NOW", "channel %d, waiting for sensor nodes", WiFi.channel());
  logLine("PINS", "drain D%d refill D%d (relay active %s) | feeder D%d | temp D%d",
          PIN_DRAIN, PIN_REFILL, RELAY_ACTIVE_LOW ? "LOW" : "HIGH", PIN_FEEDER, PIN_WATER_TEMP);
  logLine("PINS", "sonar food trig D%d echo D%d | water trig D%d echo D%d",
          PIN_FOOD_TRIG, PIN_FOOD_ECHO, PIN_WATER_TRIG, PIN_WATER_ECHO);
  Serial.println(" ==================================================");
}

void setup() {
  actuatorsSetup();   // first thing: relays OFF
  Serial.begin(115200);
  delay(300);
  Serial.println();

  sensorsSetup();
  bufferBegin();      // E4
  connectWifi();
  configTime(TZ_OFFSET_S, 0, "pool.ntp.org", "time.google.com");

  rxQueue       = xQueueCreate(RX_QUEUE_LEN, sizeof(NodeReading));
  cloudQueue    = xQueueCreate(CLOUD_QUEUE_LEN, sizeof(CloudJob *));
  urgentQueue   = xQueueCreate(URGENT_QUEUE_LEN, sizeof(CloudJob *));
  actuatorQueue = xQueueCreate(ACTUATOR_QUEUE_LEN, sizeof(ActuatorCmd));
  tempMutex     = xSemaphoreCreateMutex();
  if (!rxQueue || !cloudQueue || !urgentQueue || !actuatorQueue || !tempMutex) restart("RTOS objects could not be created");
  if (!nodeRxBegin()) restart("ESP-NOW init failed");

  printBanner();
  aiBegin();
  actuatorsAfterBoot();
  if (WiFi.status() == WL_CONNECTED)
    raiseAlert("offline", "info", "Gateway started",
               {{"IP", WiFi.localIP().toString()}, {"Wi-Fi", String(WiFi.RSSI()) + " dBm"}});

  xTaskCreatePinnedToCore(controlTask, "control", 4096,  nullptr, PRIO_CONTROL, &hControl, APP_CORE);
  xTaskCreatePinnedToCore(rxTask,      "rx",      6144,  nullptr, PRIO_RX,      &hRx,      APP_CORE);
  xTaskCreatePinnedToCore(sensorTask,  "sensor",  4096,  nullptr, PRIO_SENSOR,  &hSensor,  APP_CORE);
  xTaskCreatePinnedToCore(cloudTask,   "cloud",   12288, nullptr, PRIO_CLOUD,   &hCloud,   APP_CORE);
  logLine("RTOS", "tasks control(4) rx(3) sensor(2) cloud(1) started");
}

// Auto-reconnect alone gives up when the hotspot was off at boot or stays off for a
// while, so keep calling begin() until it is back.
void keepWifi() {
  static bool wasUp = WiFi.status() == WL_CONNECTED;
  static uint32_t lastTry = millis();
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wasUp) {
    if (up) logLine("WIFI", "back  IP %s  channel %d", WiFi.localIP().toString().c_str(), WiFi.channel());
    else    logLine("WIFI", "lost - retrying every %lu s", (unsigned long)(WIFI_RETRY_MS / 1000));
    wasUp = up;
    lastTry = millis();
  }
  if (up || millis() - lastTry < WIFI_RETRY_MS) return;
  lastTry = millis();
  logLine("WIFI", "trying '%s' again...", WIFI_SSID);
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

// Stats for the report: stack margins (bytes never used), queue use, drops, ISR count
void loop() {
  static uint32_t lastStats = millis();
  vTaskDelay(pdMS_TO_TICKS(1000));
  keepWifi();
  if (millis() - lastStats < STATS_PERIOD_MS) return;
  lastStats = millis();
  logLine("RTOS", "heap %lu B (min %lu) | stack free control %u rx %u sensor %u cloud %u | "
          "cloudQ %u/%d urgentQ %u/%d rxQ %u/%d | dropped jobs %lu readings %lu | echo ISR %lu",
          (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(),
          (unsigned)uxTaskGetStackHighWaterMark(hControl), (unsigned)uxTaskGetStackHighWaterMark(hRx),
          (unsigned)uxTaskGetStackHighWaterMark(hSensor), (unsigned)uxTaskGetStackHighWaterMark(hCloud),
          (unsigned)uxQueueMessagesWaiting(cloudQueue), CLOUD_QUEUE_LEN,
          (unsigned)uxQueueMessagesWaiting(urgentQueue), URGENT_QUEUE_LEN,
          (unsigned)uxQueueMessagesWaiting(rxQueue), RX_QUEUE_LEN,
          (unsigned long)jobsDropped.load(), (unsigned long)readingsDropped.load(),
          (unsigned long)echoIsrCount);
  logLine("E4", "cloud %s | stored readings waiting %lu, lost %lu | jobs skipped offline %lu",
          cloudUp ? "UP" : "DOWN", (unsigned long)bufPendingStat.load(),
          (unsigned long)bufDropped.load(), (unsigned long)jobsOffline.load());
}
