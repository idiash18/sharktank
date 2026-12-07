#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "message.h"

// ---------------- ESP-NOW ----------------
// MAC of the gateway board: it prints "MAC  xx:xx:xx:xx:xx:xx" on its serial monitor at boot.
uint8_t GATEWAY_MAC[6] = {0x9C, 0x9C, 0x1F, 0xF7, 0x42, 0xF0};   // gateway 9C:9C:1F:F7:42:F0
const char *NODE_ID = "node1";
const uint32_t SEND_INTERVAL_MS = 5000;   // gateway uploads every message to Firebase, so don't flood it

// ---------------- Pins ----------------
const int PH_PIN        = 34;
const int TURBIDITY_PIN = 35;
const int TDS_PIN       = 32;
const int ONE_WIRE_PIN  = 4;    // D4 / GPIO4

const float VREF = 3.3;
const int WINDOW_SIZE = 5;      // moving average for turbidity + TDS

// ---------------- pH calibration (3 points, from ph.cpp) ----------------
const float PH4 = 4.01, R4 = 3493;
const float PH7 = 6.86, R7 = 2799;
const float PH9 = 9.18, R9 = 2311;

// ---------------- State ----------------
OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature sensors(&oneWire);

float turbidity_values[WINDOW_SIZE];
float tds_values[WINDOW_SIZE];

uint32_t seq = 0;
uint8_t wifiChannel = 1;

volatile bool sendDone = false;
volatile bool sendOk = false;

// ================= ESP-NOW =================
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
void onSent(const wifi_tx_info_t *, esp_now_send_status_t status) {
#else
void onSent(const uint8_t *, esp_now_send_status_t status) {
#endif
  sendOk = (status == ESP_NOW_SEND_SUCCESS);
  sendDone = true;
}

void setChannel(uint8_t ch) {
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  wifiChannel = ch;
}

// Send once and wait for the gateway's ACK
bool sendOnce(const NodeReading &r) {
  sendDone = false;
  sendOk = false;
  if (esp_now_send(GATEWAY_MAC, (const uint8_t *)&r, sizeof(r)) != ESP_OK) return false;
  uint32_t t0 = millis();
  while (!sendDone && millis() - t0 < 100) delay(1);
  return sendOk;
}

// The gateway sits on its Wi-Fi router's channel, which we don't know.
// If a send fails, try channels 1-13 and stay on the one that gets an ACK.
bool sendReading(const NodeReading &r) {
  if (sendOnce(r)) return true;
  uint8_t oldCh = wifiChannel;
  for (uint8_t ch = 1; ch <= 13; ch++) {
    setChannel(ch);
    if (sendOnce(r)) {
      Serial.printf("ESP-NOW    : เจอ gateway ที่ channel %d\n", ch);
      return true;
    }
  }
  setChannel(oldCh);
  return false;
}

void setupEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  Serial.printf("Node MAC   : %s\n", WiFi.macAddress().c_str());
  setChannel(wifiChannel);

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed - restarting...");
    delay(1000);
    ESP.restart();
  }
  esp_now_register_send_cb(onSent);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, GATEWAY_MAC, 6);
  peer.channel = 0;        // 0 = whatever channel we're currently on
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("ESP-NOW add peer failed");
}

// ================= pH =================
// 50 samples, sort, average the middle 20 (drops noise spikes)
float readPhRaw() {
  int buf[50];
  for (int i = 0; i < 50; i++) {
    buf[i] = analogRead(PH_PIN);
    delay(5);
  }
  for (int i = 0; i < 50; i++)
    for (int j = i + 1; j < 50; j++)
      if (buf[j] < buf[i]) { int t = buf[i]; buf[i] = buf[j]; buf[j] = t; }
  long sum = 0;
  for (int i = 15; i < 35; i++) sum += buf[i];
  return sum / 20.0;
}

float rawToPH(float raw) {
  if (raw >= R7) {
    float slope = (PH7 - PH4) / (R7 - R4);   // ฝั่งกรด
    return PH7 + slope * (raw - R7);
  } else {
    float slope = (PH9 - PH7) / (R9 - R7);   // ฝั่งด่าง
    return PH7 + slope * (raw - R7);
  }
}

// ================= Moving average helper =================
float pushAndAverage(float *window, float newValue) {
  for (int i = 0; i < WINDOW_SIZE - 1; i++) window[i] = window[i + 1];
  window[WINDOW_SIZE - 1] = newValue;
  float total = 0;
  for (int i = 0; i < WINDOW_SIZE; i++) total += window[i];
  return total / WINDOW_SIZE;
}

