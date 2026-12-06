#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "message.h"
#include "secrets.h"  // WIFI_SSID, WIFI_PASS, FB_API_KEY, FB_DB_URL, FB_EMAIL, FB_PASSWORD

const uint8_t ESPNOW_CHANNEL = 1;          // only used if Wi-Fi does not connect
const uint32_t NO_DATA_WARN_MS = 15000;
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
  doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);

  int code = firebaseSend("PUT", "latest/gateway", json);
  if (code != 200) Serial.printf(" Firebase : gateway status failed (%s)\n", httpText(code).c_str());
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

// The dashboard pushes commands/{id} = {cmd, by, ts}. The e-stop state itself comes
// from control/estop, so here estop/resume commands are only logged and removed.
// Other commands (feed, water_change) are left for features that are not built yet.
void pollCommands() {
  if (!ensureToken()) return;
  String body;
  if (firebaseSend("GET", "commands", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body) || !doc.is<JsonObject>()) return;

  for (JsonPair kv : doc.as<JsonObject>()) {
    const char *cmd = kv.value()["cmd"] | "";
    if (strcmp(cmd, "estop") == 0 || strcmp(cmd, "resume") == 0) {
      Serial.printf(" COMMAND  : %s (by %s)\n", cmd, (const char *)(kv.value()["by"] | "?"));
      firebaseSend("DELETE", String("commands/") + kv.key().c_str(), "");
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
}

// ---------- Setup ----------
void setup() {
  setupPumps();   // first thing: relays OFF

  Serial.begin(115200);
  delay(300);
  Serial.println();

  connectWifi();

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
  lastRxMs = millis();
  lastControlOk = millis();
}

// ---------- Loop ----------
void loop() {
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

  static uint32_t lastStatus = 0;
  if (lastStatus == 0 || millis() - lastStatus >= GATEWAY_STATUS_MS) {
    lastStatus = millis();
    uploadGatewayStatus();
  }

  static uint32_t lastWarn = 0;
  if (millis() - lastRxMs > NO_DATA_WARN_MS && millis() - lastWarn > NO_DATA_WARN_MS) {
    lastWarn = millis();
    Serial.printf(" ... no data for %lu s (sensor node off / wrong GATEWAY_MAC?)\n",
                  (unsigned long)((millis() - lastRxMs) / 1000));
  }
}
