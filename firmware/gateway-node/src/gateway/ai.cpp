// E7: on-device AI. The logistic-regression model trained in AI/ (scikit-learn) runs here
// on the ESP32, on every sensor-node reading - no PC or cloud involved.
// include/model.h holds the trained numbers (AI/export_model.py writes it).
//
//   reading -> missing sensor = training median -> [x, |x - median|] -> scale -> sigmoid
//   last AI_WINDOW results -> share that look abnormal -> anomaly on/off
//   -> ai/status for the dashboard + an alert when it turns on / off
#include <math.h>
#include "gateway.h"
#include "model.h"

static_assert(MODEL_FEATURES == 4, "aiCheck() passes ph, water_temp, turbidity, tds");
static_assert(sizeof(MODEL_COEF) / sizeof(float) == 2 * MODEL_FEATURES, "model.h: expected [x, |x - median|] features");

static const char *const NAMES[MODEL_FEATURES] = {"pH", "temperature", "turbidity", "TDS"};

// p(abnormal) for one reading (NAN = sensor missing). contrib[i] = how much sensor i
// pushed the result toward "abnormal" (its share of the logit).
static float predict(const float *x, float *contrib = nullptr) {
  float logit = MODEL_INTERCEPT;
  for (int i = 0; i < MODEL_FEATURES; i++) {
    float v = isnan(x[i]) ? MODEL_IMPUTE[i] : x[i];
    int d = i + MODEL_FEATURES;
    float c = MODEL_COEF[i] * (v - MODEL_MEAN[i]) / MODEL_SCALE[i] +
              MODEL_COEF[d] * (fabsf(v - MODEL_CENTER[i]) - MODEL_MEAN[d]) / MODEL_SCALE[d];
    logit += c;
    if (contrib) contrib[i] = c;
  }
  return 1.0f / (1.0f + expf(-logit));
}

// Boot: the model must give scikit-learn's answers for the test readings in model.h
void aiBegin() {
  int n = sizeof(MODEL_TESTS) / sizeof(MODEL_TESTS[0]), pass = 0;
  for (const ModelTest &t : MODEL_TESTS)
    if (fabsf(predict(t.x) - t.expected) < 0.001f) pass++;

  const int RUNS = 1000;
  volatile float sink = 0;
  uint32_t t0 = micros();
  for (int i = 0; i < RUNS; i++) sink += predict(MODEL_TESTS[i % n].x);
  float us = (micros() - t0) / (float)RUNS;
  logLine("AI", "on-device model: self-test %d/%d passed, %.1f us per prediction", pass, n, us);
}

// rxTask: one reading (NAN = sensor not working)
static uint8_t  recent[AI_WINDOW];   // 1 = that reading looked abnormal
static int      filled = 0, head = 0, abnormalCount = 0;
static Watch    aiWatch;
static uint32_t lastStatus = 0;

void aiCheck(float ph, float temp, float turb, float tds) {
  float x[MODEL_FEATURES] = {ph, temp, turb, tds}, contrib[MODEL_FEATURES];
  float p = predict(x, contrib);

  uint8_t bad = p >= 0.5f;
  if (filled == AI_WINDOW) abnormalCount -= recent[head];
  else filled++;
  recent[head] = bad;
  abnormalCount += bad;
  head = (head + 1) % AI_WINDOW;
  float share = (float)abnormalCount / filled;

  bool alarm = filled >= AI_MIN_READINGS && share >= AI_ALARM_SHARE;
  int e = updateWatch(aiWatch, alarm, 1);   // the window already smooths it

  // The two sensors pushing hardest toward "abnormal" in this reading
  int a = -1, b = -1;
  for (int i = 0; i < MODEL_FEATURES; i++) {
    if (contrib[i] <= 0) continue;
    if (a < 0 || contrib[i] > contrib[a]) { b = a; a = i; }
    else if (b < 0 || contrib[i] > contrib[b]) b = i;
  }
  String why = a < 0 ? "" : String(" (mostly ") + NAMES[a] + (b < 0 ? "" : String(" and ") + NAMES[b]) + ")";
  int pct = lroundf(share * 100);

  if (e > 0) raiseAlert("ai", "warn", "AI found unusual readings" + why,
                        {{"Unusual", String(pct) + "% of the last " + filled + " readings"},
                         {"Model", "logistic regression on the gateway (ESP32)"}});
  if (e < 0) raiseAlert("ai", "info", "AI: readings look normal again");

  if (e == 0 && millis() - lastStatus < AI_STATUS_MS) return;
  lastStatus = millis();
  String summary = aiWatch.active
      ? "On-device AI: " + String(pct) + "% of the last " + filled + " readings look unusual" + why + "."
      : "On-device AI found no unusual pattern in the last " + String(filled) + " readings.";
  logLine("AI", "p(abnormal) %.3f, unusual %d/%d -> %s", p, abnormalCount, filled, aiWatch.active ? "ANOMALY" : "normal");

  JsonDocument doc;
  doc["anomaly"] = aiWatch.active;
  doc["summary"] = summary;
  doc["abnormal_share"] = roundf(share * 1000) / 1000;
  doc["prob"] = roundf(p * 1000) / 1000;
  doc["window"] = filled;
  doc["model"] = "logreg";
  doc["on_device"] = "gateway";
  doc["updated"][".sv"] = "timestamp";
  String body;
  serializeJson(doc, body);
  queueRequest("PUT", "ai/status", body);
}
