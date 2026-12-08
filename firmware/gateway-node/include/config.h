#pragma once
#include <stdint.h>

// Every pin and setting of the gateway. Passwords and URLs are in secrets.h (git-ignored).

// ---------- Pins (ESP32 DevKit V1) ----------
constexpr int  PIN_WATER_TEMP   = 4;    // DS18B20 DATA (4.7k pull-up to 3V3)
constexpr int  PIN_FOOD_TRIG    = 19;   // HC-SR04 over the food container
constexpr int  PIN_FOOD_ECHO    = 18;   //   ECHO through a 10k/20k divider (5 V -> 3.3 V)
constexpr int  PIN_WATER_TRIG   = 17;   // HC-SR04 over the aquarium (TX2)
constexpr int  PIN_WATER_ECHO   = 16;   //   ECHO through a 10k/20k divider (RX2)
constexpr int  PIN_DRAIN        = 32;   // relay IN1 -> drain pump
constexpr int  PIN_REFILL       = 33;   // relay IN2 -> refill pump
constexpr int  PIN_FEEDER       = 26;   // SG90 360° servo signal
constexpr bool RELAY_ACTIVE_LOW = false;  // BA053 relay board, jumper on HIGH: IN high = relay on

// ---------- Network ----------
constexpr uint8_t     ESPNOW_CHANNEL       = 1;         // only used when Wi-Fi is not connected
constexpr uint32_t    WIFI_CONNECT_MS      = 20000;     // how long boot waits for Wi-Fi
constexpr uint32_t    WIFI_RETRY_MS        = 15000;     // while offline, try to join again this often
constexpr long        TZ_OFFSET_S          = 7 * 3600;  // UTC+7: the feed schedule is local time
constexpr const char *DASHBOARD_URL        = "https://shark-tank-83aaf.web.app";
constexpr bool        DISCORD_PING_ON_CRIT = false;     // true = critical alerts also ping @here

// ---------- Timing (ms) ----------
constexpr uint32_t GATEWAY_STATUS_MS     = 10000;   // heartbeat (levels go sooner when they move; dashboard online window 30 s)
constexpr uint32_t NO_DATA_WARN_MS       = 15000;   // serial warning when the node is quiet
constexpr uint32_t NODE_OFFLINE_MS       = 30000;   // "sensor node offline" alert
constexpr uint32_t CONTROL_POLL_MS       = 1500;    // read control/ (pump switches, e-stop)
constexpr uint32_t COMMAND_POLL_MS       = 5000;    // read commands/ (feed button)
constexpr uint32_t FEED_SCHEDULE_POLL_MS = 20000;   // check settings/schedule/feed_times
constexpr uint64_t COMMAND_TTL_MS        = 60000;   // older commands are dropped (= dashboard config.ts)
constexpr uint32_t SAFETY_CHECK_MS       = 200;     // controlTask checks the pump timers this often
constexpr uint32_t PUMP_MAX_RUN_MS       = 5UL * 60 * 1000;  // a pump never runs longer in one go
// Water change ("Change water now" / AI mode): drain WC_DRAIN_PCT points (never below
// WC_MIN_PCT), then refill to the level it started at. Full tank: 100 -> 80 -> 100.
constexpr int      WC_DRAIN_PCT    = 20;                // drain this many % points
constexpr int      WC_MIN_PCT      = 5;                 // never drain below this %
constexpr int      WC_REFILL_TOL   = 2;                 // refill target = start % - this (sensor noise)
constexpr uint32_t WC_STEP_MAX_MS  = 3UL * 60 * 1000;   // drain or refill taking longer = stop (leak / dry pump)
constexpr uint32_t WC_CONFIRM_MS   = 2000;              // level must stay at the target this long
constexpr uint32_t WC_NO_LEVEL_MS  = 10000;             // no level reading this long = stop
constexpr uint32_t FAILSAFE_MS           = 30000;   // pumps off when Firebase is unreachable this long
constexpr uint32_t TEMP_STALE_MS         = 30000;   // an older water temperature is not used
constexpr uint32_t TOKEN_LIFETIME_MS     = 50UL * 60 * 1000;  // Firebase tokens last 60 min; renew at 50
constexpr uint32_t CLOUD_PROBE_MS        = 15000;   // E4: retry interval while the cloud is down
constexpr uint32_t STATS_PERIOD_MS       = 30000;   // RTOS / E4 stats on serial

