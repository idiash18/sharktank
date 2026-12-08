// Pumps (relays), emergency stop and feeder servo. Only controlTask touches them.
//  Dashboard switch -> control/{drain|refill} = {on, by, ts}
//  Dashboard e-stop -> control/estop = {on, by, ts}
//  Gateway reports  -> devices/{drain|refill|feeder} = {on, note?, ts}
//  Change water now -> commands/ -> water change below -> water_change = {running, step, last_at, last_pct}
#include <ESP32Servo.h>
#include "gateway.h"

std::atomic<bool> resyncDevices{false};

// ---------- Pumps ----------
struct Pump {
  const char *id, *name;
  int      pin;
  bool     on;
  uint32_t onSince;
  bool     clearPending;   // turned off by the gateway: keep control/{id} off until the dashboard shows it
};
static Pump pumps[NUM_PUMPS] = {
  {"drain",  "Drain pump",  PIN_DRAIN,  false, 0, false},
  {"refill", "Refill pump", PIN_REFILL, false, 0, false},
};
static bool     estopOn = false;
static bool     aiMode = false;      // control/ai.on: the AI drives the drain / refill pumps
std::atomic<bool> aiAuto{false};     // copy of aiMode for the AI's status text
static uint32_t lastControlOk = 0;   // last control/ snapshot from Firebase

const char *pumpId(int i) { return pumps[i].id; }

static void writeRelay(int pin, bool on) { digitalWrite(pin, (on != RELAY_ACTIVE_LOW) ? HIGH : LOW); }

static void reportPump(const Pump &p, const char *note = nullptr) {
  JsonDocument doc;
  doc["on"] = p.on;
  if (note) doc["note"] = note;
  cloudWrite("PUT", String("devices/") + p.id, doc, true);
}

// control/{id}.on = false: the dashboard switch goes off, so the pump won't restart by itself
static void queueClearControl(const Pump &p) {
  JsonDocument doc;
  doc["on"] = false;
  doc["by"] = "gateway";
  cloudWrite("PUT", String("control/") + p.id, doc, true);
}

static void setPump(Pump &p, bool on, const char *note = nullptr) {
  if (p.on == on) return;
  p.on = on;
  p.onSince = millis();
  writeRelay(p.pin, on);
  logLine("PUMP", "%s %s%s%s", p.name, on ? "ON" : "OFF", note ? " - " : "", note ? note : "");
  reportPump(p, note);
}

// Off because of a safety rule, not because the dashboard asked
static void forceOff(Pump &p, const char *note) {
  setPump(p, false, note);
  p.clearPending = true;
  queueClearControl(p);
}

// ---------- Water change ----------
// Drain WC_DRAIN_PCT points (not below WC_MIN_PCT), then refill to the level it started at.
// Dashboard pump switches are ignored meanwhile. Stops on e-stop, Firebase failsafe, a lost
// level reading or a step taking longer than WC_STEP_MAX_MS (leak / dry pump).
enum WcStep : uint8_t { WC_IDLE, WC_DRAIN, WC_REFILL };
static Pump &drainPump = pumps[0], &refillPump = pumps[1];
static struct {
  WcStep   step = WC_IDLE;
  int      startPct = 0, lowestPct = 0, drainToPct = 0;
  bool     byAi = false;
  uint32_t stepSince = 0, metSince = 0, levelSeen = 0;
} wc;

// Copy for the AI (rxTask), under wcMux
static portMUX_TYPE wcMux = portMUX_INITIALIZER_UNLOCKED;
static WaterChangeState wcShared = {};

WaterChangeState waterChangeState() {
  taskENTER_CRITICAL(&wcMux);
  WaterChangeState s = wcShared;
  taskEXIT_CRITICAL(&wcMux);
  return s;
}

static void shareState() {
  taskENTER_CRITICAL(&wcMux);
  wcShared.running = wc.step != WC_IDLE;
  wcShared.refilling = wc.step == WC_REFILL;
  taskEXIT_CRITICAL(&wcMux);
}

