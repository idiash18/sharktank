#include <Arduino.h>


void setup() {
  pinMode(34, INPUT);
  Serial.begin(115200);
}

void loop() {
  float value = analogRead(34);
  float ph = -4.02E-03 * value + 18.7; // แก้อันนี้
  Serial.print("Raw : ");
  Serial.print(value);
  Serial.print("\t");
  Serial.print("PH : ");
  Serial.print(ph);
  delay(1000);
  Serial.print("\n");
}
//ปรับน้ำกลาง 1400
//gnd 2 ขา 5v ขา 34