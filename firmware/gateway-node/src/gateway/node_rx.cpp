// Readings from sensor nodes over ESP-NOW (rxTask): packet-loss stats, water temperature
// from the gateway's own probe, upload, water-quality alerts.
#include <esp_now.h>
#include "gateway.h"

// ---------- ESP-NOW receive (runs in the Wi-Fi task: only copy into the queue) ----------
#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onRecv(const esp_now_recv_info_t *, const uint8_t *data, int len) {
#else
static void onRecv(const uint8_t *, const uint8_t *data, int len) {
#endif
  if (len != sizeof(NodeReading)) return;
  if (((const NodeReading *)data)->version != MSG_VERSION) return;
  if (xQueueSend(rxQueue, data, 0) != pdTRUE) readingsDropped++;   // never block the Wi-Fi task
}

bool nodeRxBegin() {
  if (esp_now_init() != ESP_OK) return false;
  esp_now_register_recv_cb(onRecv);
  return true;
}

// ---------- Per-node stats (lost = gaps in seq) ----------
struct NodeStats {
  bool     seen;
  char     id[8];
  uint32_t lastSeq, received, lost;
};
static NodeStats stats[8];

static NodeStats *statsFor(const char *id) {
  for (NodeStats &s : stats)
    if (s.seen && !strncmp(s.id, id, sizeof(s.id))) return &s;
  for (NodeStats &s : stats)
    if (!s.seen) { s.seen = true; strlcpy(s.id, id, sizeof(s.id)); return &s; }
  return nullptr;
}

static void countSeq(NodeStats &s, uint32_t seq) {
  if (s.received > 0 && seq < s.lastSeq) s.received = s.lost = 0;              // node rebooted
  if (s.received > 0 && seq > s.lastSeq + 1) s.lost += seq - s.lastSeq - 1;
  s.lastSeq = seq;
  s.received++;
}

// DFRobot TDS formula, compensated to 25 °C (same as the sensor node)
static float voltageToTDS(float v, float tempC) {
  float c = v / (1.0 + 0.02 * (tempC - 25.0));
  float tds = (133.42 * c * c * c - 255.86 * c * c + 857.39 * c) * 0.5;
  return tds < 0 ? 0 : tds;
}

static String show(bool ok, float v, int decimals, const char *unit) {
  return ok ? String(v, decimals) + unit : String("--");
}

// ---------- One reading ----------
static Watch phWatch, tdsWatch, turbWatch, tempWatch;   // value out of range
static Watch phFault, tdsFault, turbFault, tempFault;   // sensor flag set

static void handleReading(NodeReading &r) {
  r.nodeId[sizeof(r.nodeId) - 1] = '\0';
  NodeStats *s = statsFor(r.nodeId);
  if (s) countSeq(*s, r.seq);

  // Water temp comes from the gateway's probe (-127 / 85 °C errors are never stored, so it
  // goes stale -> fault). Calibrate it, then redo the node's TDS (it assumed 25 °C).
  float raw, t = NAN;
  if (getWaterTemp(raw)) {
    t = calibratedTemp(raw);
    r.waterTempC = t;
    r.flags &= ~FLAG_TEMP_FAIL;
    if (!(r.flags & FLAG_TDS_FAIL)) r.tdsPpm = voltageToTDS(r.tdsVolt, t);
  } else {
    r.flags |= FLAG_TEMP_FAIL;
  }
  applyCalibration(r);   // dashboard calibration: upload, history and alerts use it

  bool tempOk = !(r.flags & FLAG_TEMP_FAIL), phOk = !(r.flags & FLAG_PH_FAIL);
  bool turbOk = !(r.flags & FLAG_TURB_FAIL), tdsOk = !(r.flags & FLAG_TDS_FAIL);

  uint32_t total = s ? s->received + s->lost : 0;
  logLine("NODE", "%s #%lu | temp %s | pH %s [%.3fV] | turb %s [%.3fV] | TDS %s [%.3fV] | lost %lu (%.1f%%)",
          r.nodeId, (unsigned long)r.seq, show(tempOk, r.waterTempC, 2, " C").c_str(),
          show(phOk, r.ph, 2, "").c_str(), r.phVolt,
          show(turbOk, r.turbidityNtu, 1, " NTU").c_str(), r.turbVolt,
          show(tdsOk, r.tdsPpm, 1, " ppm").c_str(), r.tdsVolt,
          (unsigned long)(s ? s->lost : 0), total ? 100.0 * s->lost / total : 0.0);

  // ---- Upload: latest/ + readings/ in one request by cloudTask (kept in flash if offline, E4) ----
  StoredReading rec = {};
  rec.tsMs = clockSynced() ? nowMs() : 0;
  rec.bootId = bootId;
  rec.capturedMs = millis();
  strlcpy(rec.node, r.nodeId, sizeof(rec.node));
  rec.seq = r.seq;
  rec.ph = r.ph;     rec.temp = r.waterTempC;  rec.turb = r.turbidityNtu;  rec.tds = r.tdsPpm;
  rec.phV = r.phVolt; rec.turbV = r.turbVolt;  rec.tdsV = r.tdsVolt;
  rec.ok = (tempOk ? 1 : 0) | (phOk ? 2 : 0) | (turbOk ? 4 : 0) | (tdsOk ? 8 : 0) | (tempOk ? 16 : 0);
  rec.tempRaw = tempOk ? raw : 0;
  if (s) {
    rec.hasStats = true;
    rec.rx = s->received;
    rec.lost = s->lost;
  }

  CloudJob *j = new CloudJob();
  j->kind = CloudJob::READING;
  j->rec = rec;
  enqueueJob(j);

  // ---- Alerts ----
  checkFault("Water temp", tempFault, tempOk);
  checkFault("pH", phFault, phOk);
  checkFault("Turbidity", turbFault, turbOk);
  checkFault("TDS", tdsFault, tdsOk);
  checkRange(TEMP_RANGE, tempWatch, tempOk, r.waterTempC);
  checkRange(PH_RANGE, phWatch, phOk, r.ph);
  checkRange(TURB_RANGE, turbWatch, turbOk, r.turbidityNtu);
  checkRange(TDS_RANGE, tdsWatch, tdsOk, r.tdsPpm);

  // ---- E7: on-device AI ----
  aiCheck(phOk ? r.ph : NAN, tempOk ? r.waterTempC : NAN, turbOk ? r.turbidityNtu : NAN, tdsOk ? r.tdsPpm : NAN);
}

// ---------- rxTask (priority 3) ----------
// Blocks on rxQueue (no polling); the 1 s timeout is only for the offline check.
void rxTask(void *) {
  Watch offline;
  uint32_t lastRx = millis(), lastWarn = 0;
  for (;;) {
    NodeReading r;
    if (xQueueReceive(rxQueue, &r, pdMS_TO_TICKS(1000)) == pdTRUE) {
      handleReading(r);
      lastRx = millis();
    }
    uint32_t quiet = millis() - lastRx;

    int e = updateWatch(offline, quiet > NODE_OFFLINE_MS, 1);
    if (e > 0) raiseAlert("offline", "crit", "Sensor node is offline (no data for " + String(NODE_OFFLINE_MS / 1000) + " s)");
    if (e < 0) raiseAlert("offline", "info", "Sensor node is back online");

    if (quiet > NO_DATA_WARN_MS && millis() - lastWarn > NO_DATA_WARN_MS) {
      lastWarn = millis();
      logLine("NODE", "no data for %lu s (node off / wrong GATEWAY_MAC?)", (unsigned long)(quiet / 1000));
    }
  }
}
