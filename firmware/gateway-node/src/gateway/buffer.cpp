// ======================= Store-and-forward (E4) - cloudTask only =======================
// readings/{node} is the history the dashboard charts and the AI learns from, so no
// reading may be lost while the Internet or Firebase is down. Then the reading is
// appended to a file in flash (LittleFS, survives a reboot). When the cloud is back,
// stored readings go up oldest first, BUFFER_BATCH per request, between live jobs:
//  - each keeps the time it was measured, not the upload time
//  - its key is a push id made from that time, so it sorts into the right place; the
//    random part comes from boot id + seq, so a repeated upload writes the same keys
//    again (no duplicates)
//  - latest/*, heartbeat and alerts are not stored: the next value replaces them anyway
// Files: /e4buf.bin = StoredReading records; /e4pos.bin = how many are uploaded.
#include <LittleFS.h>
#include "gateway.h"

static const char *BUF_FILE = "/e4buf.bin";
static const char *POS_FILE = "/e4pos.bin";

uint32_t bootId = 0;
std::atomic<uint32_t> bufPendingStat{0};
std::atomic<uint32_t> bufDropped{0};

static bool     fsOk = false;
static uint32_t bufCount = 0;   // records in BUF_FILE
static uint32_t bufSent  = 0;   // of those, already uploaded

uint32_t bufferPending() { return bufCount - bufSent; }

static void bufferSavePos() {
  File p = LittleFS.open(POS_FILE, "w");
  if (p) { p.write((const uint8_t *)&bufSent, sizeof(bufSent)); p.close(); }
  bufPendingStat = bufferPending();
}

static void bufferClear() {
  LittleFS.remove(BUF_FILE);
  LittleFS.remove(POS_FILE);
  bufCount = bufSent = 0;
  bufPendingStat = 0;
}

// setup(): mount the file system and pick up readings left from before a reboot
void bufferBegin() {
  bootId = esp_random();
  fsOk = LittleFS.begin(true);   // true = format the partition the first time
  if (!fsOk) { logLine("BUFFER", "LittleFS mount failed - offline readings will be lost"); return; }

  File f = LittleFS.open(BUF_FILE, "r");
  bufCount = f ? f.size() / sizeof(StoredReading) : 0;
  if (f) f.close();
  File p = LittleFS.open(POS_FILE, "r");
  bufSent = 0;
  if (p) { p.read((uint8_t *)&bufSent, sizeof(bufSent)); p.close(); }
  if (bufSent >= bufCount) bufferClear();
  bufPendingStat = bufferPending();
  logLine("BUFFER", "flash OK, %lu stored readings waiting", (unsigned long)bufferPending());
}

static void bufferAppend(const StoredReading &rec) {
  if (!fsOk || bufCount >= BUFFER_MAX) { bufDropped++; return; }
  File f = LittleFS.open(BUF_FILE, "a");
  bool ok = f && f.write((const uint8_t *)&rec, sizeof(rec)) == sizeof(rec);
  if (f) f.close();
  if (!ok) { bufDropped++; return; }
  bufCount++;
  bufPendingStat = bufferPending();
  logLine("BUFFER", "stored %s #%lu in flash (%lu waiting)", rec.node, (unsigned long)rec.seq,
          (unsigned long)bufferPending());
}

// Measurement time in Unix ms, 0 if unknown (measured before NTP in an earlier boot)
static uint64_t readingTs(const StoredReading &rec) {
  if (rec.tsMs) return rec.tsMs;
  if (rec.bootId == bootId && clockSynced()) return nowMs() - (millis() - rec.capturedMs);
  return 0;
}

