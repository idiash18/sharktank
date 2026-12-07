#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <sys/time.h>
#include "message.h"
#include "secrets.h"  // WIFI_SSID, WIFI_PASS, FB_API_KEY, FB_DB_URL, FB_EMAIL, FB_PASSWORD

const uint8_t ESPNOW_CHANNEL = 1;          // only used if Wi-Fi does not connect
const uint32_t NO_DATA_WARN_MS = 15000;
const uint32_t NODE_OFFLINE_MS = 30000;    // Discord alert after this long without data (= dashboard ONLINE_WINDOW_MS)
const uint32_t GATEWAY_STATUS_MS = 10000;  // heartbeat to latest/gateway (dashboard online window is 30 s)

QueueHandle_t rxQueue;

struct NodeStats {
  bool     seen = false;
  char     id[8] = {0};
  uint32_t lastSeq = 0;
  uint32_t received = 0;
  uint32_t lost = 0;
};
NodeStats stats[8];

uint32_t lastRxMs = 0;

// ---------- Firebase (Realtime Database REST API) ----------
String   idToken;
uint32_t tokenAt = 0;
const uint32_t TOKEN_LIFETIME_MS = 50UL * 60 * 1000;   // Firebase tokens last 60 min; renew at 50

String httpText(int code) { return code > 0 ? String(code) : HTTPClient::errorToString(code); }

bool firebaseLogin() {
  if (WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setInsecure();   // skip certificate check (fine for a class project)
  HTTPClient http;
  http.begin(client, String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FB_API_KEY);
  http.addHeader("Content-Type", "application/json");

  JsonDocument req;
  req["email"] = FB_EMAIL;
  req["password"] = FB_PASSWORD;
  req["returnSecureToken"] = true;
  String body;
  serializeJson(req, body);

  int code = http.POST(body);
  if (code == 200) {
    JsonDocument res;
    deserializeJson(res, http.getString());
    idToken = res["idToken"].as<String>();
    tokenAt = millis();
    Serial.println(" Firebase : login OK");
  } else {
    Serial.printf(" Firebase : login failed (%s) - check FB_API_KEY / FB_EMAIL / FB_PASSWORD\n", httpText(code).c_str());
    idToken = "";
  }
  http.end();
  return code == 200;
}

bool ensureToken() {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (idToken.isEmpty() || millis() - tokenAt > TOKEN_LIFETIME_MS) return firebaseLogin();
  return true;
}

// method: "GET" reads, "PUT" overwrites the path, "POST" adds a child with a push id, "DELETE" removes
// If `response` is given, the reply body is stored in it.
int firebaseSend(const char *method, const String &path, const String &json, String *response = nullptr) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, String(FB_DB_URL) + "/" + path + ".json?auth=" + idToken);
  http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, json);
  if (code == 401 && firebaseLogin()) {   // token expired early -> login again and retry once
    http.end();
    http.begin(client, String(FB_DB_URL) + "/" + path + ".json?auth=" + idToken);
    http.addHeader("Content-Type", "application/json");
    code = http.sendRequest(method, json);
  }
  if (response && code == 200) *response = http.getString();
  http.end();
  return code;
}

void upload(const char *id, JsonDocument &doc) {
  if (WiFi.status() != WL_CONNECTED) { Serial.println(" Firebase : skipped (no Wi-Fi)"); return; }
  if (idToken.isEmpty() || millis() - tokenAt > TOKEN_LIFETIME_MS) {
    if (!firebaseLogin()) return;
  }

  doc["ts"][".sv"] = "timestamp";   // Firebase fills in server time
  String json;
  serializeJson(doc, json);

  int c1 = firebaseSend("PUT", String("latest/") + id, json);
  int c2 = firebaseSend("POST", String("readings/") + id, json);
  Serial.printf(" Firebase : latest=%s  history=%s\n", httpText(c1).c_str(), httpText(c2).c_str());
}

// ---------- Alerts -> Firebase alerts/ + Discord ----------
// `type` is one of ALERT_TYPES in dashboard/src/lib/config.ts. settings/alerts/{type} = false
// turns Discord off for that type (missing = on); the alert still shows on the dashboard.
#ifndef DISCORD_WEBHOOK_URL
#define DISCORD_WEBHOOK_URL ""
#endif

const char *DASHBOARD_URL       = "https://shark-tank-83aaf.web.app";
const bool  DISCORD_PING_ON_CRIT = false;   // true = critical alerts also ping @here

// Extra name/value boxes under an alert (Discord only; the dashboard gets just the title)
struct AlertField { const char *name; String value; };

// Category line at the top of the card (same ids as ALERT_TYPES in dashboard/src/lib/config.ts)
const char *alertCategory(const char *type) {
  if (!strcmp(type, "water_quality")) return "💧  Water quality";
  if (!strcmp(type, "trend"))         return "📈  AI trend";
  if (!strcmp(type, "food_low"))      return "🍤  Food container";
  if (!strcmp(type, "tanks"))         return "🌊  Water level";
  if (!strcmp(type, "offline"))       return "📡  Connection";
  if (!strcmp(type, "water_change"))  return "🔄  Water change";
  if (!strcmp(type, "sensor_fault"))  return "🔌  Sensor fault";
  return "🐟  Aquarium";
}

// "`████████░░` 80%"
String levelBar(int pct) {
  pct = constrain(pct, 0, 100);
  int filled = (pct + 5) / 10;
  String s = "`";
  for (int i = 0; i < 10; i++) s += i < filled ? "█" : "░";
  return s + "`  **" + pct + "%**";
}

