#include <Arduino.h>

const int PH_PIN = 34;
const bool CAL_MODE = false;

// ค่าคาลิเบรต 3 จุด
const float PH4 = 4.01, R4 = 3493;
const float PH7 = 6.86, R7 = 2799;
const float PH9 = 9.18, R9 = 2311;

float readRaw() {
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

float readPH() {
  return rawToPH(readRaw());
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetPinAttenuation(PH_PIN, ADC_11db);
}

void loop() {
  float raw = readRaw();

  if (CAL_MODE) {
    float volt = analogReadMilliVolts(PH_PIN) / 1000.0;
    Serial.printf("Raw : %.0f\tV : %.3f\n", raw, volt);
  } else if (raw >= 4000) {
    Serial.printf("Raw : %.0f\tPH : ❤️ (เกินช่วงวัด)\n", raw);
  } else {
    Serial.printf("Raw : %.0f\tPH : %.2f\n", raw, rawToPH(raw));
  }
  delay(1000);
}