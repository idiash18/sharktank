#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "message.h"

// ---------------- ESP-NOW ----------------
// MAC of the gateway board: it prints "MAC  xx:xx:xx:xx:xx:xx" on its serial monitor at boot.
uint8_t GATEWAY_MAC[] = {0xB4, 0xBF, 0xE9, 0x33, 0x0A, 0x4C};   // gateway B4:BF:E9:33:0A:4C
const char *NODE_ID = "node1";
const uint32_t SEND_INTERVAL_MS = 2000;   // gateway uploads every message (1 request each), 2 s keeps its queue easy

// ---------------- Pins ----------------
const int PH_PIN        = 34;
const int TURBIDITY_PIN = 35;
const int TDS_PIN       = 32;

const float VREF = 3.3;
const int WINDOW_SIZE = 5;      // moving average for TDS
const int TURB_WINDOW = 10;     // turbidity: 10 readings (~20 s), its NTU curve is very steep
const float TDS_REF_TEMP_C = 25.0;   // no water temp sensor on this node: TDS uses a fixed 25 °C

// pH and turbidity modules output up to 5 V, so each goes through a divider:
// GPIO sees 20/(10+20) = 2/3 of the module voltage; multiply back by 1.5.
const float DIVIDER_RATIO = (10.0 + 20.0) / 20.0;
const float ADC_MAX_MV = 3100;  // ESP32 ADC (11 dB) saturates around here

// ---------------- pH calibration (3 points, module volts, from ph.cpp CAL_MODE) ----------------
// TODO: recalibrate with the divider in place (pio run -e ph, CAL_MODE = true).
// These are estimates converted from the old raw values (3493 / 2799 / 2311).
const float PH4 = 4.01, V4 = 2.815;
const float PH7 = 6.86, V7 = 2.256;
const float PH9 = 9.18, V9 = 1.862;

// ---------------- State ----------------
float turbidity_values[TURB_WINDOW];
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

// Reliable delivery (E4): the gateway's radio ACKs every ESP-NOW packet (onSent reports
// it). No ACK -> send again, up to SEND_TRIES times with a growing pause (20, 40 ms), so
// a short burst of interference doesn't lose the reading. Still no ACK -> the gateway may
// have moved to another channel (it follows its Wi-Fi router), so try channels 1-13 and
// stay on the one that gets an ACK. The gateway counts lost readings from gaps in `seq`.
const int SEND_TRIES = 3;

bool sendReading(const NodeReading &r) {
  for (int i = 0; i < SEND_TRIES; i++) {
    if (sendOnce(r)) {
      if (i > 0) Serial.printf("ESP-NOW    : ACK on try %d\n", i + 1);
      return true;
    }
    if (i < SEND_TRIES - 1) delay(20 << i);
  }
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

// ================= Analog inputs =================
// 50 samples, sort, average the middle 20 (drops noise spikes). Returns ADC mV at the pin.
// Used for pH and turbidity (bubbles and light flicker make single reads jump).
float readTrimmedMv(int pin) {
  int buf[50];
  for (int i = 0; i < 50; i++) {
    buf[i] = analogReadMilliVolts(pin);
    delay(5);
  }
  for (int i = 0; i < 50; i++)
    for (int j = i + 1; j < 50; j++)
      if (buf[j] < buf[i]) { int t = buf[i]; buf[i] = buf[j]; buf[j] = t; }
  long sum = 0;
  for (int i = 15; i < 35; i++) sum += buf[i];
  return sum / 20.0;
}

// ================= pH =================

float voltToPH(float v) {
  if (v >= V7) {
    float slope = (PH7 - PH4) / (V7 - V4);   // ฝั่งกรด
    return PH7 + slope * (v - V7);
  } else {
    float slope = (PH9 - PH7) / (V9 - V7);   // ฝั่งด่าง
    return PH7 + slope * (v - V7);
  }
}

// ================= Moving average helper =================
float pushAndAverage(float *window, float newValue, int size = WINDOW_SIZE) {
  for (int i = 0; i < size - 1; i++) window[i] = window[i + 1];
  window[size - 1] = newValue;
  float total = 0;
  for (int i = 0; i < size; i++) total += window[i];
  return total / size;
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
  analogSetPinAttenuation(TURBIDITY_PIN, ADC_11db);
  pinMode(TURBIDITY_PIN, INPUT);
  pinMode(TDS_PIN, INPUT);

  // Pre-fill the moving-average windows so the first readings aren't dragged toward 0
  float t0 = readTrimmedMv(TURBIDITY_PIN) / 1000.0 * DIVIDER_RATIO;
  float d0 = analogRead(TDS_PIN);
  for (int i = 0; i < TURB_WINDOW; i++) turbidity_values[i] = t0;
  for (int i = 0; i < WINDOW_SIZE; i++) tds_values[i] = d0;
}

// ================= Loop =================
void loop() {
  NodeReading r = {};
  r.version = MSG_VERSION;
  strncpy(r.nodeId, NODE_ID, sizeof(r.nodeId) - 1);
  r.seq = seq++;
  r.uptimeMs = millis();

  // ---- Water temperature: not on this node ----
  // message.h must match the gateway, so the field stays; FLAG_TEMP_FAIL tells
  // the gateway to leave water_temp out of Firebase.
  r.waterTempC = NAN;
  r.flags |= FLAG_TEMP_FAIL;

  // ---- pH ----
  float phPinMv = readTrimmedMv(PH_PIN);
  r.phVolt = phPinMv / 1000.0 * DIVIDER_RATIO;   // module output voltage
  if (phPinMv >= ADC_MAX_MV) {  // เกินช่วงวัด / probe unplugged
    r.flags |= FLAG_PH_FAIL;
    r.ph = NAN;
  } else {
    r.ph = voltToPH(r.phVolt);
  }

  // ---- Turbidity ----
  // trimmed mean of 50 reads, then a ~20 s moving average: near 3.7 V every 0.1 V is ~250 NTU
  float turbNow = readTrimmedMv(TURBIDITY_PIN) / 1000.0 * DIVIDER_RATIO;
  r.turbVolt = pushAndAverage(turbidity_values, turbNow, TURB_WINDOW);
  r.turbidityNtu = voltageToNTU(r.turbVolt);

  // ---- TDS ----
  float tdsAvg = pushAndAverage(tds_values, analogRead(TDS_PIN));
  r.tdsVolt = tdsAvg / 4095.0 * VREF;
  r.tdsPpm = voltageToTDS(r.tdsVolt, TDS_REF_TEMP_C);

  // ---- Print ----
  Serial.println("----------------------------------------");
  if (r.flags & FLAG_PH_FAIL) Serial.printf("pH        : เกินช่วงวัด (%.3f V)\n", r.phVolt);
  else                        Serial.printf("pH        : %.2f   (%.3f V)\n", r.ph, r.phVolt);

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
