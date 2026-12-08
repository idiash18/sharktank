// Firebase Realtime Database over REST, and cloudTask, the only task that uses the network.
//  E5: HTTPS with certificate check (root_ca.h) + Firebase Auth ID token; secrets in secrets.h.
//  E4: after a network failure the cloud is marked DOWN and calls return at once (no
//      blocking); one probe every CLOUD_PROBE_MS; readings wait in flash (buffer.cpp).
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "gateway.h"
#include "secrets.h"   // FB_API_KEY, FB_DB_URL, FB_EMAIL, FB_PASSWORD
#include "root_ca.h"   // ROOT_CA_PEM

// ---------- Cloud up/down (E4) ----------
std::atomic<bool> cloudUp{true};
static uint32_t cloudDownAt    = 0;       // last failure; next probe is CLOUD_PROBE_MS later
static uint32_t cloudDownSince = 0;       // start of this outage
static bool     cloudCameBack  = false;   // cloudTask reports it once

String httpText(int code) {
  if (code == CLOUD_OFFLINE) return "cloud offline";
  return code > 0 ? String(code) : HTTPClient::errorToString(code);
}

static void markCloudDown(const String &why) {
  if (cloudUp) {
    logLine("CLOUD", "DOWN (%s) - readings are kept in flash until it is back", why.c_str());
    cloudDownSince = millis();
  }
  cloudUp = false;
  cloudDownAt = millis();
}

static void markCloudUp() {
  if (cloudUp) return;
  cloudUp = true;
  cloudCameBack = true;
  logLine("CLOUD", "UP again after %lu s", (unsigned long)((millis() - cloudDownSince) / 1000));
}

// May we use the network now? Yes when up, or when the next probe is due.
static bool cloudReachable() {
  if (WiFi.status() != WL_CONNECTED) { markCloudDown("Wi-Fi not connected"); return false; }
  return cloudUp || millis() - cloudDownAt >= CLOUD_PROBE_MS;
}

// ---------- HTTPS ----------
// One POST on a fresh TLS connection (login, Discord). The server certificate is checked.
int httpsPost(const String &url, const String &body, String *response) {
  WiFiClientSecure client;
  client.setCACert(ROOT_CA_PEM);
  HTTPClient http;
  http.begin(client, url);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  if (response && code > 0) *response = http.getString();
  http.end();
  return code;
}

// ---------- Firebase Auth ----------
static String   idToken;
static uint32_t tokenAt = 0;

static bool firebaseLogin() {
  if (WiFi.status() != WL_CONNECTED) return false;
  JsonDocument req;
  req["email"] = FB_EMAIL;
  req["password"] = FB_PASSWORD;
  req["returnSecureToken"] = true;
  String body, reply;
  serializeJson(req, body);

  int code = httpsPost(String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FB_API_KEY,
                       body, &reply);
  if (code != 200) {
    logLine("FIREBASE", "login failed (%s) - check FB_API_KEY / FB_EMAIL / FB_PASSWORD", httpText(code).c_str());
    idToken = "";
    return false;
  }
  JsonDocument res;
  deserializeJson(res, reply);
  idToken = res["idToken"].as<String>();
  tokenAt = millis();
  logLine("FIREBASE", "login OK");
  return true;
}

static bool ensureToken() {
  if (!cloudReachable()) return false;
  bool expired = idToken.isEmpty() || millis() - tokenAt > TOKEN_LIFETIME_MS;
  if (expired && !firebaseLogin()) { markCloudDown("login failed"); return false; }
  return true;
}

// ---------- Database requests ----------
// The TLS connection is kept open between requests (keep-alive): only the first one
// pays for the ~1 s handshake, later ones take ~0.1-0.2 s.
static WiFiClientSecure fbClient;
static HTTPClient       fbHttp;

static int firebaseRequest(const char *method, const String &path, const String &json, String *response) {
  fbHttp.begin(fbClient, String(FB_DB_URL) + "/" + path + ".json?auth=" + idToken);
  fbHttp.addHeader("Content-Type", "application/json");
  int code = fbHttp.sendRequest(method, json);
  if (code > 0) {
    String body = fbHttp.getString();   // read it all, so the next request starts clean
    if (response && code == 200) *response = body;
  }
  fbHttp.end();                         // keeps the connection open when the server allows it
  if (code < 0) fbClient.stop();        // broken connection: next request opens a new one
  return code;
}

