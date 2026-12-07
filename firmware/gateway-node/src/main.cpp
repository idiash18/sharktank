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
#include <LittleFS.h>
#include <sys/time.h>
#include <atomic>
#include <vector>
#include "message.h"
#include "secrets.h"  // WIFI_SSID, WIFI_PASS, FB_API_KEY, FB_DB_URL, FB_EMAIL, FB_PASSWORD
#include "root_ca.h"  // ROOT_CA_PEM: Google Trust Services roots for HTTPS

// ======================= FreeRTOS design (E1) =======================
//
//  Task         Prio  Stack   What it owns / does
//  controlTask   4    4096    relays + feeder servo; e-stop, pump max-run time, Firebase failsafe
//  rxTask        3    6144    readings from sensor nodes (rxQueue): packet stats, alerts, uploads
//  sensorTask    2    4096    gateway sensors: DS18B20 + 2x HC-SR04, level alerts, heartbeat
//  cloudTask     1    12288   the ONLY task that uses HTTPS: Firebase REST + Discord
//  loopTask      1    (8192)  Arduino loop(): prints stack/heap/queue stats every 30 s
//
//  Why these priorities (all tasks run on core 1; core 0 runs the Wi-Fi stack):
//   4 control : safety. A pump must stop on time even while a slow HTTPS call is running.
//   3 rx      : node data arrives every 5 s; the 16-slot rxQueue must not overflow.
//   2 sensor  : gateway sensors are slow (750 ms DS18B20 conversion, 10 s level period),
//               so a short delay costs nothing.
//   1 cloud   : each HTTPS request blocks for 0.3-5 s (TLS handshake, timeouts). At the
//               lowest priority every other task can preempt it.
//
//  How the tasks talk to each other:
//   onRecv (Wi-Fi task)  -- rxQueue      (NodeReading, 16) -->  rxTask
//   rx/sensor/control    -- cloudQueue   (CloudJob*,   32) -->  cloudTask  (fire and forget)
//   controlTask          -- urgentQueue  (CloudJob*,   16) -->  cloudTask  (pump/feeder state, sent before cloudQueue)
//   cloudTask            -- actuatorQueue(ActuatorCmd,  8) -->  controlTask (switches, feed)
//   sensorTask -> rxTask : water temperature, shared variables guarded by tempMutex
//   onEcho ISR (E2)      -- task notification -->            sensorTask  (HC-SR04 echo timed by interrupt)
//   cloudTask -> controlTask : resyncDevices flag (atomic) when the cloud is back after an outage (E4)
//
//  Only cloudTask touches Wi-Fi/HTTP, the Firebase token and the flash buffer (E4), so
//  those need no lock; only controlTask touches the relays, the servo and the e-stop state.
// ====================================================================

const uint8_t ESPNOW_CHANNEL = 1;          // only used if Wi-Fi does not connect
const uint32_t NO_DATA_WARN_MS = 15000;
const uint32_t NODE_OFFLINE_MS = 30000;    // Discord alert after this long without data (= dashboard ONLINE_WINDOW_MS)
const uint32_t GATEWAY_STATUS_MS = 10000;  // heartbeat to latest/gateway (dashboard online window is 30 s)

// ---------- RTOS objects ----------
const BaseType_t APP_CORE = 1;
const UBaseType_t PRIO_CONTROL = 4, PRIO_RX = 3, PRIO_SENSOR = 2, PRIO_CLOUD = 1;

QueueHandle_t     rxQueue;        // NodeReading   : ESP-NOW callback -> rxTask
QueueHandle_t     cloudQueue;     // CloudJob*     : any task -> cloudTask (readings, heartbeat, alerts)
QueueHandle_t     urgentQueue;    // CloudJob*     : controlTask -> cloudTask (pump/feeder state, sent first)
QueueHandle_t     actuatorQueue;  // ActuatorCmd   : cloudTask -> controlTask
SemaphoreHandle_t tempMutex;      // guards waterTempC + waterTempAt
TaskHandle_t      hControl, hRx, hSensor, hCloud;

std::atomic<uint32_t> jobsDropped{0};     // cloud jobs dropped because cloudQueue was full
std::atomic<uint32_t> readingsDropped{0}; // ESP-NOW readings dropped because rxQueue was full
std::atomic<uint32_t> jobsOffline{0};     // cloud jobs skipped while the cloud was down (not readings: those are stored)
std::atomic<bool>     resyncDevices{false}; // cloudTask -> controlTask: cloud is back, report the real pump/feeder state

struct NodeStats {
  bool     seen = false;
  char     id[8] = {0};
  uint32_t lastSeq = 0;
  uint32_t received = 0;
  uint32_t lost = 0;
};
NodeStats stats[8];   // rxTask only

// ---------- Firebase (Realtime Database REST API) - cloudTask only ----------
String   idToken;
uint32_t tokenAt = 0;
const uint32_t TOKEN_LIFETIME_MS = 50UL * 60 * 1000;   // Firebase tokens last 60 min; renew at 50

// ---------- Cloud up/down (E4) - cloudTask only ----------
// When the Internet or Firebase is down, every HTTPS call would block cloudTask for seconds
// (DNS/TLS timeouts) and the job queues would overflow. So after a network failure the
// cloud is marked DOWN: firebaseSend() returns CLOUD_OFFLINE at once, readings go to the
// flash buffer (see "Store-and-forward"), and only one probe request is let through every
// CLOUD_PROBE_MS. The first request that gets an answer from Firebase marks it UP again.
const int      CLOUD_OFFLINE  = -100;   // firebaseSend(): not tried, the cloud is down
const uint32_t CLOUD_PROBE_MS = 15000;

std::atomic<bool> cloudUp{true};        // written by cloudTask, read by loop() for the stats
uint32_t cloudDownAt    = 0;            // last failure (the next probe is CLOUD_PROBE_MS later)
uint32_t cloudDownSince = 0;            // start of this outage
bool     cloudCameBack  = false;        // set when the cloud is UP again; cloudTask reports it

String httpText(int code) {
  if (code == CLOUD_OFFLINE) return "cloud offline";
  return code > 0 ? String(code) : HTTPClient::errorToString(code);
}

void markCloudDown(const String &why) {
  if (cloudUp) {
    Serial.printf(" Cloud    : DOWN (%s) - readings are kept in flash until it is back\n", why.c_str());
    cloudDownSince = millis();
  }
  cloudUp = false;
  cloudDownAt = millis();
}

void markCloudUp() {
  if (cloudUp) return;
  cloudUp = true;
  cloudCameBack = true;
  Serial.printf(" Cloud    : UP again after %lu s\n", (unsigned long)((millis() - cloudDownSince) / 1000));
}

// May cloudTask try the network now? (yes when up, or when the next probe is due)
bool cloudReachable() {
  if (WiFi.status() != WL_CONNECTED) { markCloudDown("Wi-Fi not connected"); return false; }
  return cloudUp || millis() - cloudDownAt >= CLOUD_PROBE_MS;
}