// "3d 4h" / "2h 05m" / "4m 10s"
String uptimeText() {
  uint32_t s = millis() / 1000;
  char buf[16];
  if (s >= 86400)     snprintf(buf, sizeof(buf), "%lud %luh", (unsigned long)(s / 86400), (unsigned long)(s / 3600 % 24));
  else if (s >= 3600) snprintf(buf, sizeof(buf), "%luh %02lum", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60));
  else                snprintf(buf, sizeof(buf), "%lum %02lus", (unsigned long)(s / 60), (unsigned long)(s % 60));
  return buf;
}

// Sends the alert as an embed card:
//   ┃ 💧  Water quality                      <- category (author line)
//   ┃ pH is out of the safe range: 8.10      <- title, links to the dashboard
//   ┃ Status        Reading     Safe range   <- inline fields
//   ┃ 🟠 Warning    8.10        6.50-7.50
//   ┃ SharkTank Gateway • up 2h 05m • today at 14:32
// The side bar is red / amber / green by level.
bool sendDiscord(const char *type, const char *level, const String &title,
                 std::initializer_list<AlertField> fields) {
  if (strlen(DISCORD_WEBHOOK_URL) == 0 || WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.begin(client, DISCORD_WEBHOOK_URL);
  http.addHeader("Content-Type", "application/json");

  bool crit = !strcmp(level, "crit"), warn = !strcmp(level, "warn");
  const char *status = crit ? "🔴  **Critical**" : warn ? "🟠  **Warning**" : "🟢  **Normal**";
  uint32_t color     = crit ? 0xED4245 : warn ? 0xFAA61A : 0x57F287;

  JsonDocument doc;
  doc["username"] = "Smart Aquarium";
  bool ping = crit && DISCORD_PING_ON_CRIT;
  if (ping) doc["content"] = "@here";
  JsonArray parse = doc["allowed_mentions"]["parse"].to<JsonArray>();   // empty = never ping by accident
  if (ping) parse.add("everyone");

  JsonObject e = doc["embeds"].add<JsonObject>();
  e["author"]["name"] = alertCategory(type);
  e["title"] = title;
  e["url"]   = DASHBOARD_URL;
  e["color"] = color;

  JsonArray fs = e["fields"].to<JsonArray>();
  JsonObject f = fs.add<JsonObject>();
  f["name"] = "Status";  f["value"] = status;  f["inline"] = true;
  for (const AlertField &x : fields) {
    JsonObject g = fs.add<JsonObject>();
    g["name"] = x.name;  g["value"] = x.value;  g["inline"] = true;
  }

  e["footer"]["text"] = "SharkTank Gateway  •  up " + uptimeText();
  time_t now = time(nullptr);
  if (now > 1700000000) {   // NTP synced: Discord shows it in each reader's local time
    char iso[25];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    e["timestamp"] = iso;
  }

  String body;
  serializeJson(doc, body);

  int code = http.POST(body);
  http.end();
  bool ok = code == 200 || code == 204;   // Discord answers 204 No Content
  if (!ok) Serial.printf(" Discord  : failed (%s)\n", httpText(code).c_str());
  return ok;
}

bool discordEnabled(const char *type) {
  String body;
  if (firebaseSend("GET", String("settings/alerts/") + type, "", &body) != 200) return true;
  body.trim();
  return body != "false";
}

void raiseAlert(const char *type, const char *level, const String &title,
                std::initializer_list<AlertField> fields = {}) {
  Serial.printf(" ALERT    : [%s] %s\n", level, title.c_str());
  if (!ensureToken()) return;   // offline: the alert is lost (it is also in the serial log)
  bool sent = discordEnabled(type) && sendDiscord(type, level, title, fields);

  JsonDocument doc;
  doc["title"]   = title;
  doc["level"]   = level;
  doc["type"]    = type;
  doc["discord"] = sent;
  doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);
  firebaseSend("POST", "alerts", json);
}

// Debounced on/off condition: changes state only after `need` checks in a row
// disagree with it. Returns +1 when it turns on, -1 when it turns off, 0 otherwise.
struct Watch {
  bool active = false;
  uint8_t streak = 0;
};

int updateWatch(Watch &w, bool bad, uint8_t need) {
  if (bad == w.active) { w.streak = 0; return 0; }
  if (++w.streak < need) return 0;
  w.active = bad;
  w.streak = 0;
  return bad ? 1 : -1;
}

// Safe ranges: keep lo/hi in step with METRICS in dashboard/src/lib/config.ts.
// margin = hysteresis: once an alert is on, the value must come back inside the range
// by this much before "back to normal" is sent, so a reading sitting on the limit
// doesn't send a Discord message every minute. A lower limit of 0 means "no lower
// limit", so no margin is applied on that side.
struct Range { const char *name; float lo, hi, margin; const char *unit; int decimals; };
const Range PH_RANGE   = {"pH",         6.5, 7.5, 0.15, "",     2};
const Range TDS_RANGE  = {"TDS",        0,   400, 20,   " ppm", 0};
const Range TURB_RANGE = {"Turbidity",  0,   10,  1,    " NTU", 1};
const Range TEMP_RANGE = {"Water temp", 24,  28,  0.3,  " C",   1};
const uint8_t QUALITY_CONFIRM = 3;   // readings in a row (5 s apart) before alerting / clearing

