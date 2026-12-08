// settings/calibration from the dashboard (Water quality -> Calibrate):
//   ph:        {points: [{v, ph}, ...]}   module voltage (ph_v) in a buffer of known pH
//   tds:       {k}                        tds = uncalibrated tds * k
//   turbidity: {points: [{v, ntu}, ...]}  module voltage (turb_v) in water of known NTU
//              (old format {clear_v} still works: it is the point {v: clear_v, ntu: 0})
//   temperature: {points: [{raw, c}, ...]} gateway DS18B20 raw reading (temp_raw) at a known temperature
// cloudTask reads it, rxTask applies it before upload, history and alerts.
// Missing calibration = node values unchanged. Raw voltages are uploaded as they are.
#include <utility>
#include "gateway.h"

static constexpr int CAL_MAX_POINTS = 6;   // same as MAX_POINTS in the dashboard's SensorCalibrateDialog

// The node's default curves (same constants as firmware/sensor-node/src/main.cpp)
static constexpr float DEF_PH4 = 4.01f, DEF_V4 = 2.815f;
static constexpr float DEF_PH7 = 6.86f, DEF_V7 = 2.256f;
static constexpr float DEF_PH9 = 9.18f, DEF_V9 = 1.862f;
static constexpr float DEF_TURB_CLEAR_V = 4.2f;   // standard curve gives 0 NTU from here up
static constexpr float TURB_MAX_V = 2.5f;         // ... and its maximum (3000 NTU) from here down

// Calibration points (v = voltage, y = value), sorted by voltage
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
  CalPoints temp;   // v = raw °C, y = true °C
};
static Calib calib;              // written by cloudTask, read by rxTask: copied under calibMux
static portMUX_TYPE calibMux = portMUX_INITIALIZER_UNLOCKED;

static float defaultPH(float v) {
  if (v >= DEF_V7) return DEF_PH7 + (DEF_PH7 - DEF_PH4) / (DEF_V7 - DEF_V4) * (v - DEF_V7);   // acid side
  return DEF_PH7 + (DEF_PH9 - DEF_PH7) / (DEF_V9 - DEF_V7) * (v - DEF_V7);                    // alkaline side
}

// 1 point: default slope shifted through it. 2+ points: lines between neighbours, ends extended.
static float calibratedPH(const CalPoints &p, float v) {
  if (p.n == 1) return defaultPH(v) + (p.y[0] - defaultPH(p.v[0]));
  return p.interpolate(v);
}

static float standardNTU(float v) {
  if (v < TURB_MAX_V) return 3000.0f;
  if (v >= DEF_TURB_CLEAR_V) return 0.0f;
  return -1120.4f * v * v + 5742.3f * v - 4352.9f;
}

// The voltage at which the standard curve gives `ntu` (inverse of standardNTU)
static float standardVoltFor(float ntu) {
  if (ntu <= 0) return DEF_TURB_CLEAR_V;
  if (ntu >= 3000) return TURB_MAX_V;
  // -1120.4 v^2 + 5742.3 v - (4352.9 + ntu) = 0; the larger root is on the curve's falling side
  float a = -1120.4f, b = 5742.3f, c = -4352.9f - ntu;
  float d = b * b - 4 * a * c;
  if (d < 0) return TURB_MAX_V;
  return constrain((-b - sqrtf(d)) / (2 * a), TURB_MAX_V, DEF_TURB_CLEAR_V);
}

// 1 point: the standard curve's shape, shifted along the voltage axis so that v gives ntu
// (for {clear_v, 0} this is the same as the old clear_v calibration).
// 2+ points: lines between neighbours, ends extended. Never below 0.
static float calibratedNTU(const CalPoints &p, float v) {
  float ntu = p.n == 1 ? standardNTU(v - (p.v[0] - standardVoltFor(p.y[0]))) : p.interpolate(v);
  return max(0.0f, ntu);
}

// Points stored as an array, or as an object if Firebase kept them with gaps
template <typename F>
static void forEachPoint(JsonVariantConst pts, F f) {
  if (pts.is<JsonArrayConst>())       for (JsonVariantConst p : pts.as<JsonArrayConst>()) f(p);
  else if (pts.is<JsonObjectConst>()) for (JsonPairConst kv : pts.as<JsonObjectConst>()) f(kv.value());
}

// A failed read keeps the last good copy.
void pollCalibration() {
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

  forEachPoint(doc["temperature"]["points"], [&](JsonVariantConst p) { c.temp.add(p["raw"] | NAN, p["c"] | NAN, 0, 50); });
  c.temp.sort();

  taskENTER_CRITICAL(&calibMux);
  bool changed = c.ph != calib.ph || c.tdsK != calib.tdsK || c.turb != calib.turb || c.temp != calib.temp;
  calib = c;
  taskEXIT_CRITICAL(&calibMux);
  if (changed) logLine("CALIB", "pH %d point(s), TDS k %.3f, turbidity %d point(s), temp %d point(s)",
                       c.ph.n, c.tdsK, c.turb.n, c.temp.n);
}

// No points: raw unchanged. 1 point: offset. 2+ points: lines between neighbours, ends extended.
float calibratedTemp(float raw) {
  CalPoints p;
  taskENTER_CRITICAL(&calibMux);
  p = calib.temp;
  taskEXIT_CRITICAL(&calibMux);
  if (p.n == 0) return raw;
  if (p.n == 1) return raw + (p.y[0] - p.v[0]);
  return p.interpolate(raw);
}

void applyCalibration(NodeReading &r) {
  Calib c;
  taskENTER_CRITICAL(&calibMux);
  c = calib;
  taskEXIT_CRITICAL(&calibMux);

  if (!(r.flags & FLAG_PH_FAIL) && c.ph.n > 0) r.ph = calibratedPH(c.ph, r.phVolt);
  if (!(r.flags & FLAG_TDS_FAIL)) r.tdsPpm = max(0.0f, r.tdsPpm * c.tdsK);
  if (!(r.flags & FLAG_TURB_FAIL) && c.turb.n > 0) r.turbidityNtu = calibratedNTU(c.turb, r.turbVolt);
}