// method: GET, PUT (overwrite), POST (new child, push id), PATCH (some children), DELETE.
// Returns the HTTP code, a negative HTTPClient error, or CLOUD_OFFLINE.
int firebaseSend(const char *method, const String &path, const String &json, String *response) {
  if (!ensureToken()) return CLOUD_OFFLINE;
  static bool ready = false;
  if (!ready) {
    fbClient.setCACert(ROOT_CA_PEM);
    fbHttp.setReuse(true);
    ready = true;
  }
  int code = firebaseRequest(method, path, json, response);
  if (code < 0) code = firebaseRequest(method, path, json, response);   // stale keep-alive: retry once
  if (code == 401 && firebaseLogin()) code = firebaseRequest(method, path, json, response);   // token expired early

  if (code < 0 || code >= 500) markCloudDown(String(method) + " " + path + ": " + httpText(code));
  else                         markCloudUp();   // Firebase answered
  return code;
}

// ---------- Jobs: how other tasks ask cloudTask to talk to the Internet ----------
// Never blocks: a full queue drops the job (counted in the stats). Urgent jobs (pump/
// feeder state) use their own FIFO queue, so "on" then "off" can't arrive reversed.
void enqueueJob(CloudJob *j, bool urgent) {
  if (xQueueSend(urgent ? urgentQueue : cloudQueue, &j, 0) != pdTRUE) {
    delete j;
    jobsDropped++;
  }
}

void queueRequest(const char *method, const String &path, const String &body, bool urgent) {
  CloudJob *j = new CloudJob();
  j->kind = CloudJob::HTTP;
  j->method = method;
  j->path = path;
  j->body = body;
  enqueueJob(j, urgent);
}

void cloudWrite(const char *method, const String &path, JsonDocument &doc, bool urgent) {
  doc["ts"][".sv"] = "timestamp";   // Firebase fills in its own time
  String body;
  serializeJson(doc, body);
  queueRequest(method, path, body, urgent);
}