bool outOfRange(const Range &r, float v, bool alertOn) {
  float m = alertOn ? r.margin : 0;
  float lo = r.lo > 0 ? r.lo + m : r.lo;
  return v < lo || v > r.hi - m;
}

Watch phWatch, tdsWatch, turbWatch, tempWatch; // value out of range
Watch phFault, tdsFault, turbFault, tempFault; // sensor flag set
Watch nodeOffline, foodLow, aquariumLow;

void checkRange(const Range &r, Watch &w, bool ok, float v) {
  if (!ok) return;   // a dead sensor is reported by checkFault instead
  int e = updateWatch(w, outOfRange(r, v, w.active), QUALITY_CONFIRM);
  String val = String(v, r.decimals) + r.unit;
  String safe = String(r.lo, r.decimals) + " – " + String(r.hi, r.decimals) + r.unit;
  if (e > 0) raiseAlert("water_quality", "warn", String(r.name) + " is out of the safe range: " + val +
                        " (safe " + String(r.lo, r.decimals) + "-" + String(r.hi, r.decimals) + r.unit + ")",
                        {{"Reading", "**" + val + "**"}, {"Safe range", safe}});
  if (e < 0) raiseAlert("water_quality", "info", String(r.name) + " is back to normal: " + val,
                        {{"Reading", "**" + val + "**"}, {"Safe range", safe}});
}

void checkFault(const char *name, Watch &w, bool ok) {
  int e = updateWatch(w, !ok, 2);
  if (e > 0) raiseAlert("sensor_fault", "warn", String(name) + " sensor is not responding (unplugged?)");
  if (e < 0) raiseAlert("sensor_fault", "info", String(name) + " sensor is working again");
}

// ---------- Water temperature (DS18B20 on the gateway) ----------
// DATA (yellow) -> D4, with a 4.7k resistor from DATA to 3V3; red -> 3V3, black -> GND.
// The sensor node has no temp probe, so its readings arrive with FLAG_TEMP_FAIL; the
// gateway fills in this value before uploading them (see handleReading).
const int PIN_WATER_TEMP = 4;           // D4
const uint32_t TEMP_STALE_MS = 30000;   // a value older than this is not used
OneWire oneWire(PIN_WATER_TEMP);
DallasTemperature tempSensor(&oneWire);
float    waterTempC = NAN;
uint32_t waterTempAt = 0;
bool     tempRequested = false;
uint32_t tempRequestedAt = 0;

void setupWaterTemp() {
  pinMode(PIN_WATER_TEMP, INPUT_PULLUP);
  tempSensor.begin();
  tempSensor.setWaitForConversion(false);   // don't block the loop for ~750 ms per reading
  int n = tempSensor.getDeviceCount();
  Serial.printf(" WaterTemp: %d DS18B20 on D%d%s\n", n, PIN_WATER_TEMP,
                n == 0 ? "  <-- not found: check DATA->D4, 4.7k to 3V3, red->3V3" : "");
}

// Call often: starts a conversion, and picks the result up ~800 ms later
void pollWaterTemp() {
  if (!tempRequested) {
    tempSensor.requestTemperatures();
    tempRequested = true;
    tempRequestedAt = millis();
    return;
  }
  if (millis() - tempRequestedAt < 800) return;
  tempRequested = false;

  float t = tempSensor.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t == 85.0) {   // -127 = no sensor, 85 = power-on value
    static uint32_t lastErr = 0;
    if (millis() - lastErr > 30000) {
      lastErr = millis();
      Serial.printf(" WaterTemp: read error (%.0f) - check D4 wiring / 4.7k pull-up\n", t);
    }
    return;
  }
  waterTempC = t;
  waterTempAt = millis();
}

bool waterTempValid() { return waterTempAt != 0 && millis() - waterTempAt < TEMP_STALE_MS; }

// Same DFRobot formula as the sensor node, so TDS can be re-compensated with the real temp
float voltageToTDS(float voltage, float tempC) {
  float compV = voltage / (1.0 + 0.02 * (tempC - 25.0));
  float tds = (133.42 * compV * compV * compV - 255.86 * compV * compV + 857.39 * compV) * 0.5;
  return tds < 0 ? 0 : tds;
}

// ---------- Ultrasonic level sensors (HC-SR04) ----------
// VCC -> VIN (5 V), GND -> GND. Each Echo goes through a divider (5 V -> 3.3 V):
//   Echo --[10k]--+-- GPIO --[20k]-- GND
// Test them on their own with: pio run -e ultrasonic_test -t upload -t monitor
const int PIN_FOOD_TRIG  = 19;   // D19
const int PIN_FOOD_ECHO  = 18;   // D18
const int PIN_WATER_TRIG = 17;   // TX2
const int PIN_WATER_ECHO = 16;   // RX2

struct Sonar { int trig; int echo; };
const Sonar foodSonar  = {PIN_FOOD_TRIG,  PIN_FOOD_ECHO};
const Sonar waterSonar = {PIN_WATER_TRIG, PIN_WATER_ECHO};

void sonarSetup(const Sonar &s) {
  pinMode(s.trig, OUTPUT);
  digitalWrite(s.trig, LOW);
  pinMode(s.echo, INPUT);
}

