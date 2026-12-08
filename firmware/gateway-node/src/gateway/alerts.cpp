// Alerts: shown on the dashboard (alerts/) and sent to Discord as a card.
// `type` is one of ALERT_TYPES in dashboard config.ts; settings/alerts/{type} = false turns
// Discord off for that type (the dashboard still shows it).
#include <WiFi.h>
#include "gateway.h"
#include "secrets.h"   // DISCORD_WEBHOOK_URL

#ifndef DISCORD_WEBHOOK_URL
#define DISCORD_WEBHOOK_URL ""
#endif

int updateWatch(Watch &w, bool bad, uint8_t need) {
  if (bad == w.active) { w.streak = 0; return 0; }
  if (++w.streak < need) return 0;   // must disagree `need` times in a row
  w.active = bad;
  w.streak = 0;
  return bad ? 1 : -1;
}

// Called from any task: prints now, cloudTask sends it later.
void raiseAlert(const char *type, const char *level, const String &title,
                std::initializer_list<AlertField> fields) {
  logLine("ALERT", "[%s] %s", level, title.c_str());
  CloudJob *j = new CloudJob();
  j->kind = CloudJob::ALERT;
  j->type = type;
  j->level = level;
  j->title = title;
  j->fields.assign(fields.begin(), fields.end());
  enqueueJob(j);
}

// ---------- Water quality / sensor faults (rxTask) ----------
static bool outOfRange(const Range &r, float v, bool alertOn) {
  float m = alertOn ? r.margin : 0;      // hysteresis while the alert is on
  float lo = r.lo > 0 ? r.lo + m : r.lo; // lo = 0: no lower limit
  return v < lo || v > r.hi - m;
}

void checkRange(const Range &r, Watch &w, bool ok, float v) {
  if (!ok) return;   // a dead sensor is reported by checkFault
  int e = updateWatch(w, outOfRange(r, v, w.active), QUALITY_CONFIRM);
  if (e == 0) return;
  String val  = String(v, r.decimals) + r.unit;
  String safe = String(r.lo, r.decimals) + " – " + String(r.hi, r.decimals) + r.unit;
  String title = e > 0 ? String(r.name) + " is out of the safe range: " + val + " (safe " + safe + ")"
                       : String(r.name) + " is back to normal: " + val;
  raiseAlert("water_quality", e > 0 ? "warn" : "info", title, {{"Reading", "**" + val + "**"}, {"Safe range", safe}});
}

void checkFault(const char *name, Watch &w, bool ok) {
  int e = updateWatch(w, !ok, 2);
  if (e > 0) raiseAlert("sensor_fault", "warn", String(name) + " sensor is not responding (unplugged?)");
  if (e < 0) raiseAlert("sensor_fault", "info", String(name) + " sensor is working again");
}

// ---------- Discord card ----------
//   ┃ 💧  Water quality                      <- category
//   ┃ pH is out of the safe range: 8.10      <- title, links to the dashboard
//   ┃ Status        Reading     Safe range   <- fields
//   ┃ SharkTank Gateway • up 2h 05m • 14:32
struct Category { const char *type, *label; };
static const Category CATEGORIES[] = {
  {"water_quality", "💧  Water quality"},  {"trend",        "📈  AI trend"},
  {"food_low",      "🍤  Food container"}, {"tanks",        "🌊  Water level"},
  {"offline",       "📡  Connection"},     {"water_change", "🔄  Water change"},
  {"sensor_fault",  "🔌  Sensor fault"},  {"ai",           "🤖  On-device AI"},
};

static const char *alertCategory(const char *type) {
  for (const Category &c : CATEGORIES)
    if (!strcmp(type, c.type)) return c.label;
  return "🐟  Aquarium";
}

// "`████████░░`  **80%**"
String levelBar(int pct) {
  pct = constrain(pct, 0, 100);
  int filled = (pct + 5) / 10;
  String s = "`";
  for (int i = 0; i < 10; i++) s += i < filled ? "█" : "░";
  return s + "`  **" + pct + "%**";
}

// "3d 4h" / "2h 05m" / "4m 10s"
static String uptimeText() {
  unsigned long s = millis() / 1000;
  char buf[16];
  if (s >= 86400)     snprintf(buf, sizeof(buf), "%lud %luh", s / 86400, s / 3600 % 24);
  else if (s >= 3600) snprintf(buf, sizeof(buf), "%luh %02lum", s / 3600, s / 60 % 60);
  else                snprintf(buf, sizeof(buf), "%lum %02lus", s / 60, s % 60);
  return buf;
}

static bool sendDiscord(const CloudJob &j) {
  if (strlen(DISCORD_WEBHOOK_URL) == 0 || WiFi.status() != WL_CONNECTED) return false;
  bool crit = j.level == "crit", warn = j.level == "warn";

  JsonDocument doc;
  doc["username"] = "Smart Aquarium";
  bool ping = crit && DISCORD_PING_ON_CRIT;
  if (ping) doc["content"] = "@here";
  JsonArray parse = doc["allowed_mentions"]["parse"].to<JsonArray>();   // empty = never ping by accident
  if (ping) parse.add("everyone");

  JsonObject e = doc["embeds"].add<JsonObject>();
  e["author"]["name"] = alertCategory(j.type.c_str());
  e["title"] = j.title;
  e["url"]   = DASHBOARD_URL;
  e["color"] = crit ? 0xED4245 : warn ? 0xFAA61A : 0x57F287;   // red / amber / green bar

  JsonArray fs = e["fields"].to<JsonArray>();
  JsonObject f = fs.add<JsonObject>();
  f["name"] = "Status";
  f["value"] = crit ? "🔴  **Critical**" : warn ? "🟠  **Warning**" : "🟢  **Normal**";
  f["inline"] = true;
  for (const AlertField &x : j.fields) {
    JsonObject g = fs.add<JsonObject>();
    g["name"] = x.name;
    g["value"] = x.value;
    g["inline"] = true;
  }

  e["footer"]["text"] = "SharkTank Gateway  •  up " + uptimeText();
  if (clockSynced()) {   // Discord shows it in each reader's local time
    time_t now = time(nullptr);
    char iso[25];
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    e["timestamp"] = iso;
  }

  String body;
  serializeJson(doc, body);
  int code = httpsPost(DISCORD_WEBHOOK_URL, body);
  bool ok = code == 200 || code == 204;   // Discord answers 204 No Content
  if (!ok) logLine("DISCORD", "failed (%s)", httpText(code).c_str());
  return ok;
}

static bool discordEnabled(const char *type) {
  String body;
  if (firebaseSend("GET", String("settings/alerts/") + type, "", &body) != 200) return true;   // missing = on
  body.trim();
  return body != "false";
}

// cloudTask: send one alert
void sendAlert(const CloudJob &j) {
  bool sent = discordEnabled(j.type.c_str()) && cloudUp && sendDiscord(j);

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
