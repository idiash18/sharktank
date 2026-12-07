#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>

#define ONE_WIRE_PIN 4   // D4 / GPIO4

OneWire oneWire(ONE_WIRE_PIN);
DallasTemperature sensors(&oneWire);

void setup() {
  pinMode(ONE_WIRE_PIN, INPUT_PULLUP);
  Serial.begin(115200);
  delay(500);
  sensors.begin();

  int n = sensors.getDeviceCount();
  Serial.printf("พบเซนเซอร์ %d ตัว\n", n);
  if (n == 0) {
    Serial.println("ไม่พบเซนเซอร์: เช็กสายเหลือง->D4, ตัวต้านทาน 4.7k, สายแดง->3V3");
  }
}

void loop() {
  sensors.requestTemperatures();
  float t = sensors.getTempCByIndex(0);

  if (t == DEVICE_DISCONNECTED_C) {          // -127
    Serial.println("Error -127: อ่านไม่ได้ (สาย DATA หลวม / ไม่มีตัวต้านทาน / ผิดขา)");
  } else if (t == 85.0) {
    Serial.println("Error 85: ไฟเลี้ยงไม่พอ (เช็กสายแดง->3V3)");
  } else {
    Serial.printf("Temp = %.2f °C\n", t);
  }
  delay(1000);
}