// One ping: distance in mm, or -1 if no echo / closer than 2 cm
long sonarPingMm(const Sonar &s) {
  digitalWrite(s.trig, LOW);
  delayMicroseconds(2);
  digitalWrite(s.trig, HIGH);
  delayMicroseconds(10);
  digitalWrite(s.trig, LOW);
  unsigned long us = pulseIn(s.echo, HIGH, 30000);   // 30 ms timeout (~5 m)
  if (us == 0) return -1;
  long mm = (long)(us * 0.343f / 2);                  // speed of sound 0.343 mm/us, there and back
  return mm < 20 ? -1 : mm;
}

// Median of 3 pings, 60 ms apart, or -1 if none came back
long sonarReadMm(const Sonar &s) {
  long v[3];
  int got = 0;
  for (int i = 0; i < 3; i++) {
    long mm = sonarPingMm(s);
    if (mm > 0) v[got++] = mm;
    delay(60);
  }
  if (got == 0) return -1;
  for (int i = 0; i < got; i++)
    for (int j = i + 1; j < got; j++)
      if (v[j] < v[i]) { long t = v[i]; v[i] = v[j]; v[j] = t; }
  return v[got / 2];
}

// Calibration: distance from the sensor down to the surface, in mm.
//   *_EMPTY_MM : measured with the container / aquarium empty
//   *_FULL_MM  : measured when full. 0 = not measured yet: the level is sent only
//                as mm above empty, with no % and no "low" alert.
// This is the only place these numbers live; the dashboard shows what the gateway sends.
const long FOOD_EMPTY_MM     = 150;   // TODO: put the measured value here
const long FOOD_FULL_MM      = 0;
const int  FOOD_LOW_PCT      = 20;    // same as FOOD_LOW_PCT in dashboard/src/lib/config.ts

const long AQUARIUM_EMPTY_MM = 300;   // TODO: put the measured value here
const long AQUARIUM_FULL_MM  = 0;
const int  AQUARIUM_LOW_PCT  = 60;

long foodMm  = -1;   // last readings, -1 = no echo
long waterMm = -1;


// Height of the contents above the empty level (mm)
long levelAboveEmpty(long distMm, long emptyMm) { return max(0L, emptyMm - distMm); }

// % full, or -1 when the full level has not been measured yet
int levelPercent(long distMm, long emptyMm, long fullMm) {
  if (fullMm <= 0 || fullMm >= emptyMm) return -1;
  float p = (float)(emptyMm - distMm) / (emptyMm - fullMm) * 100;
  return constrain((int)lroundf(p), 0, 100);
}

int foodPercent(long mm)  { return levelPercent(mm, FOOD_EMPTY_MM, FOOD_FULL_MM); }
int waterPercent(long mm) { return levelPercent(mm, AQUARIUM_EMPTY_MM, AQUARIUM_FULL_MM); }

void readLevels() {
  foodMm  = sonarReadMm(foodSonar);   // median of 3 pings, 60 ms apart
  waterMm = sonarReadMm(waterSonar);
  Serial.printf(" LEVEL    : food %ld mm%s  water %ld mm%s\n",
                foodMm, foodMm < 0 ? " (no echo)" : "", waterMm, waterMm < 0 ? " (no echo)" : "");

  // "Low" alerts need a %, so they only run once the full level is set.
  // 10 points of hysteresis so a level right at the limit doesn't flap.
  if (foodMm > 0 && foodPercent(foodMm) >= 0) {
    int pct = foodPercent(foodMm);
    int e = updateWatch(foodLow, pct < (foodLow.active ? FOOD_LOW_PCT + 10 : FOOD_LOW_PCT), 2);
    if (e > 0) raiseAlert("food_low", "warn", "Food container is low (" + String(pct) + "%)", {{"Food left", levelBar(pct)}});
    if (e < 0) raiseAlert("food_low", "info", "Food container refilled (" + String(pct) + "%)", {{"Food left", levelBar(pct)}});
  }
  if (waterMm > 0 && waterPercent(waterMm) >= 0) {
    int pct = waterPercent(waterMm);
    int e = updateWatch(aquariumLow, pct < (aquariumLow.active ? AQUARIUM_LOW_PCT + 10 : AQUARIUM_LOW_PCT), 2);
    if (e > 0) raiseAlert("tanks", "crit", "Aquarium water level is low (" + String(pct) + "%) - check for leaks",
                          {{"Water level", levelBar(pct)}});
    if (e < 0) raiseAlert("tanks", "info", "Aquarium water level is back to normal (" + String(pct) + "%)",
                          {{"Water level", levelBar(pct)}});
  }
}

// Heartbeat: the dashboard shows "Gateway online" only while latest/gateway.ts is < 30 s old
void uploadGatewayStatus() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (idToken.isEmpty() || millis() - tokenAt > TOKEN_LIFETIME_MS) {
    if (!firebaseLogin()) return;
  }
  JsonDocument doc;
  doc["node"] = "gateway";
  doc["rssi"] = WiFi.RSSI();
  doc["uptime_s"] = millis() / 1000;
  // Raw distances + height above empty; % only when the full level is set
  if (waterMm > 0) {
    doc["distance_mm"]    = waterMm;
    doc["water_level_mm"] = levelAboveEmpty(waterMm, AQUARIUM_EMPTY_MM);
    if (waterPercent(waterMm) >= 0) doc["water_pct"] = waterPercent(waterMm);
  }
  if (foodMm > 0) {
    doc["food_mm"]       = foodMm;
    doc["food_level_mm"] = levelAboveEmpty(foodMm, FOOD_EMPTY_MM);
  }
  doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);

  int code = firebaseSend("PUT", "latest/gateway", json);
  if (code != 200) Serial.printf(" Firebase : gateway status failed (%s)\n", httpText(code).c_str());

  // tanks/food %: PATCH so tanks/fresh and tanks/waste are left alone.
  // Without a full level, write null to remove an old % instead of leaving it stale.
  if (foodMm > 0) {
    JsonDocument t;
    int pct = foodPercent(foodMm);
    if (pct >= 0) t["food"] = pct;
    else          t["food"] = nullptr;
    String tj;
    serializeJson(t, tj);
    firebaseSend("PATCH", "tanks", tj);
  }
}

