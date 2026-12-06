#include <Arduino.h>

const int PIN_DRAIN  = 32;   // D32  (GPIO34/35 are input-only: they cannot drive a relay)
const int PIN_REFILL = 33;   // D33

bool autoMode = true;
uint32_t lastFlip = 0;
bool autoLevel = false;

void showState() {
  Serial.printf(" D32 (drain)  = %s    D33 (refill) = %s\n",
                digitalRead(PIN_DRAIN)  ? "HIGH" : "LOW ",
                digitalRead(PIN_REFILL) ? "HIGH" : "LOW ");
}

void setBoth(bool level) {
  digitalWrite(PIN_DRAIN, level);
  digitalWrite(PIN_REFILL, level);
  showState();
}

void help() {
  Serial.println();
  Serial.println(" ==== PUMP / RELAY TEST ====");
  Serial.println(" 1 = toggle drain (D32)   2 = toggle refill (D33)");
  Serial.println(" a = auto mode on/off     0 = both LOW   h = both HIGH");
  Serial.println(" Relay ON at LOW  -> active-LOW module  (RELAY_ACTIVE_LOW = true  in main.cpp)");
  Serial.println(" Relay ON at HIGH -> active-HIGH module (RELAY_ACTIVE_LOW = false in main.cpp)");
  Serial.println(" No click at either level -> check wiring (see the top of pump_test.cpp)");
  Serial.println(" ===========================");
}

void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(PIN_DRAIN, OUTPUT);
  pinMode(PIN_REFILL, OUTPUT);
  help();
  Serial.println(" AUTO mode: flipping both pins every 3 s (type 'a' to stop)");
}

void loop() {
  if (Serial.available()) {
    char c = Serial.read();
    switch (c) {
      case '1':
        autoMode = false;
        digitalWrite(PIN_DRAIN, !digitalRead(PIN_DRAIN));
        Serial.print(" drain toggled -> "); showState();
        break;
      case '2':
        autoMode = false;
        digitalWrite(PIN_REFILL, !digitalRead(PIN_REFILL));
        Serial.print(" refill toggled -> "); showState();
        break;
      case 'a':
        autoMode = !autoMode;
        Serial.printf(" auto mode %s\n", autoMode ? "ON" : "OFF");
        break;
      case '0': autoMode = false; Serial.print(" both LOW  -> "); setBoth(LOW);  break;
      case 'h': autoMode = false; Serial.print(" both HIGH -> "); setBoth(HIGH); break;
      case '?': help(); break;
      default: break;   // ignore Enter / other keys
    }
  }

  if (autoMode && millis() - lastFlip >= 3000) {
    lastFlip = millis();
    autoLevel = !autoLevel;
    Serial.printf(" [auto] both %s -> ", autoLevel ? "HIGH" : "LOW ");
    setBoth(autoLevel);
  }
}
