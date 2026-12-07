// Ultrasonic test (gateway): both HC-SR04 level sensors, nothing else.
// No Wi-Fi / Firebase. Same pins as main.cpp.
//
//   pio run -e ultrasonic_test -t upload -t monitor
//
// Type a command and press Enter:
//   1 = food sensor only     2 = water sensor only     b = both (default)
//   r = raw mode: print every ping                     p = pause / resume
//   t25 = air temperature 25 C (speed of sound)        h = help
//
// Each line shows the median of 5 pings, the spread (max - min) and how many came back.
// A steady reading has a spread of a few mm; aim the sensor straight at a flat surface.

#include <Arduino.h>

// Same pins as main.cpp
const int PIN_FOOD_TRIG  = 19;   // D19
const int PIN_FOOD_ECHO  = 18;   // D18
const int PIN_WATER_TRIG = 17;   // TX2
const int PIN_WATER_ECHO = 16;   // RX2

struct Sonar {
  const char *name;
  int trig;
  int echo;
};

// Result of one ping
enum class PingStatus : uint8_t {
  Ok,
  NoEcho,       // Echo never went HIGH: power, divider, wiring, or nothing in range
  EchoStuck,    // Echo was already HIGH before the ping: wrong pin / module in UART-I2C mode
  TooClose,     // under the ~20 mm blind zone
};

struct Ping {
  PingStatus status;
  unsigned long us;   // echo pulse length (0 if none)
  long mm;            // distance, -1 if not Ok
};

constexpr unsigned long SONAR_TIMEOUT_US = 30000;   // ~5 m, so a missing echo never hangs
constexpr long SONAR_MIN_MM = 20;                   // HC-SR04 blind zone
constexpr uint32_t SONAR_GAP_MS = 60;               // between pings (echoes from the last one die out)

void sonarSetup(const Sonar &s) {
  pinMode(s.trig, OUTPUT);
  digitalWrite(s.trig, LOW);
  pinMode(s.echo, INPUT);
}

// Speed of sound in air, mm per microsecond (331.3 + 0.606 * T m/s)
float soundMmPerUs(float airTempC) { return (331.3f + 0.606f * airTempC) / 1000.0f; }

Ping sonarPing(const Sonar &s, float airTempC = 25.0f) {
  // The previous echo must have ended; if Echo stays HIGH, something is wrong with the pin.
  uint32_t t0 = micros();
  while (digitalRead(s.echo) == HIGH) {
    if (micros() - t0 > 5000) return {PingStatus::EchoStuck, 0, -1};
  }

  digitalWrite(s.trig, LOW);
  delayMicroseconds(2);
  digitalWrite(s.trig, HIGH);
  delayMicroseconds(10);
  digitalWrite(s.trig, LOW);

  unsigned long us = pulseIn(s.echo, HIGH, SONAR_TIMEOUT_US);
  if (us == 0) return {PingStatus::NoEcho, 0, -1};

  long mm = (long)(us * soundMmPerUs(airTempC) / 2.0f);   // there and back
  if (mm < SONAR_MIN_MM) return {PingStatus::TooClose, us, -1};
  return {PingStatus::Ok, us, mm};
}

// Median of `n` good pings (n <= 9), or -1 if none came back.
long sonarReadMm(const Sonar &s, int n = 3, float airTempC = 25.0f) {
  long v[9];
  int got = 0;
  n = constrain(n, 1, 9);
  for (int i = 0; i < n; i++) {
    Ping p = sonarPing(s, airTempC);
    if (p.status == PingStatus::Ok) v[got++] = p.mm;
    delay(SONAR_GAP_MS);
  }
  if (got == 0) return -1;
  for (int i = 0; i < got; i++)
    for (int j = i + 1; j < got; j++)
      if (v[j] < v[i]) { long t = v[i]; v[i] = v[j]; v[j] = t; }
  return v[got / 2];
}

const char *pingStatusText(PingStatus st) {
  switch (st) {
    case PingStatus::Ok:        return "ok";
    case PingStatus::NoEcho:    return "no echo";
    case PingStatus::EchoStuck: return "echo stuck HIGH";
    case PingStatus::TooClose:  return "too close (<20 mm)";
  }
  return "?";
}

const Sonar sensors[] = {
  {"Food ", PIN_FOOD_TRIG,  PIN_FOOD_ECHO},
  {"Water", PIN_WATER_TRIG, PIN_WATER_ECHO},
};
const int PINGS = 5;

bool enabled[2] = {true, true};
bool rawMode = false;
bool paused = false;
float airTempC = 25.0f;

struct Stats { uint32_t sent = 0, ok = 0, noEcho = 0, stuck = 0, tooClose = 0; } stats[2];

void help() {
  Serial.println();
  Serial.println(" Commands: 1 = food only | 2 = water only | b = both | r = raw on/off");
  Serial.println("           p = pause/resume | t25 = air temp 25 C | h = help");
  Serial.println();
}