// ---------- Pumps (relays) + emergency stop ----------
// Dashboard switch   -> writes control/{drain|refill} = {on, by, ts}
// Dashboard E-stop   -> writes control/estop = {on, by, ts} and pushes commands/{estop|resume}
// Gateway reports    -> devices/{drain|refill} = {on, note?, ts}  (dashboard shows this)
const int  PIN_DRAIN  = 32;          // D32 -> relay IN1 (drain pump)
const int  PIN_REFILL = 33;          // D33 -> relay IN2 (refill pump)
const bool RELAY_ACTIVE_LOW = false; // BA053 12V 2-ch module, jumper set to HIGH: IN = HIGH (3.3V) -> relay ON

const uint32_t CONTROL_POLL_MS  = 1500;          // how often to read control/ from Firebase
const uint32_t COMMAND_POLL_MS  = 5000;          // how often to read commands/
const uint32_t PUMP_MAX_RUN_MS  = 5UL * 60 * 1000;  // safety: a pump never runs longer than this in one go
const uint32_t FAILSAFE_MS      = 30000;         // safety: pumps off if Firebase can't be reached this long

struct Pump {
  const char *id;
  const char *name;
  int pin;
  bool on;
  uint32_t onSince;
  bool clearControl;   // gateway turned it off by itself -> also set control/{id}.on = false
};
Pump pumps[] = {
  {"drain",  "Drain pump",  PIN_DRAIN,  false, 0, false},
  {"refill", "Refill pump", PIN_REFILL, false, 0, false},
};
bool estopOn = false;
uint32_t lastControlOk = 0;

void writeRelay(int pin, bool on) {
  digitalWrite(pin, (on != RELAY_ACTIVE_LOW) ? HIGH : LOW);
}

void setupPumps() {
  for (auto &p : pumps) {
    writeRelay(p.pin, false);   // set the OFF level before enabling the output, so the pump doesn't kick on at boot
    pinMode(p.pin, OUTPUT);
    writeRelay(p.pin, false);
  }
}

void reportPump(Pump &p, const char *note) {
  if (!ensureToken()) return;
  JsonDocument doc;
  doc["on"] = p.on;
  if (note) doc["note"] = note;
  doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);
  firebaseSend("PUT", String("devices/") + p.id, json);
}

// Write control/{id}.on = false so the dashboard switch goes off and the pump
// does not start again by itself (after e-stop, timeout or failsafe).
bool clearControl(Pump &p) {
  if (!ensureToken()) return false;
  JsonDocument doc;
  doc["on"] = false;
  doc["by"] = "gateway";
  doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);
  return firebaseSend("PUT", String("control/") + p.id, json) == 200;
}

void setPump(Pump &p, bool on, const char *note = nullptr) {
  if (p.on == on) return;
  p.on = on;
  p.onSince = millis();
  writeRelay(p.pin, on);
  Serial.printf(" PUMP     : %s %s%s%s\n", p.name, on ? "ON" : "OFF", note ? "  - " : "", note ? note : "");
  reportPump(p, note);
}

// Turn a pump off because of a safety rule (not because the dashboard asked)
void forceOff(Pump &p, const char *note) {
  setPump(p, false, note);
  p.clearControl = !clearControl(p);   // if offline, pollControl() retries later
}

void pollControl() {
  if (!ensureToken()) return;
  String body;
  int code = firebaseSend("GET", "control", "", &body);
  if (code != 200) return;
  lastControlOk = millis();

  JsonDocument doc;
  if (deserializeJson(doc, body)) return;   // "null" when nothing has been written yet -> doc stays empty

  bool estopNow = doc["estop"]["on"] | false;
  if (estopNow != estopOn) {
    estopOn = estopNow;
    if (estopOn) {
      const char *by = doc["estop"]["by"] | "?";
      Serial.printf(" E-STOP   : ON (by %s) - all pumps off\n", by);
      for (auto &p : pumps) forceOff(p, "Stopped by emergency stop");
    } else {
      Serial.println(" E-STOP   : released - pumps stay off until switched on again");
      for (auto &p : pumps) reportPump(p, nullptr);   // clear the "emergency stop" note
    }
  }
  if (estopOn) return;   // ignore every switch while the e-stop is on

  for (auto &p : pumps) {
    if (p.clearControl) { p.clearControl = !clearControl(p); continue; }
    bool want = doc[p.id]["on"] | false;
    setPump(p, want);
  }
}