// Firebase-style push id: 8 chars of time + 12 chars from `seed`; sorts by time like POST keys
static String pushIdFor(uint64_t ms, uint64_t seed) {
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

// Fields of readings/{node} and latest/{node} (dashboard/SCHEMA.md). A failed sensor is
// left out. The caller adds ts.
void readingToJson(const StoredReading &s, JsonObject o) {
  bool tempOk = s.ok & 1, phOk = s.ok & 2, turbOk = s.ok & 4, tdsOk = s.ok & 8;
  o["node"] = s.node;
  o["seq"]  = s.seq;
  if (phOk)   o["ph"] = s.ph;
  if (tempOk) o["water_temp"] = s.temp;
  if (tempOk && (s.ok & 16)) o["temp_raw"] = s.tempRaw;   // older stored records have no raw value
  if (turbOk) o["turbidity"] = s.turb;
  if (tdsOk)  o["tds"] = s.tds;
  o["ph_v"]    = s.phV;
  o["turb_v"]  = s.turbV;
  o["tds_v"]   = s.tdsV;
  o["temp_ok"] = tempOk;
  o["ph_ok"]   = phOk;
  o["turb_ok"] = turbOk;
  o["tds_ok"]  = tdsOk;
  if (s.hasStats) {
    o["rx"]   = s.rx;
    o["lost"] = s.lost;
  }
}

// Network failure or server error: worth trying again. 4xx errors never fix themselves.
static bool retryLater(int code) { return code == CLOUD_OFFLINE || code < 0 || code >= 500; }

// readings/{node}/{key}: the same reading always gets the same key (no duplicates on retry)
static String historyPath(const StoredReading &rec, uint64_t ts) {
  uint64_t seed = ((uint64_t)rec.bootId << 32) ^ rec.seq ^ ((uint64_t)rec.capturedMs << 16);
  return String(rec.node) + "/" + pushIdFor(ts, seed);
}

// A new reading: latest/{node} (what the dashboard shows now) and readings/{node} (history)
// in ONE multi-path PATCH. Stored in flash if it can't go up now (latest is not stored).
void uploadReading(StoredReading &rec) {
  if (!rec.tsMs) rec.tsMs = readingTs(rec);   // fix the time while still in the same boot
  JsonDocument doc;
  JsonObject latest = doc[String("latest/") + rec.node].to<JsonObject>();
  readingToJson(rec, latest);
  latest["ts"][".sv"] = "timestamp";
  if (rec.tsMs) {
    JsonObject h = doc["readings/" + historyPath(rec, rec.tsMs)].to<JsonObject>();
    readingToJson(rec, h);
    h["ts"] = rec.tsMs;
  }
  String json;
  serializeJson(doc, json);
  int code = firebaseSend("PATCH", "", json);   // "" = database root

  if (code == 200 && !rec.tsMs) {   // clock not set yet: history gets the server's time
    JsonDocument hist;
    readingToJson(rec, hist.to<JsonObject>());
    hist["ts"][".sv"] = "timestamp";
    json = "";
    serializeJson(hist, json);
    code = firebaseSend("POST", String("readings/") + rec.node, json);
  }
  if (code == 200) return;
  if (retryLater(code)) bufferAppend(rec);
  else logLine("FIREBASE", "reading %s #%lu failed (%s), not stored", rec.node, (unsigned long)rec.seq, httpText(code).c_str());
}

// Upload the next BUFFER_BATCH stored readings in one multi-path PATCH on readings/
void bufferFlush() {
  if (!bufferPending() || !clockSynced()) return;
  File f = LittleFS.open(BUF_FILE, "r");
  if (!f || !f.seek(bufSent * sizeof(StoredReading))) {
    if (f) f.close();
    logLine("BUFFER", "file unreadable - cleared");
    bufferClear();
    return;
  }

  JsonDocument batch;
  StoredReading rec;
  uint32_t n = 0;
  while (n < BUFFER_BATCH && bufSent + n < bufCount && f.read((uint8_t *)&rec, sizeof(rec)) == sizeof(rec)) {
    rec.node[sizeof(rec.node) - 1] = '\0';
    uint64_t ts = readingTs(rec);
    bool unknown = ts == 0;
    if (unknown) ts = nowMs();
    JsonObject o = batch[historyPath(rec, ts)].to<JsonObject>();
    readingToJson(rec, o);
    o["ts"] = ts;
    o["buffered"] = true;   // uploaded late, from flash
    if (unknown) o["ts_unknown"] = true;
    n++;
  }
  f.close();
  if (n == 0) { bufferClear(); return; }

  String json;
  serializeJson(batch, json);
  int code = firebaseSend("PATCH", "readings", json);
  if (code != 200 && retryLater(code)) return;   // still down: keep them
  if (code != 200) logLine("BUFFER", "%lu readings rejected (%s), skipped", (unsigned long)n, httpText(code).c_str());

  bufSent += n;
  if (bufSent >= bufCount) {
    bufferClear();
    logLine("BUFFER", "all stored readings uploaded");
  } else {
    bufferSavePos();
    logLine("BUFFER", "uploaded %lu, %lu still waiting", (unsigned long)n, (unsigned long)bufferPending());
  }
}
