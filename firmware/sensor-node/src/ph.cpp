#include <Arduino.h>

const int PH_PIN = 34;
const bool CAL_MODE = false;   // true = แสดงแรงดันอย่างเดียว ใช้หาค่า V4 / V7 / V9

// pH module OUT --[10k]--+-- GPIO34 --[20k]-- GND  -> GPIO เห็น 2/3 ของแรงดันโมดูล
const float DIVIDER_RATIO = (10.0 + 20.0) / 20.0;
const float ADC_MAX_MV = 3100;

// ค่าคาลิเบรต 3 จุด (แรงดันที่ขา OUT ของโมดูล) ต้องตรงกับ main.cpp
// TODO: คาลิเบรตใหม่หลังใส่ voltage divider (ค่าด้านล่างเป็นค่าประมาณจาก raw เดิม)
const float PH4 = 4.01, V4 = 2.815;
const float PH7 = 6.86, V7 = 2.256;
const float PH9 = 9.18, V9 = 1.862;

// 50 samples, sort, average the middle 20 -> mV at the pin
float readPinMv() {
  int buf[50];
  for (int i = 0; i < 50; i++) {
    buf[i] = analogReadMilliVolts(PH_PIN);
    delay(5);
  }
  for (int i = 0; i < 50; i++)
    for (int j = i + 1; j < 50; j++)
      if (buf[j] < buf[i]) { int t = buf[i]; buf[i] = buf[j]; buf[j] = t; }
  long sum = 0;
  for (int i = 15; i < 35; i++) sum += buf[i];
  return sum / 20.0;
}

float voltToPH(float v) {
  if (v >= V7) {
    float slope = (PH7 - PH4) / (V7 - V4);   // ฝั่งกรด
    return PH7 + slope * (v - V7);
  } else {
    float slope = (PH9 - PH7) / (V9 - V7);   // ฝั่งด่าง
    return PH7 + slope * (v - V7);
  }
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetPinAttenuation(PH_PIN, ADC_11db);
}

void loop() {
  float pinMv = readPinMv();
  float v = pinMv / 1000.0 * DIVIDER_RATIO;   // แรงดันที่ขา OUT ของโมดูล

  if (CAL_MODE) {
    Serial.printf("Pin : %.0f mV\tModule V : %.3f\n", pinMv, v);
  } else if (pinMv >= ADC_MAX_MV) {
    Serial.printf("Module V : %.3f\tPH : เกินช่วงวัด\n", v);
  } else {
    Serial.printf("Module V : %.3f\tPH : %.2f\n", v, voltToPH(v));
  }
  delay(1000);
}