// ---------- Feeder (SG90 360 deg servo) ----------
// Signal (orange) -> D26, red -> VIN (5 V), brown -> GND.
// A 360 servo can't go to an angle: write() sets the speed (90 = stop).
// One portion = turn one way, short pause, turn back, then detach() to stop.
// Tune the numbers with: pio run -e servo_test -t upload -t monitor
const int PIN_FEEDER        = 26;
const int FEEDER_SPEED      = 110;   // turn one way (90 = stop, further from 90 = faster)
const int FEEDER_TIME_MS    = 400;   // how long it turns one way
const int FEEDER_BACK_SPEED = 80;    // turn back (below 90 = other way)
const int FEEDER_BACK_MS    = 400;   // how long it turns back
const int FEEDER_PAUSE_MS   = 300;   // pause between portions
const int FEEDER_MAX_PORTIONS = 5;
Servo feederServo;

// Stop: cut the signal and hold the pin LOW
void feederStop() {
  if (feederServo.attached()) feederServo.detach();
  pinMode(PIN_FEEDER, OUTPUT);
  digitalWrite(PIN_FEEDER, LOW);
}

void feederSpin(int speed, int ms) {
  feederServo.attach(PIN_FEEDER);
  feederServo.write(speed);
  delay(ms);
  feederStop();
}

void feederDispense(int portions) {
  for (int i = 0; i < portions; i++) {
    feederSpin(FEEDER_SPEED, FEEDER_TIME_MS);        // turn one way
    delay(300);
    feederSpin(FEEDER_BACK_SPEED, FEEDER_BACK_MS);   // turn back
    if (i < portions - 1) delay(FEEDER_PAUSE_MS);
  }
}

void setupFeeder() { feederStop(); }   // make sure it is not spinning at boot

void reportFeeder(bool on, const char *note = nullptr) {
  if (!ensureToken()) return;
  JsonDocument doc;
  doc["on"] = on;
  if (note) doc["note"] = note;
  doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);
  firebaseSend("PUT", "devices/feeder", json);
}

// settings/schedule/portions, default 1
int readPortions() {
  String body;
  if (firebaseSend("GET", "settings/schedule/portions", "", &body) != 200) return 1;
  int n = body.toInt();   // "null" -> 0
  return constrain(n > 0 ? n : 1, 1, FEEDER_MAX_PORTIONS);
}

void feed(int portions, const char *by) {
  if (estopOn) {
    Serial.println(" FEEDER   : skipped - emergency stop is on");
    reportFeeder(false, "Not fed: emergency stop is on");
    return;
  }
  Serial.printf(" FEEDER   : %d portion(s) (by %s)\n", portions, by);
  reportFeeder(true);

  feederDispense(portions);

  reportFeeder(false);
  JsonDocument log;
  log["portions"] = portions;
  log["by"] = by;
  log["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(log, json);
  firebaseSend("POST", "feed_log", json);
}

// ---------- Real time (for command expiry) ----------
const uint64_t COMMAND_TTL_MS = 60000;   // same as COMMAND_TTL_MS in dashboard/src/lib/config.ts

uint64_t nowMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

bool clockSynced() { return time(nullptr) > 1700000000; }   // NTP has set the clock

// The dashboard pushes commands/{id} = {cmd, by, ts}. The e-stop state itself comes
// from control/estop, so estop/resume commands are only logged and removed.
// feed: run it unless it is older than COMMAND_TTL_MS (pressed while the gateway was
// offline), see dashboard/SCHEMA.md. water_change is left for a feature not built yet.
void pollCommands() {
  if (!ensureToken()) return;
  String body;
  if (firebaseSend("GET", "commands", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body) || !doc.is<JsonObject>()) return;

  for (JsonPair kv : doc.as<JsonObject>()) {
    const char *cmd = kv.value()["cmd"] | "";
    const char *by  = kv.value()["by"] | "?";
    String path = String("commands/") + kv.key().c_str();

    if (strcmp(cmd, "estop") == 0 || strcmp(cmd, "resume") == 0) {
      Serial.printf(" COMMAND  : %s (by %s)\n", cmd, by);
      firebaseSend("DELETE", path, "");
    } else if (strcmp(cmd, "feed") == 0) {
      if (!clockSynced()) continue;   // can't tell its age yet; NTP syncs within seconds
      uint64_t ts = kv.value()["ts"] | (uint64_t)0;
      bool tooOld = ts == 0 || nowMs() > ts + COMMAND_TTL_MS;
      firebaseSend("DELETE", path, "");   // remove first, so a reboot mid-feed can't feed twice
      if (tooOld) {
        Serial.printf(" COMMAND  : feed (by %s) dropped - older than %lu s\n", by, (unsigned long)(COMMAND_TTL_MS / 1000));
        continue;
      }
      // Portions picked on the dashboard; else settings/schedule/portions
      int portions = kv.value()["portions"] | 0;
      portions = portions > 0 ? constrain(portions, 1, FEEDER_MAX_PORTIONS) : readPortions();
      String who = by;
      feed(portions, who.c_str());
    }
  }
}

// settings/schedule/feed_times = ["08:00", "18:00"] (local time, set on the dashboard).
// Checked every FEED_SCHEDULE_POLL_MS; each slot runs once per day.
const uint32_t FEED_SCHEDULE_POLL_MS = 20000;

void checkFeedSchedule() {
  if (!clockSynced() || !ensureToken()) return;
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  char hhmm[6], slot[16];
  strftime(hhmm, sizeof(hhmm), "%H:%M", &lt);
  strftime(slot, sizeof(slot), "%Y%m%d%H%M", &lt);
  static String lastSlot;
  if (lastSlot == slot) return;

  String body;
  if (firebaseSend("GET", "settings/schedule/feed_times", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;
  for (JsonVariant v : doc.as<JsonArray>()) {
    if (strcmp(v | "", hhmm) == 0) {
      lastSlot = slot;
      feed(readPortions(), "schedule");
      return;
    }
  }
}

void checkPumpSafety() {
  for (auto &p : pumps) {
    if (!p.on) continue;
    if (millis() - p.onSince > PUMP_MAX_RUN_MS) {
      Serial.printf(" SAFETY   : %s ran %lu min - turning off\n", p.name, (unsigned long)(PUMP_MAX_RUN_MS / 60000));
      forceOff(p, "Stopped: max run time reached");
    } else if (millis() - lastControlOk > FAILSAFE_MS) {
      Serial.printf(" SAFETY   : no contact with Firebase for %lu s - %s off\n",
                    (unsigned long)(FAILSAFE_MS / 1000), p.name);
      setPump(p, false);
      p.clearControl = true;   // switch the dashboard off once we're back online
    }
  }
}

// ---------- Wi-Fi ----------
void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);             // power save makes the radio miss ESP-NOW packets
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf(" Connecting to Wi-Fi '%s'", WIFI_SSID);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf(" Wi-Fi    : OK  IP %s  channel %d\n", WiFi.localIP().toString().c_str(), WiFi.channel());
  } else {
    Serial.println(" Wi-Fi    : not connected - terminal only, will keep retrying");
    esp_wifi_set_promiscuous(true);
    esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
  }
}