// ================= Turbidity =================
float voltageToNTU(float voltage) {
  if (voltage < 2.5)   return 3000.0;
  if (voltage >= 4.2)  return 0.0;
  return -1120.4 * voltage * voltage + 5742.3 * voltage - 4352.9;
}

// ================= TDS =================
// DFRobot formula; voltage is temperature-compensated to 25°C
float voltageToTDS(float voltage, float tempC) {
  float compV = voltage / (1.0 + 0.02 * (tempC - 25.0));
  float tds = (133.42 * compV * compV * compV
               - 255.86 * compV * compV
               + 857.39 * compV) * 0.5;
  return tds < 0 ? 0 : tds;
}

// ================= Setup =================
void setup() {
  Serial.begin(115200);
  delay(500);

  setupEspNow();

  analogReadResolution(12);
  analogSetPinAttenuation(PH_PIN, ADC_11db);
  pinMode(TURBIDITY_PIN, INPUT);
  pinMode(TDS_PIN, INPUT);

  pinMode(ONE_WIRE_PIN, INPUT_PULLUP);
  sensors.begin();
  int n = sensors.getDeviceCount();
  Serial.printf("พบเซนเซอร์ DS18B20 %d ตัว\n", n);
  if (n == 0) {
    Serial.println("ไม่พบเซนเซอร์: เช็กสายเหลือง->D4, ตัวต้านทาน 4.7k, สายแดง->3V3");
  }

  // Pre-fill the moving-average windows so the first readings aren't dragged toward 0
  float t0 = analogRead(TURBIDITY_PIN);
  float d0 = analogRead(TDS_PIN);
  for (int i = 0; i < WINDOW_SIZE; i++) {
    turbidity_values[i] = t0;
    tds_values[i] = d0;
  }
}

// ================= Loop =================
void loop() {
  NodeReading r = {};
  r.version = MSG_VERSION;
  strncpy(r.nodeId, NODE_ID, sizeof(r.nodeId) - 1);
  r.seq = seq++;
  r.uptimeMs = millis();

  // ---- Water temperature (read first: TDS needs it) ----
  sensors.requestTemperatures();
  float tempC = sensors.getTempCByIndex(0);
  bool tempOk = !(tempC == DEVICE_DISCONNECTED_C || tempC == 85.0);
  if (!tempOk) r.flags |= FLAG_TEMP_FAIL;
  r.waterTempC = tempC;

  // ---- pH ----
  float phRaw = readPhRaw();
  r.phVolt = phRaw / 4095.0 * VREF;
  if (phRaw >= 4000) {          // เกินช่วงวัด / probe unplugged
    r.flags |= FLAG_PH_FAIL;
    r.ph = NAN;
  } else {
    r.ph = rawToPH(phRaw);
  }

  // ---- Turbidity ----
  float turbAvg = pushAndAverage(turbidity_values, analogRead(TURBIDITY_PIN));
  r.turbVolt = turbAvg / 4095.0 * VREF;
  r.turbidityNtu = voltageToNTU(r.turbVolt);

  // ---- TDS ----
  float tdsAvg = pushAndAverage(tds_values, analogRead(TDS_PIN));
  r.tdsVolt = tdsAvg / 4095.0 * VREF;
  r.tdsPpm = voltageToTDS(r.tdsVolt, tempOk ? tempC : 25.0);

  // ---- Print ----
  Serial.println("----------------------------------------");
  if (tempOk) Serial.printf("Temp      : %.2f °C\n", r.waterTempC);
  else        Serial.printf("Temp      : ERROR (%.0f) เช็กสาย D4 / ตัวต้านทาน 4.7k\n", tempC);

  if (r.flags & FLAG_PH_FAIL) Serial.printf("pH        : เกินช่วงวัด (raw %.0f)\n", phRaw);
  else                        Serial.printf("pH        : %.2f   (raw %.0f)\n", r.ph, phRaw);

  Serial.printf("Turbidity : %.1f NTU (%.3f V)\n", r.turbidityNtu, r.turbVolt);
  Serial.printf("TDS       : %.1f ppm (%.3f V)\n", r.tdsPpm, r.tdsVolt);

  // ---- Send to gateway ----
  if (sendReading(r)) Serial.printf("ESP-NOW    : ส่ง #%lu สำเร็จ (ch %d)\n", (unsigned long)r.seq, wifiChannel);
  else                Serial.println("ESP-NOW    : ส่งไม่สำเร็จ (gateway ไม่ได้เปิด / MAC ผิด)");

  static uint32_t lastSend = 0;
  uint32_t elapsed = millis() - lastSend;
  if (elapsed < SEND_INTERVAL_MS) delay(SEND_INTERVAL_MS - elapsed);
  lastSend = millis();
}
