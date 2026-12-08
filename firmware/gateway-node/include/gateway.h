#pragma once
// What the gateway modules share. One section per file in src/gateway/.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <atomic>
#include <initializer_list>
#include <vector>
#include "config.h"
#include "message.h"

// ---------- main.cpp: RTOS objects, log, time ----------
extern QueueHandle_t     rxQueue;        // NodeReading  : ESP-NOW callback -> rxTask
extern QueueHandle_t     cloudQueue;     // CloudJob*    : any task -> cloudTask
extern QueueHandle_t     urgentQueue;    // CloudJob*    : pump/feeder state, sent before cloudQueue
extern QueueHandle_t     actuatorQueue;  // ActuatorCmd  : cloudTask -> controlTask
extern SemaphoreHandle_t tempMutex;      // water temperature: sensorTask writes, rxTask reads

extern std::atomic<uint32_t> jobsDropped;      // cloud queue full
extern std::atomic<uint32_t> readingsDropped;  // rxQueue full
extern std::atomic<uint32_t> jobsOffline;      // skipped while the cloud was down

// " TAG      : message" on one line
void logLine(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

uint64_t nowMs();       // Unix time in ms (valid once clockSynced())
bool     clockSynced(); // NTP has set the clock

// ---------- cloud.cpp: Firebase REST + job queue (E4, E5) ----------
constexpr int CLOUD_OFFLINE = -100;   // firebaseSend(): not tried, the cloud is down

struct AlertField { const char *name; String value; };   // extra Discord fields

// One sensor-node reading for readings/{node}. Fixed size: stored as-is in flash (E4).
// Changing it makes old /e4buf.bin files unreadable.
struct StoredReading {
  uint64_t tsMs;        // Unix ms when measured, 0 = clock not set yet
  uint32_t bootId;      // tsMs can be worked out later only in the same boot
  uint32_t capturedMs;  // millis() when measured
  char     node[8];
  uint32_t seq, rx, lost;
  float    ph, temp, turb, tds, phV, turbV, tdsV;
  uint8_t  ok;          // bit 0 temp, 1 pH, 2 turbidity, 3 TDS, 4 tempRaw valid
  bool     hasStats;    // rx/lost are valid
  float    tempRaw;     // DS18B20 before calibration; uses old padding, so the size is unchanged
};
static_assert(sizeof(StoredReading) == 72, "StoredReading size changed: old /e4buf.bin would be misread");

// Created with `new` by the sender; cloudTask deletes it after running it.
struct CloudJob {
  enum Kind : uint8_t { HTTP, ALERT, READING } kind;
  String method, path, body;        // HTTP
  String type, level, title;        // ALERT
  std::vector<AlertField> fields;   // ALERT
  StoredReading rec;                // READING
};

extern std::atomic<bool> cloudUp;

String httpText(int code);
int    httpsPost(const String &url, const String &body, String *response = nullptr);
int    firebaseSend(const char *method, const String &path, const String &json, String *response = nullptr);
void   enqueueJob(CloudJob *j, bool urgent = false);
void   queueRequest(const char *method, const String &path, const String &body, bool urgent = false);
void   cloudWrite(const char *method, const String &path, JsonDocument &doc, bool urgent = false);  // adds server ts
void   cloudTask(void *);
void   requestWaterChange(const char *by);   // queue a water change for controlTask

// ---------- buffer.cpp: store-and-forward (E4) ----------
extern uint32_t bootId;
extern std::atomic<uint32_t> bufPendingStat;   // readings waiting in flash
extern std::atomic<uint32_t> bufDropped;       // lost because the buffer was full

void     bufferBegin();
uint32_t bufferPending();
void     bufferFlush();
void     uploadReading(StoredReading &rec);
void     readingToJson(const StoredReading &s, JsonObject o);

// ---------- alerts.cpp: Firebase alerts/ + Discord ----------
// Debounced on/off condition
struct Watch {
  bool    active = false;
  uint8_t streak = 0;
};
int    updateWatch(Watch &w, bool bad, uint8_t need);   // +1 turned on, -1 turned off, 0 no change
void   raiseAlert(const char *type, const char *level, const String &title,
                  std::initializer_list<AlertField> fields = {});
void   sendAlert(const CloudJob &j);   // cloudTask only
void   checkRange(const Range &r, Watch &w, bool ok, float v);
void   checkFault(const char *name, Watch &w, bool ok);
String levelBar(int pct);

// ---------- sensors.cpp: DS18B20, HC-SR04 (E2), heartbeat ----------
extern volatile uint32_t echoIsrCount;
struct LevelCal { long emptyMm, fullMm; };   // sensor distance (mm) at empty / full
bool setLevelCalibration(const LevelCal &aquarium, const LevelCal &food);   // true = changed
void sensorsSetup();
bool getWaterTemp(float &t);
int  waterLevelPct();   // aquarium % full, -1 = no echo / not calibrated
void sensorTask(void *);

// ---------- actuators.cpp: pumps, feeder ----------
constexpr int NUM_PUMPS = 2;

struct ActuatorCmd {
  enum Kind : uint8_t { CONTROL, FEED, WATER_CHANGE } kind;
  bool    estop;             // CONTROL: control/estop.on
  bool    aiMode;            // CONTROL: control/ai.on - the AI drives the pumps
  bool    want[NUM_PUMPS];   // CONTROL: control/{pump}.on, same order as pumpId()
  uint8_t portions;          // FEED
  char    by[24];            // who pressed it (FEED, WATER_CHANGE)
};

extern std::atomic<bool> resyncDevices;   // cloud is back: report the real pump/feeder state

void        actuatorsSetup();        // first thing at boot: relays off, feeder still
void        actuatorsAfterBoot();    // reset the dashboard switches to off
const char *pumpId(int i);

// Water change as seen from other tasks (the AI)
struct WaterChangeState {
  bool     running;
  bool     refilling;      // running: false = draining
  uint32_t startedMs;      // millis() of the last real start, 0 = never
  uint32_t refusedMs;      // millis() of the last "not started", 0 = never
  uint32_t finishedMs;     // millis() of the last end (done or stopped), 0 = never
  char     refusal[96];    // why it did not start
};
WaterChangeState waterChangeState();
void        controlTask(void *);

// ---------- node_rx.cpp: readings from sensor nodes ----------
bool nodeRxBegin();   // start ESP-NOW; false = failed
void rxTask(void *);

// ---------- calibration.cpp: pH / TDS / turbidity / temperature calibration from the dashboard ----------
void pollCalibration();                  // cloudTask: read settings/calibration
void applyCalibration(NodeReading &r);   // rxTask: calibrate one reading (faulty sensors left alone)
float calibratedTemp(float raw);         // rxTask: gateway DS18B20, raw -> calibrated °C

// ---------- ai.cpp: on-device AI (E7) ----------
void aiBegin();                                           // boot self-test against scikit-learn
void aiCheck(float ph, float temp, float turb, float tds); // rxTask: one reading, NAN = sensor missing
extern std::atomic<bool> aiAuto;   // control/ai.on (set by controlTask): the AI drives the pumps
bool aiSaysAbnormal();             // latest verdict is "abnormal" and fresh (controlTask)