// ---------- ESP-NOW receive (runs in Wi-Fi task: keep it short) ----------
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t *, const uint8_t *data, int len) {
#else
void onRecv(const uint8_t *, const uint8_t *data, int len) {
#endif
  if (len != sizeof(NodeReading)) return;
  if (((const NodeReading *)data)->version != MSG_VERSION) return;
  xQueueSend(rxQueue, data, 0);  // drop if queue full
}

NodeStats *statsFor(const char *id) {
  for (auto &s : stats)
    if (s.seen && strncmp(s.id, id, sizeof(s.id)) == 0) return &s;
  for (auto &s : stats)
    if (!s.seen) { s.seen = true; strncpy(s.id, id, sizeof(s.id) - 1); return &s; }
  return nullptr;
}

// ---------- Printing ----------
void hr() { Serial.println("=================================================="); }

void printValue(const char *name, bool ok, float value, const char *unit, int decimals, float volt, bool showVolt) {
  Serial.printf(" %-11s: ", name);
  if (ok) Serial.printf("%.*f %s", decimals, value, unit);
  else    Serial.print("--  (sensor error)");
  if (showVolt) Serial.printf("   [%.3f V]", volt);
  Serial.println();
}

void handleReading(NodeReading &r) {
  r.nodeId[sizeof(r.nodeId) - 1] = '\0';

  NodeStats *s = statsFor(r.nodeId);
  if (s) {
    if (s->received > 0 && r.seq < s->lastSeq) { s->received = 0; s->lost = 0; }      // node rebooted
    if (s->received > 0 && r.seq > s->lastSeq + 1) s->lost += r.seq - s->lastSeq - 1;
    s->lastSeq = r.seq;
    s->received++;
  }

  // Water temp is measured here on the gateway, not on the node: put it into the reading,
  // and redo the node's TDS (which assumed 25 C) with the real temperature.
  if (waterTempValid()) {
    r.waterTempC = waterTempC;
    r.flags &= ~FLAG_TEMP_FAIL;
    if (!(r.flags & FLAG_TDS_FAIL)) r.tdsPpm = voltageToTDS(r.tdsVolt, waterTempC);
  } else {
    r.flags |= FLAG_TEMP_FAIL;
  }

  bool tempOk = !(r.flags & FLAG_TEMP_FAIL);
  bool phOk   = !(r.flags & FLAG_PH_FAIL);
  bool turbOk = !(r.flags & FLAG_TURB_FAIL);
  bool tdsOk  = !(r.flags & FLAG_TDS_FAIL);

  uint32_t up = r.uptimeMs / 1000;
  hr();
  Serial.printf(" FROM %s   reading #%lu   node uptime %02lu:%02lu:%02lu\n",
                r.nodeId, (unsigned long)r.seq,
                (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60), (unsigned long)(up % 60));
  if (s) {
    uint32_t total = s->received + s->lost;
    Serial.printf(" received %lu   lost %lu   (%.1f%% loss)\n",
                  (unsigned long)s->received, (unsigned long)s->lost,
                  total ? 100.0 * s->lost / total : 0.0);
  }
  Serial.println(" --------------------------------------------------");
  printValue("Water temp", tempOk, r.waterTempC,   "C",   2, 0,          false);
  printValue("pH",         phOk,   r.ph,           "",    2, r.phVolt,   true);
  printValue("Turbidity",  turbOk, r.turbidityNtu, "NTU", 1, r.turbVolt, true);
  printValue("TDS",        tdsOk,  r.tdsPpm,       "ppm", 1, r.tdsVolt,  true);

  // ---- Upload (shape from shark-tank-dashboard/SCHEMA.md; a failed sensor is left out) ----
  JsonDocument doc;
  doc["node"] = r.nodeId;
  doc["seq"]  = r.seq;
  if (phOk)   doc["ph"] = r.ph;
  if (tempOk) doc["water_temp"] = r.waterTempC;
  if (turbOk) doc["turbidity"] = r.turbidityNtu;
  if (tdsOk)  doc["tds"] = r.tdsPpm;
  doc["ph_v"]   = r.phVolt;
  doc["turb_v"] = r.turbVolt;
  doc["tds_v"]  = r.tdsVolt;
  doc["temp_ok"] = tempOk;
  doc["ph_ok"]   = phOk;
  doc["turb_ok"] = turbOk;
  doc["tds_ok"]  = tdsOk;
  if (s) {
    doc["rx"]   = s->received;
    doc["lost"] = s->lost;
  }
  upload(r.nodeId, doc);

  // ---- Alerts ----
  checkFault("Water temp", tempFault, tempOk);
  checkRange(TEMP_RANGE, tempWatch, tempOk, r.waterTempC);
  checkFault("pH", phFault, phOk);
  checkFault("Turbidity", turbFault, turbOk);
  checkFault("TDS", tdsFault, tdsOk);
  checkRange(PH_RANGE, phWatch, phOk, r.ph);
  checkRange(TURB_RANGE, turbWatch, turbOk, r.turbidityNtu);
  checkRange(TDS_RANGE, tdsWatch, tdsOk, r.tdsPpm);
}

// ---------- Setup ----------
void setup() {
  setupPumps();   // first thing: relays OFF

  Serial.begin(115200);
  delay(300);
  Serial.println();

  setupFeeder();
  sonarSetup(foodSonar);
  sonarSetup(waterSonar);
  setupWaterTemp();

  connectWifi();
  configTime(7 * 3600, 0, "pool.ntp.org", "time.google.com");   // real time for command expiry

  rxQueue = xQueueCreate(16, sizeof(NodeReading));

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init failed - restarting...");
    delay(1000);
    ESP.restart();
  }
  esp_now_register_recv_cb(onRecv);

  hr();
  Serial.println(" SMART AQUARIUM - GATEWAY");
  Serial.printf(" MAC      : %s   <-- ใส่ค่านี้ใน GATEWAY_MAC ของ sensor-node\n", WiFi.macAddress().c_str());
  Serial.printf(" ESP-NOW  : channel %d, waiting for sensor nodes...\n", WiFi.channel());
  hr();

  if (WiFi.status() == WL_CONNECTED && firebaseLogin()) {
    // After a reboot the pumps always start OFF: reset the dashboard switches to match,
    // so a pump that was on before the reboot doesn't start again by itself.
    for (auto &p : pumps) {
      p.clearControl = !clearControl(p);
      reportPump(p, nullptr);
    }
  } else {
    for (auto &p : pumps) p.clearControl = true;
  }
  Serial.printf(" Pumps    : drain D%d, refill D%d (relay active %s)\n",
                PIN_DRAIN, PIN_REFILL, RELAY_ACTIVE_LOW ? "LOW" : "HIGH");
  Serial.printf(" Feeder   : 360 servo D%d, write(%d) %d ms, back write(%d) %d ms per portion\n",
                PIN_FEEDER, FEEDER_SPEED, FEEDER_TIME_MS, FEEDER_BACK_SPEED, FEEDER_BACK_MS);
  Serial.printf(" Sonar    : food trig D%d echo D%d, water trig D%d echo D%d\n",
                foodSonar.trig, foodSonar.echo, waterSonar.trig, waterSonar.echo);
  if (WiFi.status() == WL_CONNECTED && ensureToken()) {
    reportFeeder(false);
    raiseAlert("offline", "info", "Gateway started",
               {{"IP", WiFi.localIP().toString()}, {"Wi-Fi", String(WiFi.RSSI()) + " dBm"}});
  }
  lastRxMs = millis();
  lastControlOk = millis();
}

