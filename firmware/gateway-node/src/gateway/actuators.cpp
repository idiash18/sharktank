// Pumps (relays), emergency stop and feeder servo. Only controlTask touches them.
//  Dashboard switch -> control/{drain|refill} = {on, by, ts}
//  Dashboard e-stop -> control/estop = {on, by, ts}
//  Gateway reports  -> devices/{drain|refill|feeder} = {on, note?, ts}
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

static void applyControl(const ActuatorCmd &c) {
  lastControlOk = millis();

  if (c.estop != estopOn) {
    estopOn = c.estop;
    if (estopOn) {
      logLine("E-STOP", "ON (by %s) - all pumps off", c.by);
      for (Pump &p : pumps) forceOff(p, "Stopped by emergency stop");
    } else {
      logLine("E-STOP", "released - pumps stay off until switched on again");
      for (Pump &p : pumps) reportPump(p);   // clears the "emergency stop" note
    }
  }
  if (estopOn) return;   // every switch is ignored during an e-stop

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
      if (c.kind == ActuatorCmd::CONTROL) applyControl(c);
      else                                feed(c.portions, c.by);
    }
    checkPumpSafety();
    if (resyncDevices.exchange(false)) {   // E4: the dashboard may show a state from before the outage
      for (const Pump &p : pumps) reportPump(p);
      reportFeeder(false);                 // feed() runs in this task, so the feeder is idle here
    }
  }
}