static void reportWaterChange(bool finished) {
  shareState();
  JsonDocument doc;
  doc["running"] = wc.step != WC_IDLE;
  if (wc.step == WC_IDLE) doc["step"] = nullptr;   // PATCH null = remove
  else                    doc["step"] = wc.step == WC_DRAIN ? "drain" : "refill";
  if (finished) {
    doc["last_at"][".sv"] = "timestamp";
    doc["last_pct"] = wc.startPct - wc.lowestPct;   // % of the tank replaced
  }
  cloudWrite("PATCH", "water_change", doc, true);
}

static void notStarted(const String &why) {
  logLine("WATER", "change not started - %s", why.c_str());
  taskENTER_CRITICAL(&wcMux);
  wcShared.refusedMs = millis() | 1;
  strlcpy(wcShared.refusal, why.c_str(), sizeof(wcShared.refusal));
  taskEXIT_CRITICAL(&wcMux);
  raiseAlert("water_change", "warn", "Water change not started: " + why);
}

static void startWaterChange(const char *by) {
  if (wc.step != WC_IDLE) { logLine("WATER", "change already running (by %s ignored)", by); return; }
  if (estopOn) { notStarted("emergency stop is on"); return; }
  int pct = waterLevelPct();
  if (pct < 0) { notStarted("water level unknown (calibrate it in the Tanks card)"); return; }
  int drainTo = std::max(pct - WC_DRAIN_PCT, WC_MIN_PCT);
  if (pct - drainTo < 5) { notStarted("water is only at " + String(pct) + "%, too low to drain"); return; }

  wc.step = WC_DRAIN;
  wc.startPct = wc.lowestPct = pct;
  wc.drainToPct = drainTo;
  wc.byAi = !strcmp(by, "AI");
  wc.stepSince = wc.levelSeen = millis();
  wc.metSince = 0;
  setPump(refillPump, false);
  setPump(drainPump, true, "Water change: draining");
  logLine("WATER", "change started by %s at %d%% - drain to %d%%, refill to %d%%", by, pct, drainTo, pct);
  taskENTER_CRITICAL(&wcMux);
  wcShared.startedMs = millis() | 1;
  taskEXIT_CRITICAL(&wcMux);
  raiseAlert("water_change", "info", String("Water change started (by ") + by + ")",
             {{"Water level", levelBar(pct)}, {"Plan", "Drain to " + String(drainTo) + "%, refill to " + pct + "%"}});
  reportWaterChange(false);
}

static void stopWaterChange(const char *problem) {   // nullptr = finished normally
  for (Pump *p : {&drainPump, &refillPump})
    if (p->on) forceOff(*p, problem ? "Water change stopped" : "Water change done");
  wc.step = WC_IDLE;
  shareState();
  taskENTER_CRITICAL(&wcMux);
  wcShared.finishedMs = millis() | 1;
  taskEXIT_CRITICAL(&wcMux);
  int replaced = wc.startPct - wc.lowestPct;
  if (problem) {
    logLine("WATER", "change stopped - %s", problem);
    raiseAlert("water_change", "warn", String("Water change stopped: ") + problem,
               {{"Replaced", String(replaced) + "%"}});
  } else {
    logLine("WATER", "change done - %d%% replaced", replaced);
    raiseAlert("water_change", "info", "Water change done: " + String(replaced) + "% replaced",
               {{"Water level", levelBar(waterLevelPct())}});
  }
  reportWaterChange(!problem);
}

static void beginRefill(int pct) {
  setPump(drainPump, false, "Water change: drained");
  setPump(refillPump, true, "Water change: refilling");
  wc.step = WC_REFILL;
  wc.stepSince = millis();
  wc.metSince = 0;
  logLine("WATER", "drained to %d%% - refilling to %d%%", pct, wc.startPct);
  reportWaterChange(false);
}

