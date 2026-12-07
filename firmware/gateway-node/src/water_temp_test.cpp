// Water temperature test (gateway): reads only the DS18B20 on D4.
// No Wi-Fi, no Firebase - if a temperature shows here, the wiring and sensor are fine.
//
//   pio run -e water_temp_test -t upload -t monitor
//
// Wiring:
//   red    (VCC)  -> 3V3
//   black  (GND)  -> GND
//   yellow (DATA) -> D4
//   4.7k resistor between DATA and 3V3  (required)

#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>

const int PIN_WATER_TEMP = 4;   // D4, same pin as main.cpp

OneWire oneWire(PIN_WATER_TEMP);
DallasTemperature sensors(&oneWire);

void printAddress(const DeviceAddress addr) {
  for (int i = 0; i < 8; i++) Serial.printf("%02X%s", addr[i], i < 7 ? ":" : "");
}

void scan() {
  sensors.begin();
  int n = sensors.getDeviceCount();
  Serial.println("==================================================");
  Serial.printf(" DS18B20 on D%d: found %d sensor(s)\n", PIN_WATER_TEMP, n);
  for (int i = 0; i < n; i++) {
    DeviceAddress addr;
    if (sensors.getAddress(addr, i)) {
      Serial.printf("   #%d address ", i);
      printAddress(addr);
      Serial.printf("  (%s power)\n", sensors.isParasitePowerMode() ? "parasite" : "normal");
    }
  }
  if (n == 0) {
    Serial.println(" Not found. Check:");
    Serial.println("   - yellow DATA wire is on D4 (GPIO4)");
    Serial.println("   - 4.7k resistor between DATA and 3V3");
    Serial.println("   - red -> 3V3, black -> GND (not swapped)");
  }
  Serial.println("==================================================");
}

void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(PIN_WATER_TEMP, INPUT_PULLUP);
  scan();
}

void loop() {
  static uint32_t count = 0;
  static int fails = 0;

  uint32_t t0 = millis();
  sensors.requestTemperatures();          // blocks ~750 ms (12-bit); fine in a test
  float t = sensors.getTempCByIndex(0);
  uint32_t took = millis() - t0;

  count++;
  if (t == DEVICE_DISCONNECTED_C) {       // -127
    fails++;
    Serial.printf("#%lu  ERROR -127: no answer (DATA loose / no 4.7k / wrong pin)\n", (unsigned long)count);
  } else if (t == 85.0) {
    fails++;
    Serial.printf("#%lu  ERROR 85: power-on value (check red -> 3V3, or read too early)\n", (unsigned long)count);
  } else {
    fails = 0;
    Serial.printf("#%lu  Water temp: %.2f C   (%lu ms)\n", (unsigned long)count, t, (unsigned long)took);
  }

  // After a few failures in a row, scan the bus again (e.g. sensor plugged in late)
  if (fails == 5) scan();

  delay(1000);
}