// ---------- Feeder (tune with: pio run -e servo_test) ----------
constexpr int FEEDER_SPEED        = 110;   // 90 = stop; further from 90 = faster
constexpr int FEEDER_TIME_MS      = 400;   // turn one way
constexpr int FEEDER_BACK_SPEED   = 80;    // below 90 = the other way
constexpr int FEEDER_BACK_MS      = 400;   // turn back
constexpr int FEEDER_TURN_PAUSE_MS = 300;  // between turning and turning back
constexpr int FEEDER_PAUSE_MS     = 300;   // between portions
constexpr int FEEDER_MAX_PORTIONS = 5;

// ---------- Water / food level (HC-SR04 distance to the surface, mm) ----------
// Calibrated on the dashboard (Tanks card -> Calibrate) into settings/levels. These are
// only the defaults while settings/levels is missing. FULL = 0: not calibrated, so no %
// and no "low" alert, only mm above empty.
constexpr long FOOD_EMPTY_MM     = 150;
constexpr long FOOD_FULL_MM      = 0;
constexpr int  FOOD_LOW_PCT      = 20;    // = FOOD_LOW_PCT in dashboard config.ts
constexpr long AQUARIUM_EMPTY_MM = 300;
constexpr long AQUARIUM_FULL_MM  = 0;
constexpr int  AQUARIUM_LOW_PCT  = 60;    // = AQUARIUM_LOW_PCT in dashboard config.ts
constexpr uint32_t LEVELS_POLL_MS = 10000;   // read settings/levels this often
constexpr uint32_t CALIB_POLL_MS  = 10000;   // read settings/calibration (pH, TDS, turbidity) this often
constexpr int  LEVEL_HYST_PCT    = 10;    // must rise this far above "low" before "back to normal"
constexpr uint8_t  LEVEL_CONFIRM       = 5;      // readings in a row (~1 s apart) before a low alert
constexpr uint32_t PING_GAP_MS         = 30;     // between pings (food and water take turns)
constexpr long     LEVEL_REPORT_MM     = 5;      // upload at once when a level moves this much
constexpr uint32_t LEVEL_REPORT_MIN_MS = 2000;   // ...but not more often than this

// ---------- Water quality alerts (keep lo/hi = METRICS in dashboard config.ts) ----------
// margin: once alerting, the value must be this far back inside before "back to normal".
// lo = 0 means no lower limit.
struct Range { const char *name; float lo, hi, margin; const char *unit; int decimals; };
constexpr Range PH_RANGE   = {"pH",         6.0, 8.0, 0.15, "",     2};
constexpr Range TDS_RANGE  = {"TDS",        0,   400, 20,   " ppm", 0};
constexpr Range TURB_RANGE = {"Turbidity",  0,   2000, 50,  " NTU", 0};   // uncalibrated sensor: clear water ~1,100-1,800
constexpr Range TEMP_RANGE = {"Water temp", 24,  28,  0.3,  " C",   1};
// ---------- E7: on-device AI (src/gateway/ai.cpp, model in include/model.h) ----------
constexpr int      AI_WINDOW       = 10;     // judge the last 10 readings (~20 s at 2 s)
constexpr int      AI_MIN_READINGS = 5;      // no verdict before this many (~10 s after boot)
constexpr float    AI_ALARM_SHARE  = 0.5f;   // anomaly when half of the window looks abnormal
constexpr uint32_t AI_STATUS_MS    = 10000;  // upload ai/status this often (and on every change)
// AI mode (control/ai): the AI drives the drain / refill pumps
constexpr uint32_t AI_SETTLE_MS    = 30000;  // after a water change: wait for fresh readings before another
constexpr uint32_t AI_RETRY_MS     = 60000;  // a water change that could not start is tried again this often
constexpr uint32_t AI_FRESH_MS     = 30000;  // an AI verdict older than this (node offline) is ignored

constexpr uint8_t QUALITY_CONFIRM = 5;   // readings in a row (2 s apart, ~10 s) before alerting / clearing

// ---------- E4: flash buffer for readings taken while the cloud is down ----------
constexpr uint32_t BUFFER_MAX   = 10800;  // 6 h at one reading per 2 s (~780 KB of 1.4 MB)
constexpr uint32_t BUFFER_BATCH = 20;     // stored readings per upload request
