// settings/calibration from the dashboard (Water quality -> Calibrate):
//   ph:        {points: [{v, ph}, ...]}  module voltage (ph_v) in a buffer of known pH
//   tds:       {k}                       tds = uncalibrated tds * k
//   turbidity: {clear_v}                 module voltage (turb_v) in clear water = 0 NTU
// cloudTask reads it, rxTask applies it before upload, history and alerts.
// Missing calibration = node values unchanged. Raw voltages are uploaded as they are.
#include <utility>
#include "gateway.h"

static constexpr int PH_MAX_POINTS = 6;

// The node's default curves (same constants as firmware/sensor-node/src/main.cpp)
static constexpr float DEF_PH4 = 4.01f, DEF_V4 = 2.815f;
static constexpr float DEF_PH7 = 6.86f, DEF_V7 = 2.256f;
static constexpr float DEF_PH9 = 9.18f, DEF_V9 = 1.862f;
static constexpr float DEF_TURB_CLEAR_V = 4.2f;   // standard curve gives 0 NTU from here up

struct Calib {
  int   phN = 0;                 // pH points, sorted by voltage
  float phV[PH_MAX_POINTS], phVal[PH_MAX_POINTS];
  float tdsK = 1;                // 1 = not calibrated
  bool  hasClearV = false;
  float clearV = DEF_TURB_CLEAR_V;
};
static Calib calib;              // written by cloudTask, read by rxTask: copied under calibMux
static portMUX_TYPE calibMux = portMUX_INITIALIZER_UNLOCKED;

static float defaultPH(float v) {
  if (v >= DEF_V7) return DEF_PH7 + (DEF_PH7 - DEF_PH4) / (DEF_V7 - DEF_V4) * (v - DEF_V7);   // acid side
  return DEF_PH7 + (DEF_PH9 - DEF_PH7) / (DEF_V9 - DEF_V7) * (v - DEF_V7);                    // alkaline side
}

// 1 point: default slope shifted through it. 2+ points: lines between neighbours, ends extended.
static float calibratedPH(const Calib &c, float v) {
  if (c.phN == 1) return defaultPH(v) + (c.phVal[0] - defaultPH(c.phV[0]));
  int i = 0;
  while (i < c.phN - 2 && v > c.phV[i + 1]) i++;
  return c.phVal[i] + (c.phVal[i + 1] - c.phVal[i]) / (c.phV[i + 1] - c.phV[i]) * (v - c.phV[i]);
}

static float standardNTU(float v) {
  if (v < 2.5f) return 3000.0f;
  if (v >= DEF_TURB_CLEAR_V) return 0.0f;
  return -1120.4f * v * v + 5742.3f * v - 4352.9f;
}

static void addPoint(Calib &c, JsonVariantConst p) {
  float v = p["v"] | NAN, ph = p["ph"] | NAN;
  if (!isfinite(v) || !isfinite(ph) || v <= 0 || ph < 0 || ph > 14 || c.phN >= PH_MAX_POINTS) return;
  for (int k = 0; k < c.phN; k++) if (fabsf(c.phV[k] - v) < 0.001f) return;   // same voltage twice: no slope
  c.phV[c.phN] = v;
  c.phVal[c.phN] = ph;
  c.phN++;
}

// A failed read keeps the last good copy.
void pollCalibration() {
  String body;
  if (firebaseSend("GET", "settings/calibration", "", &body) != 200) return;
  JsonDocument doc;
  if (deserializeJson(doc, body)) return;   // "null" -> empty doc -> defaults

  Calib c;
  JsonVariantConst pts = doc["ph"]["points"];   // array, or object if Firebase stored it with gaps
  if (pts.is<JsonArrayConst>())       for (JsonVariantConst p : pts.as<JsonArrayConst>()) addPoint(c, p);
  else if (pts.is<JsonObjectConst>()) for (JsonPairConst kv : pts.as<JsonObjectConst>()) addPoint(c, kv.value());
  for (int a = 0; a < c.phN; a++)
    for (int b = a + 1; b < c.phN; b++)
      if (c.phV[b] < c.phV[a]) { std::swap(c.phV[a], c.phV[b]); std::swap(c.phVal[a], c.phVal[b]); }

  float k = doc["tds"]["k"] | 1.0f;
  c.tdsK = (isfinite(k) && k > 0.05f && k < 20) ? k : 1;
  float cv = doc["turbidity"]["clear_v"] | NAN;
  if (isfinite(cv) && cv > 0.5f && cv < 5.5f) { c.hasClearV = true; c.clearV = cv; }

  taskENTER_CRITICAL(&calibMux);
  bool changed = c.phN != calib.phN || c.tdsK != calib.tdsK || c.hasClearV != calib.hasClearV || c.clearV != calib.clearV;
  for (int a = 0; !changed && a < c.phN; a++) changed = c.phV[a] != calib.phV[a] || c.phVal[a] != calib.phVal[a];
  calib = c;
  taskEXIT_CRITICAL(&calibMux);
  if (changed) logLine("CALIB", "pH %d point(s), TDS k %.3f, turbidity clear %s%.3f V",
                       c.phN, c.tdsK, c.hasClearV ? "" : "(default) ", c.clearV);
}

void applyCalibration(NodeReading &r) {
  Calib c;
  taskENTER_CRITICAL(&calibMux);
  c = calib;
  taskEXIT_CRITICAL(&calibMux);

  if (!(r.flags & FLAG_PH_FAIL) && c.phN > 0) r.ph = calibratedPH(c, r.phVolt);
  if (!(r.flags & FLAG_TDS_FAIL)) r.tdsPpm = max(0.0f, r.tdsPpm * c.tdsK);
  if (!(r.flags & FLAG_TURB_FAIL) && c.hasClearV)
    r.turbidityNtu = max(0.0f, standardNTU(r.turbVolt - (c.clearV - DEF_TURB_CLEAR_V)));
}
