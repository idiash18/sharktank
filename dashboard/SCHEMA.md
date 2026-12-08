# Realtime Database layout

The dashboard reads (R) and writes (W) these paths. `ts` is always Firebase
server time in ms (`{".sv": "timestamp"}` from the gateway, `serverTimestamp()`
from the dashboard). Anything the gateway does not write yet shows as "No data"
on the dashboard.

| Path | Who writes | Dashboard | Shape |
|---|---|---|---|
| `latest/node1` | gateway (exists) | R | `{node, seq, ts, ph, water_temp, temp_raw, turbidity, tds, ph_v, tds_v, turb_v, *_ok, rx, lost}` – a missing sensor is omitted; `water_temp` is calibrated, `temp_raw` is the DS18B20 before calibration |
| `latest/gateway` | gateway (exists) | R | `{ts, rssi, uptime_s, water_dist_mm, water_level_mm, water_level_pct?, food_dist_mm, food_level_mm, food_level_pct?}` – `*_dist_mm`: HC-SR04 distance to the surface (median of 3 pings); `*_level_mm`: height above empty; `*_level_pct` (0–100) only once `settings/levels` has a valid full/empty |
| `readings/{id}/{push}` | gateway (exists) | R (fallback) | same as `latest/{id}`, `ts` = when it was measured; dashboard loads only the last 2000. Readings stored in the gateway's flash during an outage (E4) are uploaded later with `buffered: true` (and `ts_unknown: true` if the time could not be known) |
| `hourly/{id}/{YYYYMMDDHH}` | gateway (todo) | R | `{ts, ph, water_temp, tds, turbidity}` hourly averages – lets the chart show 7 days cheaply |
| `ai/status` | gateway, on-device AI (E7, `src/gateway/ai.cpp`) | R | `{updated, ready, anomaly: bool, summary?: string, auto, auto_note?, abnormal_share, prob, window, model, on_device}` – logistic regression from `AI/` runs on the ESP32 for every reading; anomaly = at least half of the last 10 look abnormal (`ready` false until 5 readings); written every 10 s and on change |
| `settings/levels` | dashboard (Tanks card → Calibrate) | R/W | `{aquarium: {empty_mm, full_mm}, food: {empty_mm, full_mm}}` – sensor distance at empty / full; gateway reads it every 10 s (missing = firmware defaults, no %) |
| `settings/calibration` | dashboard (Water quality → Calibrate) | R/W | `{ph: {points: [{v, ph}, …], ts}, tds: {k, ts?}, turbidity: {points: [{v, ntu}, …], ts}}` – gateway reads it every 10 s and applies it before uploading `latest/`, `readings/` and checking alerts (raw `ph_v` / `tds_v` / `turb_v` are still uploaded); missing = node values unchanged. **pH**: 1 point = node's default curve shifted so `v` gives `ph`; 2+ points = straight lines between the points sorted by voltage (end lines extended). **TDS**: `tds = node tds (re-compensated with the gateway's DS18B20) × k`, k = 1 by default. **Turbidity**: 1 point = standard DFRobot curve shifted along the voltage axis so `v` gives `ntu`; 2+ points = straight lines between the points sorted by voltage (end lines extended); clamped to ≥ 0 NTU. Old format `{clear_v}` is read as the point `{v: clear_v, ntu: 0}`. **Temperature** (gateway DS18B20): `temperature: {points: [{raw, c}, …], ts}` – `raw` = `temp_raw` (°C before calibration) measured at a reference temperature `c` (0–50 °C); 1 point = offset `raw + (c − raw₀)`; 2+ points = straight lines between the points sorted by `raw` (end lines extended); missing = raw unchanged. The calibrated value is used for `water_temp`, range alerts, TDS temperature compensation and the AI. Sensors with a fault flag (DS18B20 -127 / 85 °C, or no reading for 30 s) are not calibrated |
| `devices/{id}` | gateway (`drain`, `refill`, `feeder` exist) | R | `{on: bool, note?: string, ts}` – ids: `filter, air, led, drain, refill, feeder` |
| `water_change` | gateway (Change water now / AI mode: drain 20 % points, not below 5 %, then refill to the start level) | R | `{running, step: "drain"\|"refill", last_at, last_pct}` |
| `feed_log/{push}` | gateway (exists) | R | `{ts, portions, by}` |
| `alerts/{push}` | gateway (exists, M6) | R | `{title, ts, level: "info"\|"warn"\|"crit", type, discord: bool}` |
| `settings/schedule` | dashboard (`feed_times`), you (rest, Firebase console) | R/W | `{feed_times: ["08:00","18:00"], portions: 1, led_on: "08:00", led_off: "20:00"}` – gateway feeds `portions` at each `feed_times` slot (local time, UTC+7) |
| `settings/alerts/{type}` | dashboard | R/W | `true`/`false` – types listed in `src/lib/config.ts` (`ALERT_TYPES`); missing = on |
| `control/estop` | dashboard | R/W | `{on: bool, by, ts}` – gateway must stop all pumps + feeder while `on` |
| `control/ai` | dashboard (Tank status → AI mode switch) | R/W | `{on: bool, by, ts}` – AI mode: the gateway's on-device AI drives the drain / refill pumps (abnormal → water change; again after 30 s if still abnormal; normal while draining → refill now). Off → any water change stops, pumps off, switches manual. `ai/status.auto` echoes what the gateway applied |
| `control/{device}` | dashboard | W | `{on: bool, by, ts}` – manual switch for `filter`, `air`, `led` |
| `commands/{push}` | dashboard | R/W | `{cmd: "feed"\|"water_change"\|"estop"\|"resume", by, ts, portions?}` – `portions` (1–5) only on `feed`; missing = `settings/schedule/portions` – gateway runs it, then deletes it. `feed` / `water_change` older than 60 s must be deleted **without** running (see below) |

## Command expiry (gateway)

The dashboard disables "Feed now" / "Change water now" while a command of the
same type younger than `COMMAND_TTL_MS` (60 s, `src/lib/config.ts`) is in
`commands`. The gateway must drop `feed` and `water_change` commands older than
that, so presses made while it was offline do not all run when it reconnects.
`estop` / `resume` are never dropped (the gateway also follows `control/estop`).

```cpp
// Gateway needs real time: configTime(7 * 3600, 0, "pool.ntp.org") in setup().
const uint64_t COMMAND_TTL_MS = 60000;

uint64_t nowMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

// Called for each child of /commands.
void handleCommand(const String& key, const String& cmd, uint64_t ts) {
  bool expires = (cmd == "feed" || cmd == "water_change");
  bool tooOld  = ts == 0 || nowMs() > ts + COMMAND_TTL_MS;
  if (expires && tooOld) {
    deleteNode("/commands/" + key);   // drop it, do not run it
    return;
  }
  runCommand(cmd);                    // feed / water change / estop / resume
  deleteNode("/commands/" + key);
}
```

## Rules

The rules are in `database.rules.json` (deploy: `firebase deploy --only database`).
Only the gateway account (`gateway@sharktank.com`, UID `vBxGKnAfisf65fyVqdLQkZYQzXm2`) and the group's verified Google accounts
can read or write. Keep the email regex there in step with `ALLOWED_EMAILS` in
`src/lib/config.ts`.