bool firebaseLogin() {
  if (WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setCACert(ROOT_CA_PEM);   // verify the server certificate against ROOT_CA_PEM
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
  if (!cloudReachable()) return false;
  if (idToken.isEmpty() || millis() - tokenAt > TOKEN_LIFETIME_MS) {
    if (!firebaseLogin()) { markCloudDown("login failed"); return false; }
  }
  return true;
}

// method: "GET" reads, "PUT" overwrites the path, "POST" adds a child with a push id,
// "PATCH" updates some children, "DELETE" removes. If `response` is given, the reply body is stored in it.
//
// Keep-alive: the TLS connection to the database is kept open between requests (cloudTask
// only), so only the first request pays for the TLS handshake (~1 s with certificate checks);
// later ones take ~0.1-0.2 s. If the server closed the idle connection, the request fails
// with a negative code: drop the connection and try once more on a fresh one.
WiFiClientSecure fbClient;
HTTPClient       fbHttp;
bool             fbClientReady = false;

int firebaseRequest(const char *method, const String &path, const String &json, String *response) {
  fbHttp.begin(fbClient, String(FB_DB_URL) + "/" + path + ".json?auth=" + idToken);
  fbHttp.addHeader("Content-Type", "application/json");
  int code = fbHttp.sendRequest(method, json);
  if (code > 0) {
    String body = fbHttp.getString();   // always read the whole reply, so the next request starts clean
    if (response && code == 200) *response = body;
  }
  fbHttp.end();                         // keeps the connection open (keep-alive) when the server allows it
  if (code < 0) fbClient.stop();        // broken connection: next request opens a new one
  return code;
}

int firebaseSend(const char *method, const String &path, const String &json, String *response = nullptr) {
  if (!ensureToken()) return CLOUD_OFFLINE;
  if (!fbClientReady) {
    fbClient.setCACert(ROOT_CA_PEM);   // verify the server certificate against ROOT_CA_PEM
    fbHttp.setReuse(true);
    fbClientReady = true;
  }
  int code = firebaseRequest(method, path, json, response);
  if (code < 0) code = firebaseRequest(method, path, json, response);   // stale keep-alive -> retry once
  if (code == 401 && firebaseLogin())                                   // token expired early -> login, retry once
    code = firebaseRequest(method, path, json, response);
  if (code < 0 || code >= 500) markCloudDown(String(method) + " " + path + ": " + httpText(code));
  else                         markCloudUp();                          // Firebase answered
  return code;
}

// ---------- Cloud jobs: how the other tasks ask cloudTask to talk to the Internet ----------
// Extra name/value boxes under an alert (Discord only; the dashboard gets just the title)
struct AlertField { const char *name; String value; };

// One sensor-node reading for readings/{node} (history). Fixed size, so it can be stored
// as-is in the flash buffer (E4). Keep it the same, or delete /e4buf.bin, when changing it.
struct StoredReading {
  uint64_t tsMs;          // Unix ms when it was measured, 0 = NTP had not set the clock yet
  uint32_t bootId;        // random number per boot: tsMs can be worked out later only in the same boot
  uint32_t capturedMs;    // millis() when it was measured
  char     node[8];
  uint32_t seq, rx, lost;
  float    ph, temp, turb, tds, phV, turbV, tdsV;
  uint8_t  ok;            // bit 0 temp, 1 pH, 2 turbidity, 3 TDS
  bool     hasStats;      // rx/lost are valid
};

// A job is created with `new` by the sending task; the pointer goes through cloudQueue
// and cloudTask deletes it after running it (ownership moves with the pointer).
struct CloudJob {
  enum Kind : uint8_t { HTTP, ALERT, READING } kind;
  String method, path, body;          // HTTP: one Firebase request
  String type, level, title;          // ALERT: Firebase alerts/ + Discord
  std::vector<AlertField> fields;
  StoredReading rec;                  // READING: history, stored in flash if the cloud is down
};

// Never blocks: if the queue is full the job is dropped and counted (shown in the RTOS stats).
// urgent = pump/feeder state the user is waiting to see on the dashboard: it goes to
// urgentQueue, which cloudTask always empties before cloudQueue (readings, heartbeat,
// alerts). A separate FIFO queue (not xQueueSendToFront) keeps urgent jobs in order,
// so "on" then "off" can never arrive at Firebase as "off" then "on".
void enqueueJob(CloudJob *j, bool urgent = false) {
  if (xQueueSend(urgent ? urgentQueue : cloudQueue, &j, 0) != pdTRUE) {
    delete j;
    jobsDropped++;
  }
}

// Queue a Firebase write. `doc` gets a server timestamp first.
void cloudWrite(const char *method, const String &path, JsonDocument &doc, bool urgent = false) {
  doc["ts"][".sv"] = "timestamp";   // Firebase fills in server time
  CloudJob *j = new CloudJob();
  j->kind = CloudJob::HTTP;
  j->method = method;
  j->path = path;
  serializeJson(doc, j->body);
  enqueueJob(j, urgent);
}

// ---------- Alerts -> Firebase alerts/ + Discord ----------
// `type` is one of ALERT_TYPES in dashboard/src/lib/config.ts. settings/alerts/{type} = false
// turns Discord off for that type (missing = on); the alert still shows on the dashboard.
#ifndef DISCORD_WEBHOOK_URL
#define DISCORD_WEBHOOK_URL ""
#endif

const char *DASHBOARD_URL       = "https://shark-tank-83aaf.web.app";
const bool  DISCORD_PING_ON_CRIT = false;   // true = critical alerts also ping @here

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
                 const std::vector<AlertField> &fields) {
  if (strlen(DISCORD_WEBHOOK_URL) == 0 || WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setCACert(ROOT_CA_PEM);   // verify the server certificate against ROOT_CA_PEM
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

// Called from any task: prints now, the cloud part runs later in cloudTask.
void raiseAlert(const char *type, const char *level, const String &title,
                std::initializer_list<AlertField> fields = {}) {
  Serial.printf(" ALERT    : [%s] %s\n", level, title.c_str());
  CloudJob *j = new CloudJob();
  j->kind = CloudJob::ALERT;
  j->type = type;
  j->level = level;
  j->title = title;
  j->fields.assign(fields.begin(), fields.end());
  enqueueJob(j);
}

// cloudTask: send one alert (token already checked)
void sendAlert(const CloudJob &j) {
  bool sent = discordEnabled(j.type.c_str()) && cloudUp && sendDiscord(j.type.c_str(), j.level.c_str(), j.title, j.fields);

  JsonDocument doc;
  doc["title"]   = j.title;
  doc["level"]   = j.level;
  doc["type"]    = j.type;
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

Watch phWatch, tdsWatch, turbWatch, tempWatch; // value out of range   (rxTask)
Watch phFault, tdsFault, turbFault, tempFault; // sensor flag set      (rxTask)
Watch nodeOffline;                             //                      (rxTask)
Watch foodLow, aquariumLow;                    //                      (sensorTask)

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

// ---------- Water temperature (DS18B20 on the gateway) - sensorTask ----------
// DATA (yellow) -> D4, with a 4.7k resistor from DATA to 3V3; red -> 3V3, black -> GND.
// The sensor node has no temp probe, so its readings arrive with FLAG_TEMP_FAIL; the
// gateway fills in this value before uploading them (see handleReading).
const int PIN_WATER_TEMP = 4;           // D4
const uint32_t TEMP_STALE_MS = 30000;   // a value older than this is not used
const uint32_t TEMP_CONVERT_MS = 800;   // 12-bit conversion takes 750 ms
OneWire oneWire(PIN_WATER_TEMP);
DallasTemperature tempSensor(&oneWire);
float    waterTempC = NAN;   // guarded by tempMutex: written by sensorTask, read by rxTask
uint32_t waterTempAt = 0;

void setupWaterTemp() {
  pinMode(PIN_WATER_TEMP, INPUT_PULLUP);
  tempSensor.begin();
  tempSensor.setWaitForConversion(false);   // requestTemperatures() returns at once; the task sleeps instead
  int n = tempSensor.getDeviceCount();
  Serial.printf(" WaterTemp: %d DS18B20 on D%d%s\n", n, PIN_WATER_TEMP,
                n == 0 ? "  <-- not found: check DATA->D4, 4.7k to 3V3, red->3V3" : "");
}

// sensorTask: one reading. Starts a conversion and sleeps (other tasks run) until it's done.
void readWaterTemp() {
  tempSensor.requestTemperatures();
  vTaskDelay(pdMS_TO_TICKS(TEMP_CONVERT_MS));

  float t = tempSensor.getTempCByIndex(0);
  if (t == DEVICE_DISCONNECTED_C || t == 85.0) {   // -127 = no sensor, 85 = power-on value
    static uint32_t lastErr = 0;
    if (millis() - lastErr > 30000) {
      lastErr = millis();
      Serial.printf(" WaterTemp: read error (%.0f) - check D4 wiring / 4.7k pull-up\n", t);
    }
    return;
  }
  xSemaphoreTake(tempMutex, portMAX_DELAY);   // value + time change together
  waterTempC = t;
  waterTempAt = millis();
  xSemaphoreGive(tempMutex);
}

// rxTask: latest water temperature, false if there is none or it is stale
bool getWaterTemp(float &t) {
  xSemaphoreTake(tempMutex, portMAX_DELAY);
  bool ok = waterTempAt != 0 && millis() - waterTempAt < TEMP_STALE_MS;
  t = waterTempC;
  xSemaphoreGive(tempMutex);
  return ok;
}

// Same DFRobot formula as the sensor node, so TDS can be re-compensated with the real temp
float voltageToTDS(float voltage, float tempC) {
  float compV = voltage / (1.0 + 0.02 * (tempC - 25.0));
  float tds = (133.42 * compV * compV * compV - 255.86 * compV * compV + 857.39 * compV) * 0.5;
  return tds < 0 ? 0 : tds;
}

// ---------- Sensor calibration from the dashboard (settings/calibration) ----------
// The dashboard (Water quality -> Calibrate) saves:
//   ph:        {points: [{v, ph}, ...]}   module voltage (ph_v) measured in a buffer of known pH
//   tds:       {k}                        scale factor: tds = uncalibrated tds * k
//   turbidity: {points: [{v, ntu}, ...]}  module voltage (turb_v) in water of known NTU
//              (old format {clear_v} still works: it is the point {v: clear_v, ntu: 0})
// cloudTask reads it every CALIB_POLL_MS and keeps the last good copy; rxTask applies it in
// handleReading(), so latest/, readings/ (the AI's history) and the alerts all get the
// calibrated values. Missing calibration = the node's values unchanged.
const uint32_t CALIB_POLL_MS = 10000;
const int      CAL_MAX_POINTS = 6;

// The node's default curves (same constants as firmware/sensor-node/src/main.cpp)
const float DEF_PH4 = 4.01, DEF_V4 = 2.815;
const float DEF_PH7 = 6.86, DEF_V7 = 2.256;
const float DEF_PH9 = 9.18, DEF_V9 = 1.862;
const float DEF_TURB_CLEAR_V = 4.2;   // the standard turbidity curve gives 0 NTU from here up
const float TURB_MAX_V = 2.5;         // ... and its maximum (3000 NTU) from here down

// Calibration points (x = voltage, y = value), sorted by voltage
struct CalPoints {
  int   n = 0;
  float v[CAL_MAX_POINTS], y[CAL_MAX_POINTS];

  // Ignores bad values, a duplicate voltage (no slope) and points beyond CAL_MAX_POINTS
  void add(float volt, float val, float lo, float hi) {
    if (!isfinite(volt) || !isfinite(val) || volt <= 0 || val < lo || val > hi || n >= CAL_MAX_POINTS) return;
    for (int k = 0; k < n; k++) if (fabsf(v[k] - volt) < 0.001f) return;
    v[n] = volt;
    y[n] = val;
    n++;
  }
  void sort() {
    for (int a = 0; a < n; a++)
      for (int b = a + 1; b < n; b++)
        if (v[b] < v[a]) { std::swap(v[a], v[b]); std::swap(y[a], y[b]); }
  }
  // 2+ points: straight lines between neighbours; outside the range the nearest line is extended
  float interpolate(float x) const {
    int i = 0;
    while (i < n - 2 && x > v[i + 1]) i++;
    return y[i] + (y[i + 1] - y[i]) / (v[i + 1] - v[i]) * (x - v[i]);
  }
  bool operator!=(const CalPoints &o) const {
    if (n != o.n) return true;
    for (int k = 0; k < n; k++) if (v[k] != o.v[k] || y[k] != o.y[k]) return true;
    return false;
  }
};

struct Calib {
  CalPoints ph;
  float     tdsK = 1;   // 1 = not calibrated
  CalPoints turb;
};
Calib calib;                     // written by cloudTask, read by rxTask: copied under calibMux
portMUX_TYPE calibMux = portMUX_INITIALIZER_UNLOCKED;

float defaultPH(float v) {
  if (v >= DEF_V7) return DEF_PH7 + (DEF_PH7 - DEF_PH4) / (DEF_V7 - DEF_V4) * (v - DEF_V7);   // acid side
  return DEF_PH7 + (DEF_PH9 - DEF_PH7) / (DEF_V9 - DEF_V7) * (v - DEF_V7);                    // alkaline side
}

// 1 point: default slope, shifted so that point is exact. 2+ points: piecewise-linear.
float calibratedPH(const CalPoints &p, float v) {
  if (p.n == 1) return defaultPH(v) + (p.y[0] - defaultPH(p.v[0]));
  return p.interpolate(v);
}

// The node's standard (DFRobot) turbidity curve
float standardNTU(float v) {
  if (v < TURB_MAX_V) return 3000.0;
  if (v >= DEF_TURB_CLEAR_V) return 0.0;
  return -1120.4 * v * v + 5742.3 * v - 4352.9;
}

// The voltage at which the standard curve gives `ntu` (inverse of standardNTU)
float standardVoltFor(float ntu) {
  if (ntu <= 0) return DEF_TURB_CLEAR_V;
  if (ntu >= 3000) return TURB_MAX_V;
  // -1120.4 v^2 + 5742.3 v - (4352.9 + ntu) = 0, the larger root is on the curve's falling side
  float a = -1120.4, b = 5742.3, c = -4352.9 - ntu;
  float d = b * b - 4 * a * c;
  if (d < 0) return TURB_MAX_V;
  return constrain((-b - sqrtf(d)) / (2 * a), TURB_MAX_V, DEF_TURB_CLEAR_V);
}

// 1 point: the standard curve's shape, shifted along the voltage axis so that v gives ntu
// (for {clear_v, 0} this is the same as the old clear_v calibration).
// 2+ points: piecewise-linear. Never below 0.
float calibratedNTU(const CalPoints &p, float v) {
  float ntu = p.n == 1 ? standardNTU(v - (p.v[0] - standardVoltFor(p.y[0]))) : p.interpolate(v);
  return max(0.0f, ntu);
}

// Points stored as an array, or as an object if Firebase kept them with gaps
template <typename F>
void forEachPoint(JsonVariantConst pts, F f) {
  if (pts.is<JsonArrayConst>())       for (JsonVariantConst p : pts.as<JsonArrayConst>()) f(p);
  else if (pts.is<JsonObjectConst>()) for (JsonPairConst kv : pts.as<JsonObjectConst>()) f(kv.value());
}

// cloudTask: read settings/calibration. A failed read keeps the last good copy.
void pollCalibration() {
  if (!ensureToken()) return;
  String body;
  if (firebaseSend("GET", "settings/calibration", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;   // "null" -> empty doc -> defaults

  Calib c;
  forEachPoint(doc["ph"]["points"], [&](JsonVariantConst p) { c.ph.add(p["v"] | NAN, p["ph"] | NAN, 0, 14); });
  c.ph.sort();

  float k = doc["tds"]["k"] | 1.0f;
  c.tdsK = (isfinite(k) && k > 0.05f && k < 20) ? k : 1;

  JsonVariantConst turb = doc["turbidity"];
  forEachPoint(turb["points"], [&](JsonVariantConst p) { c.turb.add(p["v"] | NAN, p["ntu"] | NAN, 0, 3000); });
  if (c.turb.n == 0) c.turb.add(turb["clear_v"] | NAN, 0, 0, 3000);   // old format
  c.turb.sort();

  taskENTER_CRITICAL(&calibMux);
  bool changed = c.ph != calib.ph || c.tdsK != calib.tdsK || c.turb != calib.turb;
  calib = c;
  taskEXIT_CRITICAL(&calibMux);
  if (changed) Serial.printf(" CALIB    : pH %d point(s), TDS k %.3f, turbidity %d point(s)\n", c.ph.n, c.tdsK, c.turb.n);
}

// rxTask: apply the calibration to one reading (sensors with a fault flag are left alone)
void applyCalibration(NodeReading &r) {
  Calib c;
  taskENTER_CRITICAL(&calibMux);
  c = calib;
  taskEXIT_CRITICAL(&calibMux);

  if (!(r.flags & FLAG_PH_FAIL) && c.ph.n > 0) r.ph = calibratedPH(c.ph, r.phVolt);
  if (!(r.flags & FLAG_TDS_FAIL)) r.tdsPpm = max(0.0f, r.tdsPpm * c.tdsK);
  if (!(r.flags & FLAG_TURB_FAIL) && c.turb.n > 0) r.turbidityNtu = calibratedNTU(c.turb, r.turbVolt);
}

// ---------- Ultrasonic level sensors (HC-SR04) - sensorTask ----------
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

// ---- E2: the echo pulse is timed by an interrupt, not by pulseIn() ----
// pulseIn() spins the CPU for up to 30 ms waiting on the echo pin (busy polling). Instead:
//  1. sensorTask fires TRIG, then sleeps on a task notification (uses no CPU)
//  2. onEcho() ISR runs on every edge of ECHO: rising edge -> remember micros(),
//     falling edge -> store the pulse width and wake sensorTask
//  3. sensorTask wakes up and turns the width into mm (deferred processing)
// The edges are timestamped inside the ISR, so the reading stays correct even if a
// higher-priority task (control / rx) runs while the echo is in flight.
const uint32_t ECHO_MAX_US  = 30000;   // longer = out of range (~5 m); "no object" gives a ~38 ms pulse
const uint32_t ECHO_WAIT_MS = 50;      // give up if the falling edge hasn't arrived by then

const Sonar *volatile activeSonar = nullptr;   // the sonar being pinged; the ISR ignores the other one
volatile TaskHandle_t sonarWaiter = nullptr;   // the task to wake (sensorTask)
volatile uint32_t     echoRiseUs  = 0;
volatile uint32_t     echoWidthUs = 0;
volatile uint32_t     echoIsrCount = 0;   // edges handled; shown in the RTOS stats line as proof the ISR runs

void IRAM_ATTR onEcho(void *arg) {
  const Sonar *s = (const Sonar *)arg;
  if (s != activeSonar) return;
  echoIsrCount++;
  uint32_t now = micros();
  if (digitalRead(s->echo)) { echoRiseUs = now; return; }   // rising edge: echo started
  if (echoRiseUs == 0) return;                               // falling edge without a rising one
  echoWidthUs = now - echoRiseUs;                            // falling edge: echo finished
  activeSonar = nullptr;                                     // one measurement per ping
  BaseType_t woken = pdFALSE;
  vTaskNotifyGiveFromISR(sonarWaiter, &woken);
  portYIELD_FROM_ISR(woken);   // switch to sensorTask now if it outranks the task we interrupted
}

// Call from setup() (core 1), so the ISR also runs on core 1, away from the Wi-Fi interrupts on core 0
void sonarSetup(const Sonar &s) {
  pinMode(s.trig, OUTPUT);
  digitalWrite(s.trig, LOW);
  pinMode(s.echo, INPUT);
  attachInterruptArg(s.echo, onEcho, (void *)&s, CHANGE);
}

// One ping: distance in mm, or -1 if no echo / closer than 2 cm
long sonarPingMm(const Sonar &s) {
  ulTaskNotifyTake(pdTRUE, 0);   // clear a late wake-up left over from the previous ping
  echoRiseUs  = 0;
  echoWidthUs = 0;
  sonarWaiter = xTaskGetCurrentTaskHandle();
  activeSonar = &s;

  digitalWrite(s.trig, LOW);
  delayMicroseconds(2);
  digitalWrite(s.trig, HIGH);
  delayMicroseconds(10);
  digitalWrite(s.trig, LOW);

  // Sleep until the ISR reports the falling edge (or time out: no echo)
  bool woke = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ECHO_WAIT_MS)) > 0;
  activeSonar = nullptr;
  uint32_t us = echoWidthUs;
  if (!woke || us == 0 || us > ECHO_MAX_US) return -1;
  long mm = (long)(us * 0.343f / 2);   // speed of sound 0.343 mm/us, there and back
  return mm < 20 ? -1 : mm;
}

// Median of 3 pings, 60 ms apart, or -1 if none came back
long sonarReadMm(const Sonar &s) {
  long v[3];
  int got = 0;
  for (int i = 0; i < 3; i++) {
    long mm = sonarPingMm(s);
    if (mm > 0) v[got++] = mm;
    vTaskDelay(pdMS_TO_TICKS(60));
  }
  if (got == 0) return -1;
  for (int i = 0; i < got; i++)
    for (int j = i + 1; j < got; j++)
      if (v[j] < v[i]) { long t = v[i]; v[i] = v[j]; v[j] = t; }
  return v[got / 2];
}

// Calibration: distance from the sensor down to the surface, in mm.
//   empty_mm : measured with the container / aquarium empty
//   full_mm  : measured when full. 0 / missing = not calibrated: only the distance and
//              the height above empty are sent, with no % and no "low" alert.
// Set from the dashboard ("Calibrate") in settings/levels = {aquarium: {empty_mm, full_mm},
// food: {empty_mm, full_mm}}. The constants below are only the defaults used when
// settings/levels is missing.
const long FOOD_EMPTY_MM     = 150;
const long FOOD_FULL_MM      = 0;
const int  FOOD_LOW_PCT      = 20;    // same as FOOD_LOW_PCT in dashboard/src/lib/config.ts

const long AQUARIUM_EMPTY_MM = 300;
const long AQUARIUM_FULL_MM  = 0;
const int  AQUARIUM_LOW_PCT  = 60;    // same as AQUARIUM_LOW_PCT in dashboard/src/lib/config.ts

const uint32_t LEVELS_POLL_MS = 10000;   // cloudTask reads settings/levels at most this often

struct LevelCal { long emptyMm; long fullMm; };
// Written by cloudTask (pollLevels), read by sensorTask: copied under calMux
LevelCal aquariumCal = {AQUARIUM_EMPTY_MM, AQUARIUM_FULL_MM};
LevelCal foodCal     = {FOOD_EMPTY_MM, FOOD_FULL_MM};
portMUX_TYPE calMux = portMUX_INITIALIZER_UNLOCKED;

long foodMm  = -1;   // last readings, -1 = no echo (sensorTask only)
long waterMm = -1;

// Height of the contents above the empty level (mm)
long levelAboveEmpty(long distMm, long emptyMm) { return max(0L, emptyMm - distMm); }

// % full (0-100), or -1 when not calibrated (no full level, or full >= empty)
int levelPercent(long distMm, const LevelCal &c) {
  if (c.emptyMm <= 0 || c.fullMm <= 0 || c.fullMm >= c.emptyMm) return -1;
  float p = (float)(c.emptyMm - distMm) / (c.emptyMm - c.fullMm) * 100;
  return constrain((int)lroundf(p), 0, 100);
}

void getCal(LevelCal &aq, LevelCal &food) {
  taskENTER_CRITICAL(&calMux);
  aq = aquariumCal;
  food = foodCal;
  taskEXIT_CRITICAL(&calMux);
}

// cloudTask: read settings/levels. On a failed read the last good values are kept;
// a missing entry falls back to the defaults above.
void pollLevels() {
  if (!ensureToken()) return;
  String body;
  if (firebaseSend("GET", "settings/levels", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;   // "null" -> empty doc -> defaults

  LevelCal aq   = {doc["aquarium"]["empty_mm"] | AQUARIUM_EMPTY_MM, doc["aquarium"]["full_mm"] | AQUARIUM_FULL_MM};
  LevelCal food = {doc["food"]["empty_mm"]     | FOOD_EMPTY_MM,     doc["food"]["full_mm"]     | FOOD_FULL_MM};
  taskENTER_CRITICAL(&calMux);
  bool changed = aq.emptyMm != aquariumCal.emptyMm || aq.fullMm != aquariumCal.fullMm ||
                 food.emptyMm != foodCal.emptyMm || food.fullMm != foodCal.fullMm;
  aquariumCal = aq;
  foodCal = food;
  taskEXIT_CRITICAL(&calMux);
  if (changed) Serial.printf(" LEVEL    : calibration aquarium empty %ld full %ld, food empty %ld full %ld mm\n",
                             aq.emptyMm, aq.fullMm, food.emptyMm, food.fullMm);
}

void readLevels() {
  foodMm  = sonarReadMm(foodSonar);   // median of 3 pings, 60 ms apart
  waterMm = sonarReadMm(waterSonar);
  Serial.printf(" LEVEL    : food %ld mm%s  water %ld mm%s\n",
                foodMm, foodMm < 0 ? " (no echo)" : "", waterMm, waterMm < 0 ? " (no echo)" : "");

  LevelCal aqCal, foodC;
  getCal(aqCal, foodC);

  // "Low" alerts need a %, so they only run once the full level is set.
  // 10 points of hysteresis so a level right at the limit doesn't flap.
  int foodPct = foodMm > 0 ? levelPercent(foodMm, foodC) : -1;
  if (foodPct >= 0) {
    int e = updateWatch(foodLow, foodPct < (foodLow.active ? FOOD_LOW_PCT + 10 : FOOD_LOW_PCT), 2);
    if (e > 0) raiseAlert("food_low", "warn", "Food container is low (" + String(foodPct) + "%)", {{"Food left", levelBar(foodPct)}});
    if (e < 0) raiseAlert("food_low", "info", "Food container refilled (" + String(foodPct) + "%)", {{"Food left", levelBar(foodPct)}});
  }
  int waterPct = waterMm > 0 ? levelPercent(waterMm, aqCal) : -1;
  if (waterPct >= 0) {
    int e = updateWatch(aquariumLow, waterPct < (aquariumLow.active ? AQUARIUM_LOW_PCT + 10 : AQUARIUM_LOW_PCT), 2);
    if (e > 0) raiseAlert("tanks", "crit", "Aquarium water level is low (" + String(waterPct) + "%) - check for leaks",
                          {{"Water level", levelBar(waterPct)}});
    if (e < 0) raiseAlert("tanks", "info", "Aquarium water level is back to normal (" + String(waterPct) + "%)",
                          {{"Water level", levelBar(waterPct)}});
  }
}

// Heartbeat: the dashboard shows "Gateway online" only while latest/gateway.ts is < 30 s old
void uploadGatewayStatus() {
  LevelCal aqCal, foodC;
  getCal(aqCal, foodC);

  JsonDocument doc;
  doc["node"] = "gateway";
  doc["rssi"] = WiFi.RSSI();
  doc["uptime_s"] = millis() / 1000;
  // Raw distances (for calibrating), height above empty, and % only when calibrated
  if (waterMm > 0) {
    doc["water_dist_mm"]  = waterMm;
    doc["water_level_mm"] = levelAboveEmpty(waterMm, aqCal.emptyMm);
    int pct = levelPercent(waterMm, aqCal);
    if (pct >= 0) doc["water_level_pct"] = pct;
  }
  if (foodMm > 0) {
    doc["food_dist_mm"]  = foodMm;
    doc["food_level_mm"] = levelAboveEmpty(foodMm, foodC.emptyMm);
    int pct = levelPercent(foodMm, foodC);
    if (pct >= 0) doc["food_level_pct"] = pct;
  }
  cloudWrite("PUT", "latest/gateway", doc);
}

// ---------- Pumps (relays) + emergency stop - controlTask ----------
// Dashboard switch   -> writes control/{drain|refill} = {on, by, ts}
// Dashboard E-stop   -> writes control/estop = {on, by, ts} and pushes commands/{estop|resume}
// Gateway reports    -> devices/{drain|refill} = {on, note?, ts}  (dashboard shows this)
const int  PIN_DRAIN  = 32;          // D32 -> relay IN1 (drain pump)
const int  PIN_REFILL = 33;          // D33 -> relay IN2 (refill pump)
const bool RELAY_ACTIVE_LOW = false; // BA053 12V 2-ch module, jumper set to HIGH: IN = HIGH (3.3V) -> relay ON

const uint32_t CONTROL_POLL_MS  = 1500;          // how often cloudTask reads control/ from Firebase
const uint32_t COMMAND_POLL_MS  = 5000;          // how often cloudTask reads commands/
const uint32_t SAFETY_CHECK_MS  = 200;           // controlTask checks the timers at least this often
const uint32_t PUMP_MAX_RUN_MS  = 5UL * 60 * 1000;  // safety: a pump never runs longer than this in one go
const uint32_t FAILSAFE_MS      = 30000;         // safety: pumps off if Firebase can't be reached this long

struct Pump {
  const char *id;
  const char *name;
  int pin;
  bool on;
  uint32_t onSince;
  bool clearPending;   // gateway turned it off by itself; keep control/{id}.on = false until the dashboard shows it off
};
Pump pumps[] = {
  {"drain",  "Drain pump",  PIN_DRAIN,  false, 0, false},
  {"refill", "Refill pump", PIN_REFILL, false, 0, false},
};
const int NUM_PUMPS = sizeof(pumps) / sizeof(pumps[0]);
bool estopOn = false;          // controlTask only
uint32_t lastControlOk = 0;    // controlTask only: when the last control/ snapshot arrived

// cloudTask -> controlTask
struct ActuatorCmd {
  enum Kind : uint8_t { CONTROL, FEED } kind;
  bool    estop;             // CONTROL: control/estop.on
  bool    want[NUM_PUMPS];   // CONTROL: control/{pump}.on, same order as pumps[]
  uint8_t portions;          // FEED
  char    by[24];            // who pressed it (e-stop / feed)
};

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
  JsonDocument doc;
  doc["on"] = p.on;
  if (note) doc["note"] = note;
  cloudWrite("PUT", String("devices/") + p.id, doc, true);
}

// Write control/{id}.on = false so the dashboard switch goes off and the pump
// does not start again by itself (after e-stop, timeout, failsafe or reboot).
void queueClearControl(Pump &p) {
  JsonDocument doc;
  doc["on"] = false;
  doc["by"] = "gateway";
  cloudWrite("PUT", String("control/") + p.id, doc, true);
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
  p.clearPending = true;
  queueClearControl(p);
}

// A fresh control/ snapshot from Firebase (sent by cloudTask)
void applyControl(const ActuatorCmd &c) {
  lastControlOk = millis();

  if (c.estop != estopOn) {
    estopOn = c.estop;
    if (estopOn) {
      Serial.printf(" E-STOP   : ON (by %s) - all pumps off\n", c.by);
      for (auto &p : pumps) forceOff(p, "Stopped by emergency stop");
    } else {
      Serial.println(" E-STOP   : released - pumps stay off until switched on again");
      for (auto &p : pumps) reportPump(p, nullptr);   // clear the "emergency stop" note
    }
  }
  if (estopOn) return;   // ignore every switch while the e-stop is on

  for (int i = 0; i < NUM_PUMPS; i++) {
    Pump &p = pumps[i];
    if (p.clearPending) {
      if (!c.want[i]) p.clearPending = false;   // the dashboard switch is off now
      else queueClearControl(p);                // still on (write lost / not done yet): write it again
      continue;
    }
    setPump(p, c.want[i]);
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
      p.clearPending = true;   // switch the dashboard off once we're back online
    }
  }
}

// ---------- Feeder (SG90 360 deg servo) - controlTask ----------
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
  vTaskDelay(pdMS_TO_TICKS(ms));
  feederStop();
}

void feederDispense(int portions) {
  for (int i = 0; i < portions; i++) {
    feederSpin(FEEDER_SPEED, FEEDER_TIME_MS);        // turn one way
    vTaskDelay(pdMS_TO_TICKS(300));
    feederSpin(FEEDER_BACK_SPEED, FEEDER_BACK_MS);   // turn back
    if (i < portions - 1) vTaskDelay(pdMS_TO_TICKS(FEEDER_PAUSE_MS));
  }
}

void setupFeeder() { feederStop(); }   // make sure it is not spinning at boot

void reportFeeder(bool on, const char *note = nullptr) {
  JsonDocument doc;
  doc["on"] = on;
  if (note) doc["note"] = note;
  cloudWrite("PUT", "devices/feeder", doc, true);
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
  cloudWrite("POST", "feed_log", log);
}

// ---------- Real time (for command expiry) ----------
const uint64_t COMMAND_TTL_MS = 60000;   // same as COMMAND_TTL_MS in dashboard/src/lib/config.ts

uint64_t nowMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

bool clockSynced() { return time(nullptr) > 1700000000; }   // NTP has set the clock

// ======================= Store-and-forward (E4) - cloudTask only =======================
// readings/{node} is the history the dashboard charts and the AI learns from, so a reading
// must not be lost while the Internet or Firebase is down. Then cloudTask appends it to a
// file in flash (LittleFS on the "spiffs" partition, so it also survives a reboot) and,
// once the cloud is UP again, uploads the stored readings oldest first, BUFFER_BATCH per
// request, in between the live jobs:
//  - each keeps the time it was measured (ts from NTP), not the time it was uploaded
//  - its key is a Firebase-style push id made from that time, so it sorts into the right
//    place in readings/{node}; the random part comes from boot id + seq, so if an upload
//    is repeated (reply lost, reboot before the position was saved) the same keys are
//    written again: no duplicates
//  - latest/*, the heartbeat and alerts are not stored: the next value replaces them anyway
// Files: /e4buf.bin = StoredReading records, appended; /e4pos.bin = how many are uploaded.
const char    *BUF_FILE     = "/e4buf.bin";
const char    *POS_FILE     = "/e4pos.bin";
const uint32_t BUFFER_MAX   = 4320;   // 6 h of readings at one per 5 s (~300 KB of the 1.4 MB partition)
const int      BUFFER_BATCH = 20;     // stored readings per upload request

bool     fsOk = false;
uint32_t bootId = 0;
uint32_t bufCount = 0;                     // records in BUF_FILE
uint32_t bufSent  = 0;                     // of those, already uploaded
std::atomic<uint32_t> bufPendingStat{0};   // bufCount - bufSent, for the stats in loop()
std::atomic<uint32_t> bufDropped{0};       // readings lost because the buffer was full

uint32_t bufferPending() { return bufCount - bufSent; }

void bufferSavePos() {
  File p = LittleFS.open(POS_FILE, "w");
  if (p) { p.write((const uint8_t *)&bufSent, sizeof(bufSent)); p.close(); }
  bufPendingStat = bufferPending();
}

void bufferClear() {
  LittleFS.remove(BUF_FILE);
  LittleFS.remove(POS_FILE);
  bufCount = bufSent = 0;
  bufPendingStat = 0;
}

// setup(): mount the file system and pick up readings left from before a reboot
void bufferBegin() {
  bootId = esp_random();
  fsOk = LittleFS.begin(true);   // true = format the partition the first time
  if (!fsOk) { Serial.println(" Buffer   : LittleFS mount failed - offline readings will be lost"); return; }
  File f = LittleFS.open(BUF_FILE, "r");
  bufCount = f ? f.size() / sizeof(StoredReading) : 0;
  if (f) f.close();
  File p = LittleFS.open(POS_FILE, "r");
  bufSent = 0;
  if (p) { p.read((uint8_t *)&bufSent, sizeof(bufSent)); p.close(); }
  if (bufSent >= bufCount) bufferClear();
  bufPendingStat = bufferPending();
  Serial.printf(" Buffer   : flash OK, %lu stored readings waiting to be uploaded\n", (unsigned long)bufferPending());
}

void bufferAppend(const StoredReading &rec) {
  if (!fsOk || bufCount >= BUFFER_MAX) { bufDropped++; return; }
  File f = LittleFS.open(BUF_FILE, "a");
  if (!f || f.write((const uint8_t *)&rec, sizeof(rec)) != sizeof(rec)) {
    if (f) f.close();
    bufDropped++;
    return;
  }
  f.close();
  bufCount++;
  bufPendingStat = bufferPending();
  Serial.printf(" Buffer   : stored %s #%lu in flash (%lu waiting)\n", rec.node, (unsigned long)rec.seq,
                (unsigned long)bufferPending());
}

// Measurement time in Unix ms, or 0 if it can't be known (measured before NTP, in an earlier boot)
uint64_t readingTs(const StoredReading &rec) {
  if (rec.tsMs) return rec.tsMs;
  if (rec.bootId == bootId && clockSynced()) return nowMs() - (millis() - rec.capturedMs);
  return 0;
}

// Firebase-style push id: 8 chars of time + 12 chars from `seed`; sorts by time like POST keys
String pushIdFor(uint64_t ms, uint64_t seed) {
  static const char C[] = "-0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";
  char id[21];
  for (int i = 7; i >= 0; i--) { id[i] = C[ms % 64]; ms /= 64; }
  for (int i = 8; i < 20; i++) {
    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;   // LCG step
    id[i] = C[seed >> 58];
  }
  id[20] = '\0';
  return String(id);
}

// The fields of readings/{node} and latest/{node} (shape from dashboard/SCHEMA.md;
// a failed sensor is left out). `ts` is added by the caller.
void readingToJson(const StoredReading &s, JsonObject o) {
  bool tempOk = s.ok & 1, phOk = s.ok & 2, turbOk = s.ok & 4, tdsOk = s.ok & 8;
  o["node"] = s.node;
  o["seq"]  = s.seq;
  if (phOk)   o["ph"] = s.ph;
  if (tempOk) o["water_temp"] = s.temp;
  if (turbOk) o["turbidity"] = s.turb;
  if (tdsOk)  o["tds"] = s.tds;
  o["ph_v"]   = s.phV;
  o["turb_v"] = s.turbV;
  o["tds_v"]  = s.tdsV;
  o["temp_ok"] = tempOk;
  o["ph_ok"]   = phOk;
  o["turb_ok"] = turbOk;
  o["tds_ok"]  = tdsOk;
  if (s.hasStats) {
    o["rx"]   = s.rx;
    o["lost"] = s.lost;
  }
}

// Network failure or server error: worth trying again later. Other errors (400, 403) never fix themselves.
bool retryLater(int code) { return code == CLOUD_OFFLINE || code < 0 || code >= 500; }

// cloudTask: a new reading for readings/{node}; stored in flash if it can't be uploaded now
void uploadReading(StoredReading &rec) {
  if (!rec.tsMs) rec.tsMs = readingTs(rec);   // fix the time now, while we are still in the same boot
  JsonDocument doc;
  readingToJson(rec, doc.to<JsonObject>());
  if (rec.tsMs) doc["ts"] = rec.tsMs;
  else          doc["ts"][".sv"] = "timestamp";
  String json;
  serializeJson(doc, json);
  int code = firebaseSend("POST", String("readings/") + rec.node, json);
  if (code == 200) return;
  if (retryLater(code)) bufferAppend(rec);
  else Serial.printf(" Firebase : POST readings/%s failed (%s), not stored\n", rec.node, httpText(code).c_str());
}

// cloudTask: upload the next BUFFER_BATCH stored readings in one multi-path PATCH on readings/
void bufferFlush() {
  if (!bufferPending() || !clockSynced()) return;
  File f = LittleFS.open(BUF_FILE, "r");
  if (!f || !f.seek(bufSent * sizeof(StoredReading))) {
    if (f) f.close();
    Serial.println(" Buffer   : file unreadable - cleared");
    bufferClear();
    return;
  }
  JsonDocument batch;
  StoredReading rec;
  uint32_t n = 0;
  while (n < (uint32_t)BUFFER_BATCH && bufSent + n < bufCount &&
         f.read((uint8_t *)&rec, sizeof(rec)) == sizeof(rec)) {
    rec.node[sizeof(rec.node) - 1] = '\0';
    uint64_t ts = readingTs(rec);
    bool guessed = ts == 0;                 // earlier boot, measured before NTP: time unknown
    if (guessed) ts = nowMs();
    uint64_t seed = ((uint64_t)rec.bootId << 32) ^ rec.seq ^ ((uint64_t)rec.capturedMs << 16);
    JsonObject o = batch[String(rec.node) + "/" + pushIdFor(ts, seed)].to<JsonObject>();
    readingToJson(rec, o);
    o["ts"] = ts;
    o["buffered"] = true;                   // uploaded late, from the flash buffer
    if (guessed) o["ts_unknown"] = true;
    n++;
  }
  f.close();
  if (n == 0) { bufferClear(); return; }

  String json;
  serializeJson(batch, json);
  int code = firebaseSend("PATCH", "readings", json);
  if (code != 200 && retryLater(code)) return;   // still down: keep them, try again later
  if (code != 200) Serial.printf(" Buffer   : %lu readings rejected (%s), skipped\n", (unsigned long)n, httpText(code).c_str());
  bufSent += n;
  if (bufSent >= bufCount) {
    bufferClear();
    Serial.println(" Buffer   : all stored readings uploaded");
  } else {
    bufferSavePos();
    Serial.printf(" Buffer   : uploaded %lu, %lu still waiting\n", (unsigned long)n, (unsigned long)bufferPending());
  }
}

// ---------- Polling Firebase - cloudTask ----------
// Reads control/ and hands the snapshot to controlTask, which decides what the pumps do.
void pollControl() {
  if (!ensureToken()) return;
  String body;
  if (firebaseSend("GET", "control", "", &body) != 200) return;

  JsonDocument doc;
  if (deserializeJson(doc, body)) return;   // "null" when nothing has been written yet -> doc stays empty

  ActuatorCmd c = {};
  c.kind = ActuatorCmd::CONTROL;
  c.estop = doc["estop"]["on"] | false;
  strlcpy(c.by, doc["estop"]["by"] | "?", sizeof(c.by));
  for (int i = 0; i < NUM_PUMPS; i++) c.want[i] = doc[pumps[i].id]["on"] | false;   // id is const: safe to read
  if (xQueueSend(actuatorQueue, &c, 0) != pdTRUE) Serial.println(" RTOS     : actuatorQueue full - control snapshot dropped");
}

// Ask controlTask to run the feeder (it owns the servo and knows the e-stop state)
void requestFeed(int portions, const char *by) {
  ActuatorCmd c = {};
  c.kind = ActuatorCmd::FEED;
  c.portions = portions;
  strlcpy(c.by, by, sizeof(c.by));
  if (xQueueSend(actuatorQueue, &c, pdMS_TO_TICKS(1000)) != pdTRUE)
    Serial.println(" RTOS     : actuatorQueue full - feed command dropped");
}

// settings/schedule/portions, default 1
int readPortions() {
  String body;
  if (firebaseSend("GET", "settings/schedule/portions", "", &body) != 200) return 1;
  int n = body.toInt();   // "null" -> 0
  return constrain(n > 0 ? n : 1, 1, FEEDER_MAX_PORTIONS);
}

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
      requestFeed(portions, by);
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
      requestFeed(readPortions(), "schedule");
      return;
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

// ---------- ESP-NOW receive (runs in the Wi-Fi task: only copy into the queue) ----------
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onRecv(const esp_now_recv_info_t *, const uint8_t *data, int len) {
#else
void onRecv(const uint8_t *, const uint8_t *data, int len) {
#endif
  if (len != sizeof(NodeReading)) return;
  if (((const NodeReading *)data)->version != MSG_VERSION) return;
  if (xQueueSend(rxQueue, data, 0) != pdTRUE) readingsDropped++;   // never block the Wi-Fi task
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

// rxTask: one reading from a sensor node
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
  float tNow;
  if (getWaterTemp(tNow)) {
    r.waterTempC = tNow;
    r.flags &= ~FLAG_TEMP_FAIL;
    if (!(r.flags & FLAG_TDS_FAIL)) r.tdsPpm = voltageToTDS(r.tdsVolt, tNow);
  } else {
    r.flags |= FLAG_TEMP_FAIL;
  }

  // Dashboard calibration (settings/calibration): everything below - upload, history,
  // alerts - uses the calibrated values. The raw voltages are uploaded unchanged.
  applyCalibration(r);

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

  // ---- Upload ----
  StoredReading rec = {};
  rec.tsMs = clockSynced() ? nowMs() : 0;   // the time it was measured, kept if it has to wait in flash
  rec.bootId = bootId;
  rec.capturedMs = millis();
  strlcpy(rec.node, r.nodeId, sizeof(rec.node));
  rec.seq = r.seq;
  rec.ph = r.ph;  rec.temp = r.waterTempC;  rec.turb = r.turbidityNtu;  rec.tds = r.tdsPpm;
  rec.phV = r.phVolt;  rec.turbV = r.turbVolt;  rec.tdsV = r.tdsVolt;
  rec.ok = (tempOk ? 1 : 0) | (phOk ? 2 : 0) | (turbOk ? 4 : 0) | (tdsOk ? 8 : 0);
  if (s) {
    rec.hasStats = true;
    rec.rx = s->received;
    rec.lost = s->lost;
  }

  JsonDocument doc;
  readingToJson(rec, doc.to<JsonObject>());
  cloudWrite("PUT", String("latest/") + r.nodeId, doc);   // what the dashboard shows now (not stored when offline)

  CloudJob *j = new CloudJob();                            // history: stored in flash if the cloud is down
  j->kind = CloudJob::READING;
  j->rec = rec;
  enqueueJob(j);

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

// ======================= Tasks =======================

// Priority 4. Sleeps on actuatorQueue; wakes for a command or every SAFETY_CHECK_MS
// to run the pump timers, so safety never waits for the network.
void controlTask(void *) {
  lastControlOk = millis();
  for (;;) {
    ActuatorCmd c;
    if (xQueueReceive(actuatorQueue, &c, pdMS_TO_TICKS(SAFETY_CHECK_MS)) == pdTRUE) {
      if (c.kind == ActuatorCmd::CONTROL) applyControl(c);
      else                                feed(c.portions, c.by);
    }
    checkPumpSafety();
    if (resyncDevices.exchange(false)) {   // E4: cloud is back, the dashboard may show an old state
      for (auto &p : pumps) reportPump(p, nullptr);
      reportFeeder(false);                 // feed() runs inside this task, so the feeder is idle here
    }
  }
}

// Priority 3. Blocks on rxQueue (no polling); the 1 s timeout is only for the offline check.
void rxTask(void *) {
  uint32_t lastRxMs = millis();
  uint32_t lastWarn = 0;
  for (;;) {
    NodeReading r;
    if (xQueueReceive(rxQueue, &r, pdMS_TO_TICKS(1000)) == pdTRUE) {
      handleReading(r);
      lastRxMs = millis();
    }

    int off = updateWatch(nodeOffline, millis() - lastRxMs > NODE_OFFLINE_MS, 1);
    if (off > 0) raiseAlert("offline", "crit", "Sensor node is offline (no data for " + String(NODE_OFFLINE_MS / 1000) + " s)");
    if (off < 0) raiseAlert("offline", "info", "Sensor node is back online");

    if (millis() - lastRxMs > NO_DATA_WARN_MS && millis() - lastWarn > NO_DATA_WARN_MS) {
      lastWarn = millis();
      Serial.printf(" ... no data for %lu s (sensor node off / wrong GATEWAY_MAC?)\n",
                    (unsigned long)((millis() - lastRxMs) / 1000));
    }
  }
}

// Priority 2. Water temp about once a second; levels + heartbeat every GATEWAY_STATUS_MS.
void sensorTask(void *) {
  uint32_t lastStatus = 0;
  bool first = true;
  for (;;) {
    readWaterTemp();   // sleeps ~800 ms while the DS18B20 converts
    if (first || millis() - lastStatus >= GATEWAY_STATUS_MS) {
      first = false;
      lastStatus = millis();
      readLevels();
      uploadGatewayStatus();
    }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

// Priority 1. Runs queued jobs one at a time, polls control/, commands/ and the feed
// schedule on time, and uploads stored readings (E4) whenever nothing else is waiting.
// While the cloud is DOWN every Firebase call returns at once (no blocking), so the
// queues keep draining: readings go to flash, other jobs are skipped.
void cloudTask(void *) {
  uint32_t lastControl = 0, lastCommands = 0, lastSchedule = 0, lastLevels = 0, lastCalib = 0;
  for (;;) {
    if (cloudCameBack) {
      cloudCameBack = false;
      resyncDevices = true;   // state changes made while offline (failsafe pump off) were not uploaded
      raiseAlert("offline", "info", "Gateway is back online",
                 {{"Offline for", String((millis() - cloudDownSince) / 1000) + " s"},
                  {"Stored readings to upload", String(bufferPending())}});
    }

    CloudJob *j;
    bool backlog = cloudUp && bufferPending() > 0 && clockSynced();   // bufferFlush() needs the real time
    // Urgent jobs (pump/feeder state) first; otherwise wait at most 100 ms for a normal
    // job (not at all if stored readings are waiting), so the polls still run on schedule
    if (xQueueReceive(urgentQueue, &j, 0) == pdTRUE ||
        xQueueReceive(cloudQueue, &j, pdMS_TO_TICKS(backlog ? 0 : 100)) == pdTRUE) {
      if (j->kind == CloudJob::READING) {
        uploadReading(j->rec);
      } else if (!ensureToken()) {
        jobsOffline++;
      } else if (j->kind == CloudJob::ALERT) {
        sendAlert(*j);
      } else {
        int code = firebaseSend(j->method.c_str(), j->path, j->body);
        if (code != 200) Serial.printf(" Firebase : %s %s failed (%s)\n", j->method.c_str(), j->path.c_str(), httpText(code).c_str());
      }
      delete j;
    } else if (backlog) {
      bufferFlush();
    }

    if (millis() - lastControl >= CONTROL_POLL_MS) {
      lastControl = millis();
      pollControl();
    }
    if (millis() - lastCommands >= COMMAND_POLL_MS) {
      lastCommands = millis();
      pollCommands();
    }
    if (millis() - lastSchedule >= FEED_SCHEDULE_POLL_MS) {
      lastSchedule = millis();
      checkFeedSchedule();
    }
    if (lastLevels == 0 || millis() - lastLevels >= LEVELS_POLL_MS) {
      lastLevels = millis();
      pollLevels();
    }
    if (lastCalib == 0 || millis() - lastCalib >= CALIB_POLL_MS) {
      lastCalib = millis();
      pollCalibration();
    }
  }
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
  bufferBegin();   // E4: flash buffer for readings taken while the cloud is down

  connectWifi();
  configTime(7 * 3600, 0, "pool.ntp.org", "time.google.com");   // real time for command expiry

  rxQueue       = xQueueCreate(16, sizeof(NodeReading));
  cloudQueue    = xQueueCreate(32, sizeof(CloudJob *));
  urgentQueue   = xQueueCreate(16, sizeof(CloudJob *));
  actuatorQueue = xQueueCreate(8,  sizeof(ActuatorCmd));
  tempMutex     = xSemaphoreCreateMutex();
  if (!rxQueue || !cloudQueue || !urgentQueue || !actuatorQueue || !tempMutex) {
    Serial.println("RTOS objects could not be created - restarting...");
    delay(1000);
    ESP.restart();
  }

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
  Serial.printf(" Pumps    : drain D%d, refill D%d (relay active %s)\n",
                PIN_DRAIN, PIN_REFILL, RELAY_ACTIVE_LOW ? "LOW" : "HIGH");
  Serial.printf(" Feeder   : 360 servo D%d, write(%d) %d ms, back write(%d) %d ms per portion\n",
                PIN_FEEDER, FEEDER_SPEED, FEEDER_TIME_MS, FEEDER_BACK_SPEED, FEEDER_BACK_MS);
  Serial.printf(" Sonar    : food trig D%d echo D%d, water trig D%d echo D%d\n",
                foodSonar.trig, foodSonar.echo, waterSonar.trig, waterSonar.echo);
  hr();

  // After a reboot the pumps always start OFF: reset the dashboard switches to match,
  // so a pump that was on before the reboot doesn't start again by itself.
  // clearPending keeps re-writing it until control/ shows the switch off.
  for (auto &p : pumps) {
    p.clearPending = true;
    queueClearControl(p);
    reportPump(p, nullptr);
  }
  reportFeeder(false);
  if (WiFi.status() == WL_CONNECTED) {
    raiseAlert("offline", "info", "Gateway started",
               {{"IP", WiFi.localIP().toString()}, {"Wi-Fi", String(WiFi.RSSI()) + " dBm"}});
  }

  // All on core 1 (core 0 runs Wi-Fi), so the priorities decide who runs first.
  xTaskCreatePinnedToCore(controlTask, "control", 4096,  nullptr, PRIO_CONTROL, &hControl, APP_CORE);
  xTaskCreatePinnedToCore(rxTask,      "rx",      6144,  nullptr, PRIO_RX,      &hRx,      APP_CORE);
  xTaskCreatePinnedToCore(sensorTask,  "sensor",  4096,  nullptr, PRIO_SENSOR,  &hSensor,  APP_CORE);
  xTaskCreatePinnedToCore(cloudTask,   "cloud",   12288, nullptr, PRIO_CLOUD,   &hCloud,   APP_CORE);
  Serial.println(" RTOS     : tasks control(4) rx(3) sensor(2) cloud(1) started");
}

// ---------- Loop: RTOS health report (evidence for the report: stack margins, queue use) ----------
void loop() {
  vTaskDelay(pdMS_TO_TICKS(30000));
  // On ESP32 the high-water mark is in bytes: the least free stack each task has ever had
  Serial.printf(" E4       : cloud %s | stored readings waiting %lu, lost (buffer full) %lu | jobs skipped offline %lu\n",
                cloudUp ? "UP" : "DOWN", (unsigned long)bufPendingStat.load(), (unsigned long)bufDropped.load(),
                (unsigned long)jobsOffline.load());
  Serial.printf(" RTOS     : free heap %lu B (min %lu) | stack free B: control %u rx %u sensor %u cloud %u | "
                "cloudQ %u/32 urgentQ %u/16 rxQ %u/16 | dropped jobs %lu readings %lu | echo ISR %lu\n",
                (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(),
                (unsigned)uxTaskGetStackHighWaterMark(hControl), (unsigned)uxTaskGetStackHighWaterMark(hRx),
                (unsigned)uxTaskGetStackHighWaterMark(hSensor),  (unsigned)uxTaskGetStackHighWaterMark(hCloud),
                (unsigned)uxQueueMessagesWaiting(cloudQueue), (unsigned)uxQueueMessagesWaiting(urgentQueue),
                (unsigned)uxQueueMessagesWaiting(rxQueue),
                (unsigned long)jobsDropped.load(), (unsigned long)readingsDropped.load(),
                (unsigned long)echoIsrCount);
}