// ---------- Polling the dashboard's writes ----------
// control/ (pump switches + e-stop) -> controlTask decides what the pumps do
static void pollControl() {
  String body;
  if (firebaseSend("GET", "control", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;

  ActuatorCmd c = {};
  c.kind = ActuatorCmd::CONTROL;
  c.estop = doc["estop"]["on"] | false;
  strlcpy(c.by, doc["estop"]["by"] | "?", sizeof(c.by));
  for (int i = 0; i < NUM_PUMPS; i++) c.want[i] = doc[pumpId(i)]["on"] | false;
  if (xQueueSend(actuatorQueue, &c, 0) != pdTRUE) logLine("RTOS", "actuatorQueue full - control snapshot dropped");
}

void requestWaterChange(const char *by) {
  ActuatorCmd c = {};
  c.kind = ActuatorCmd::WATER_CHANGE;
  strlcpy(c.by, by, sizeof(c.by));
  if (xQueueSend(actuatorQueue, &c, pdMS_TO_TICKS(1000)) != pdTRUE) logLine("RTOS", "actuatorQueue full - water change dropped");
}

static void requestFeed(int portions, const char *by) {
  ActuatorCmd c = {};
  c.kind = ActuatorCmd::FEED;
  c.portions = portions;
  strlcpy(c.by, by, sizeof(c.by));
  if (xQueueSend(actuatorQueue, &c, pdMS_TO_TICKS(1000)) != pdTRUE) logLine("RTOS", "actuatorQueue full - feed dropped");
}

// settings/schedule/portions, default 1
static int readPortions() {
  String body;
  if (firebaseSend("GET", "settings/schedule/portions", "", &body) != 200) return 1;
  int n = body.toInt();   // "null" -> 0
  return constrain(n > 0 ? n : 1, 1, FEEDER_MAX_PORTIONS);
}

// commands/{id} = {cmd, by, ts, portions?}. estop/resume are only logged (the state is in
// control/estop). feed / water_change run unless older than COMMAND_TTL_MS (pressed while offline).
static void pollCommands() {
  String body;
  if (firebaseSend("GET", "commands", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body) || !doc.is<JsonObject>()) return;

  for (JsonPair kv : doc.as<JsonObject>()) {
    const char *cmd = kv.value()["cmd"] | "";
    const char *by  = kv.value()["by"] | "?";
    String path = String("commands/") + kv.key().c_str();

    if (!strcmp(cmd, "estop") || !strcmp(cmd, "resume")) {
      logLine("COMMAND", "%s (by %s)", cmd, by);
      firebaseSend("DELETE", path, "");
    } else if (!strcmp(cmd, "feed") || !strcmp(cmd, "water_change")) {
      if (!clockSynced()) continue;   // can't tell its age yet
      uint64_t ts = kv.value()["ts"] | (uint64_t)0;
      firebaseSend("DELETE", path, "");   // remove first, so a reboot can't run it twice
      if (ts == 0 || nowMs() > ts + COMMAND_TTL_MS) {
        logLine("COMMAND", "%s (by %s) dropped - older than %lu s", cmd, by, (unsigned long)(COMMAND_TTL_MS / 1000));
        continue;
      }
      if (!strcmp(cmd, "water_change")) {
        requestWaterChange(by);
      } else {
        int portions = kv.value()["portions"] | 0;
        requestFeed(portions > 0 ? constrain(portions, 1, FEEDER_MAX_PORTIONS) : readPortions(), by);
      }
    }
  }
}

// settings/schedule/feed_times = ["08:00", "18:00"] (local time); each slot runs once a day
static void checkFeedSchedule() {
  if (!clockSynced()) return;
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
    if (!strcmp(v | "", hhmm)) {
      lastSlot = slot;
      requestFeed(readPortions(), "schedule");
      return;
    }
  }
}

// settings/levels = {aquarium: {empty_mm, full_mm}, food: {...}} from the dashboard's
// "Calibrate". A failed read keeps the last values; a missing entry uses config.h defaults.
static void pollLevels() {
  String body;
  if (firebaseSend("GET", "settings/levels", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;   // "null" -> empty doc -> defaults
  LevelCal aq   = {doc["aquarium"]["empty_mm"] | AQUARIUM_EMPTY_MM, doc["aquarium"]["full_mm"] | AQUARIUM_FULL_MM};
  LevelCal food = {doc["food"]["empty_mm"] | FOOD_EMPTY_MM, doc["food"]["full_mm"] | FOOD_FULL_MM};
  if (setLevelCalibration(aq, food))
    logLine("LEVEL", "calibration: aquarium empty %ld full %ld, food empty %ld full %ld mm",
            aq.emptyMm, aq.fullMm, food.emptyMm, food.fullMm);
}

// settings/ai = {auto: bool} from the dashboard's AI switch. A failed read keeps the last value.
static void pollAiSettings() {
  String body;
  if (firebaseSend("GET", "settings/ai/auto", "", &body) != 200) return;
  bool on = body == "true";
  if (aiAuto.exchange(on) != on) logLine("AI", "auto water change %s", on ? "ON" : "OFF");
}

// ---------- cloudTask (priority 1) ----------
// Urgent jobs first, then normal jobs, then stored readings (E4) when nothing else waits;
// the polls run on their own timers in between.
static void runJob(CloudJob &j) {
  if (j.kind == CloudJob::READING) { uploadReading(j.rec); return; }   // stored in flash if offline
  if (!ensureToken()) { jobsOffline++; return; }
  if (j.kind == CloudJob::ALERT)   { sendAlert(j); return; }
  int code = firebaseSend(j.method.c_str(), j.path, j.body);
  if (code != 200) logLine("FIREBASE", "%s %s failed (%s)", j.method.c_str(), j.path.c_str(), httpText(code).c_str());
}

void cloudTask(void *) {
  uint32_t lastControl = 0, lastCommands = 0, lastSchedule = 0, lastLevels = 0, lastCalib = 0;
  bool levelsRead = false, calibRead = false;   // read settings right away at boot
  for (;;) {
    if (cloudCameBack) {
      cloudCameBack = false;
      resyncDevices = true;   // pump changes made while offline were not uploaded
      raiseAlert("offline", "info", "Gateway is back online",
                 {{"Offline for", String((millis() - cloudDownSince) / 1000) + " s"},
                  {"Stored readings to upload", String(bufferPending())}});
    }

    bool backlog = cloudUp && bufferPending() > 0 && clockSynced();   // flushing needs the real time
    CloudJob *j;
    if (xQueueReceive(urgentQueue, &j, 0) == pdTRUE ||
        xQueueReceive(cloudQueue, &j, pdMS_TO_TICKS(backlog ? 0 : 100)) == pdTRUE) {
      runJob(*j);
      delete j;
    } else if (backlog) {
      bufferFlush();
    }

    uint32_t now = millis();
    if (now - lastControl  >= CONTROL_POLL_MS)       { lastControl  = now; pollControl(); }
    if (now - lastCommands >= COMMAND_POLL_MS)       { lastCommands = now; pollCommands(); }
    if (now - lastSchedule >= FEED_SCHEDULE_POLL_MS) { lastSchedule = now; checkFeedSchedule(); }
    if (!levelsRead || now - lastLevels >= LEVELS_POLL_MS) { levelsRead = true; lastLevels = now; pollLevels(); }
    if (!calibRead || now - lastCalib >= CALIB_POLL_MS)   { calibRead = true;  lastCalib = now;  pollCalibration(); pollAiSettings(); }
  }
}