void wiring() {
  Serial.println("==================================================================");
  Serial.println(" ULTRASONIC TEST - gateway");
  Serial.printf("  Food  : Trig D%-2d  Echo D%-2d\n", PIN_FOOD_TRIG, PIN_FOOD_ECHO);
  Serial.printf("  Water : Trig D%-2d (TX2)  Echo D%-2d (RX2)\n", PIN_WATER_TRIG, PIN_WATER_ECHO);
  Serial.println("  VCC -> VIN (5 V), GND -> GND");
  Serial.println("  Echo --[10k]--+-- GPIO --[20k]-- GND   (10k on the Echo side!)");
  Serial.println("==================================================================");
}

// Echo must idle LOW. HIGH at rest = wrong pin, divider missing its 20k to GND,
// or a multi-mode module set to UART/I2C.
void checkIdle() {
  for (int i = 0; i < 2; i++) {
    int level = digitalRead(sensors[i].echo);
    Serial.printf("  %s Echo idle level: %s%s\n", sensors[i].name, level ? "HIGH" : "LOW",
                  level ? "   <-- should be LOW: check Echo pin / 20k to GND / module mode" : "  (ok)");
  }
}

const char *hint(const Stats &s) {
  if (s.ok > 0) return "";
  if (s.stuck > 0)    return "  -> Echo stuck HIGH: wrong pin, 20k to GND missing, or module in UART/I2C mode";
  if (s.tooClose > 0) return "  -> closer than 2 cm: move the target away";
  return "  -> no echo: 5 V on VCC? GND shared? Trig/Echo swapped? divider 10k on top, 20k to GND?";
}

void measure(int i) {
  const Sonar &s = sensors[i];
  Stats round;
  long mm[PINGS];
  int got = 0;
  unsigned long lastUs = 0;

  for (int k = 0; k < PINGS; k++) {
    Ping p = sonarPing(s, airTempC);
    round.sent++;
    switch (p.status) {
      case PingStatus::Ok:        round.ok++; mm[got++] = p.mm; lastUs = p.us; break;
      case PingStatus::NoEcho:    round.noEcho++; break;
      case PingStatus::EchoStuck: round.stuck++; break;
      case PingStatus::TooClose:  round.tooClose++; lastUs = p.us; break;
    }
    if (rawMode) Serial.printf("    %s ping %d: %-18s %6lu us  %5ld mm\n",
                               s.name, k + 1, pingStatusText(p.status), p.us, p.mm);
    delay(SONAR_GAP_MS);
  }

  Stats &t = stats[i];
  t.sent += round.sent; t.ok += round.ok; t.noEcho += round.noEcho;
  t.stuck += round.stuck; t.tooClose += round.tooClose;

  if (got == 0) {
    Serial.printf(" %s :   ---  (0/%d back)%s\n", s.name, PINGS, hint(round));
    return;
  }
  for (int a = 0; a < got; a++)
    for (int b = a + 1; b < got; b++)
      if (mm[b] < mm[a]) { long x = mm[a]; mm[a] = mm[b]; mm[b] = x; }
  long median = mm[got / 2], spread = mm[got - 1] - mm[0];

  Serial.printf(" %s : %5ld mm  %5.1f cm   spread %3ld mm   %d/%d back   (%lu us)%s   total ok %lu%%\n",
                s.name, median, median / 10.0, spread, got, PINGS, lastUs,
                spread > 15 ? "  UNSTABLE" : "",
                (unsigned long)(t.sent ? 100 * t.ok / t.sent : 0));
}

void handleCommand(String cmd) {
  cmd.trim();
  cmd.toLowerCase();
  if (cmd.isEmpty()) return;
  if (cmd == "1")      { enabled[0] = true;  enabled[1] = false; Serial.println(" > food only"); }
  else if (cmd == "2") { enabled[0] = false; enabled[1] = true;  Serial.println(" > water only"); }
  else if (cmd == "b") { enabled[0] = enabled[1] = true;         Serial.println(" > both"); }
  else if (cmd == "r") { rawMode = !rawMode; Serial.printf(" > raw mode %s\n", rawMode ? "on" : "off"); }
  else if (cmd == "p") { paused = !paused;   Serial.printf(" > %s\n", paused ? "paused" : "running"); }
  else if (cmd.startsWith("t")) {
    float t = cmd.substring(1).toFloat();
    if (t > -20 && t < 60) { airTempC = t; Serial.printf(" > air temp %.1f C (%.4f mm/us)\n", t, soundMmPerUs(t)); }
    else Serial.println(" > usage: t25");
  }
  else help();
}

void setup() {
  Serial.begin(115200);
  delay(500);
  for (auto &s : sensors) sonarSetup(s);
  wiring();
  checkIdle();
  help();
}

void loop() {
  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { handleCommand(line); line = ""; }
    else line += c;
  }
  if (paused) { delay(50); return; }

  for (int i = 0; i < 2; i++)
    if (enabled[i]) measure(i);   // one sensor at a time: they never hear each other
  if (enabled[0] && enabled[1]) Serial.println();
  delay(300);
}