// controlTask, every loop while running
static void runWaterChange() {
  if (wc.step == WC_IDLE) return;
  uint32_t now = millis();
  int pct = waterLevelPct();
  if (pct >= 0) {
    wc.levelSeen = now;
    wc.lowestPct = std::min(wc.lowestPct, pct);
  } else if (now - wc.levelSeen > WC_NO_LEVEL_MS) {
    stopWaterChange("lost the water level reading");
    return;
  }
  if (now - wc.stepSince > WC_STEP_MAX_MS) {
    stopWaterChange(wc.step == WC_DRAIN ? "draining took too long (check the drain pump)"
                                        : "refilling took too long (check the refill pump / water supply)");
    return;
  }

  bool met = pct >= 0 && (wc.step == WC_DRAIN ? pct <= wc.drainToPct : pct >= wc.startPct - WC_REFILL_TOL);
  if (!met) { wc.metSince = 0; return; }
  if (wc.metSince == 0) { wc.metSince = now; return; }
  if (now - wc.metSince < WC_CONFIRM_MS) return;

  if (wc.step == WC_DRAIN) beginRefill(pct);
  else                     stopWaterChange(nullptr);
}

// ---------- AI mode (control/ai) ----------
// On: abnormal -> water change (again after AI_SETTLE_MS if still abnormal); back to normal
// while draining -> refill now. Off: any water change stops, pumps off, switches are manual.
static void runAiMode() {
  if (!aiMode || estopOn) return;
  static uint32_t lastTry = 0;
  bool bad = aiSaysAbnormal();
  uint32_t now = millis();
  if (wc.step == WC_IDLE) {
    if (!bad) return;
    WaterChangeState s = waterChangeState();
    if (s.finishedMs && now - s.finishedMs < AI_SETTLE_MS) return;   // let fresh readings come in
    if (lastTry && now - lastTry < AI_RETRY_MS) return;
    lastTry = now;
    startWaterChange("AI");
  } else if (wc.step == WC_DRAIN && wc.byAi && !bad) {
    logLine("AI", "readings normal again - stop draining, refill");
    beginRefill(waterLevelPct());
  }
}

static void setAiMode(bool on, const char *by) {
  if (on == aiMode) return;
  aiMode = on;
  aiAuto = on;
  logLine("AI", "AI mode %s (by %s)", on ? "ON - the AI drives the pumps" : "OFF - pumps are manual", by);
  if (wc.step != WC_IDLE) stopWaterChange(on ? "AI mode switched on" : "AI mode switched off");
  for (Pump &p : pumps)
    if (p.on) forceOff(p, on ? "AI mode on: the AI drives the pumps" : "AI mode off");
}

static void applyControl(const ActuatorCmd &c) {
  lastControlOk = millis();

  if (c.estop != estopOn) {
    estopOn = c.estop;
    if (estopOn) {
      logLine("E-STOP", "ON (by %s) - all pumps off", c.by);
      if (wc.step != WC_IDLE) stopWaterChange("emergency stop");
      for (Pump &p : pumps) forceOff(p, "Stopped by emergency stop");
    } else {
      logLine("E-STOP", "released - pumps stay off until switched on again");
      for (Pump &p : pumps) reportPump(p);   // clears the "emergency stop" note
    }
  }
  setAiMode(c.aiMode, "dashboard");
  if (estopOn) return;   // every switch is ignored during an e-stop
  if (wc.step != WC_IDLE || aiMode) return;   // the water change / the AI drives the pumps

  for (int i = 0; i < NUM_PUMPS; i++) {
    Pump &p = pumps[i];
    if (p.clearPending) {
      if (!c.want[i]) p.clearPending = false;   // the dashboard switch is off now
      else queueClearControl(p);                // write lost / not done yet: again
      continue;
    }
    setPump(p, c.want[i]);
  }
}