// ---------- Loop ----------
void loop() {
  pollWaterTemp();

  NodeReading r;
  if (xQueueReceive(rxQueue, &r, pdMS_TO_TICKS(100)) == pdTRUE) {
    handleReading(r);
    lastRxMs = millis();
  }

  static uint32_t lastControl = 0;
  if (millis() - lastControl >= CONTROL_POLL_MS) {
    lastControl = millis();
    pollControl();
  }
  checkPumpSafety();

  static uint32_t lastCommands = 0;
  if (millis() - lastCommands >= COMMAND_POLL_MS) {
    lastCommands = millis();
    pollCommands();
  }

  static uint32_t lastSchedule = 0;
  if (millis() - lastSchedule >= FEED_SCHEDULE_POLL_MS) {
    lastSchedule = millis();
    checkFeedSchedule();
  }

  static uint32_t lastStatus = 0;
  if (lastStatus == 0 || millis() - lastStatus >= GATEWAY_STATUS_MS) {
    lastStatus = millis();
    readLevels();
    uploadGatewayStatus();
  }

  int off = updateWatch(nodeOffline, millis() - lastRxMs > NODE_OFFLINE_MS, 1);
  if (off > 0) raiseAlert("offline", "crit", "Sensor node is offline (no data for " + String(NODE_OFFLINE_MS / 1000) + " s)");
  if (off < 0) raiseAlert("offline", "info", "Sensor node is back online");

  static uint32_t lastWarn = 0;
  if (millis() - lastRxMs > NO_DATA_WARN_MS && millis() - lastWarn > NO_DATA_WARN_MS) {
    lastWarn = millis();
    Serial.printf(" ... no data for %lu s (sensor node off / wrong GATEWAY_MAC?)\n",
                  (unsigned long)((millis() - lastRxMs) / 1000));
  }
}
