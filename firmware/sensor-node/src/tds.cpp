#include <Arduino.h>

#define TDS_PIN 32          // ต่อเข้าขา GPIO 32 (ADC1 ของ ESP32)
#define WINDOW_SIZE 5
#define VREF 3.3            // แรงดันอ้างอิง ADC ของ ESP32

float tds_values[WINDOW_SIZE] = {0};

void setup() {
  pinMode(TDS_PIN, INPUT);
  Serial.begin(115200);
}

void loop() {
  // เลื่อนค่าเก่าใน Sliding Window
  for (int i = 0; i < WINDOW_SIZE - 1; i++) {
    tds_values[i] = tds_values[i + 1];
  }
  tds_values[WINDOW_SIZE - 1] = analogRead(TDS_PIN);

  // หาค่าเฉลี่ย Raw ADC
  float tds_total = 0;
  for (int i = 0; i < WINDOW_SIZE; i++) {
    tds_total += tds_values[i];
  }
  float tds_avg = tds_total / WINDOW_SIZE;

  // แปลง Raw ADC (0-4095) เป็นแรงดันตรงๆ (ใช้ไฟ 3.3V และไม่มี Voltage Divider)
  float voltage = (tds_avg / 4095.0) * VREF;

  // สมการมาตรฐานของ DFRobot TDS Sensor ที่ 25°C
  float tdsValue = (133.42 * voltage * voltage * voltage
                    - 255.86 * voltage * voltage
                    + 857.39 * voltage) * 0.5;

  if (tdsValue < 0) {
    tdsValue = 0;
  }

  Serial.print("Raw: ");
  Serial.print(tds_avg, 1);
  Serial.print("\tVoltage: ");
  Serial.print(voltage, 3);
  Serial.print(" V\tTDS: ");
  Serial.print(tdsValue, 1);
  Serial.println(" ppm");

  delay(1000);
}