static void checkPumpSafety() {
  if (wc.step != WC_IDLE && millis() - lastControlOk > FAILSAFE_MS) stopWaterChange("lost contact with Firebase");
  for (Pump &p : pumps) {
    if (!p.on) continue;
    if (millis() - p.onSince > PUMP_MAX_RUN_MS) {
      logLine("SAFETY", "%s ran %lu min - off", p.name, (unsigned long)(PUMP_MAX_RUN_MS / 60000));
      forceOff(p, "Stopped: max run time reached");
    } else if (millis() - lastControlOk > FAILSAFE_MS) {
      logLine("SAFETY", "no contact with Firebase for %lu s - %s off", (unsigned long)(FAILSAFE_MS / 1000), p.name);
      setPump(p, false);
      p.clearPending = true;   // switch the dashboard off once back online
    }
  }
}

// ---------- Feeder (SG90 360° servo: write() sets the speed, 90 = stop) ----------
// One portion = turn one way, pause, turn back, then detach() so it stops.
static Servo feederServo;

static void feederStop() {
  if (feederServo.attached()) feederServo.detach();
  pinMode(PIN_FEEDER, OUTPUT);
  digitalWrite(PIN_FEEDER, LOW);
}

static void feederSpin(int speed, int ms) {
  feederServo.attach(PIN_FEEDER);
  feederServo.write(speed);
  vTaskDelay(pdMS_TO_TICKS(ms));
  feederStop();
}

static void reportFeeder(bool on, const char *note = nullptr) {
  JsonDocument doc;
  doc["on"] = on;
  if (note) doc["note"] = note;
  cloudWrite("PUT", "devices/feeder", doc, true);
}

static void feed(int portions, const char *by) {
  if (estopOn) {
    logLine("FEEDER", "skipped - emergency stop is on");
    reportFeeder(false, "Not fed: emergency stop is on");
    return;
  }
  logLine("FEEDER", "%d portion(s) (by %s)", portions, by);
  reportFeeder(true);
  for (int i = 0; i < portions; i++) {
    feederSpin(FEEDER_SPEED, FEEDER_TIME_MS);
    vTaskDelay(pdMS_TO_TICKS(FEEDER_TURN_PAUSE_MS));
    feederSpin(FEEDER_BACK_SPEED, FEEDER_BACK_MS);
    if (i < portions - 1) vTaskDelay(pdMS_TO_TICKS(FEEDER_PAUSE_MS));
  }
  reportFeeder(false);

  JsonDocument log;
  log["portions"] = portions;
  log["by"] = by;
  cloudWrite("POST", "feed_log", log);
}

// ---------- Boot ----------
void actuatorsSetup() {
  for (Pump &p : pumps) {
    writeRelay(p.pin, false);   // OFF level before enabling the output: no kick at boot
    pinMode(p.pin, OUTPUT);
    writeRelay(p.pin, false);
  }
  feederStop();
}

// Pumps always start OFF after a reboot: switch the dashboard off too, so a pump that was
// on before the reboot doesn't start again by itself.
void actuatorsAfterBoot() {
  for (Pump &p : pumps) {
    p.clearPending = true;
    queueClearControl(p);
    reportPump(p);
  }
  reportFeeder(false);
}

// ---------- controlTask (priority 4) ----------
// Sleeps on actuatorQueue; wakes for a command or every SAFETY_CHECK_MS for the pump
// timers, so safety never waits for the network.
void controlTask(void *) {
  lastControlOk = millis();
  for (;;) {
    ActuatorCmd c;
    if (xQueueReceive(actuatorQueue, &c, pdMS_TO_TICKS(SAFETY_CHECK_MS)) == pdTRUE) {
      if (c.kind == ActuatorCmd::CONTROL)      applyControl(c);
      else if (c.kind == ActuatorCmd::FEED)    feed(c.portions, c.by);
      else                                     startWaterChange(c.by);
    }
    runAiMode();
    runWaterChange();
    checkPumpSafety();
    if (resyncDevices.exchange(false)) {   // E4: the dashboard may show a state from before the outage
      for (const Pump &p : pumps) reportPump(p);
      reportFeeder(false);                 // feed() runs in this task, so the feeder is idle here
    }
  }
}
