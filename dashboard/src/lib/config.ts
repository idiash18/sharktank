// Dashboard settings. Edit these to match your tank and sensors.

export const TANK_NAME = "Living room aquarium";
export const NODE_ID = "node1"; // sensor node whose water readings are shown
export const GATEWAY_ID = "gateway";

// Google accounts allowed to open the dashboard. The real lock is the database
// rules (database.rules.json): keep this list and the regex there in step.
export const ALLOWED_EMAILS = [
  "act25566@gmail.com",
  "pimjun.r@gmail.com",
  "cream.kannawat@gmail.com",
  "punna2007@gmail.com",
];

// A device counts as online if its last upload is newer than this.
// Sensor node sends every 5 s, gateway uploads its own sensors every 10 s.
export const ONLINE_WINDOW_MS = 30_000;

// A feed / water-change command the gateway has not picked up within this time
// is dropped by the gateway (and no longer blocks the button on the dashboard),
// so commands sent while the gateway is offline do not all run when it returns.
export const COMMAND_TTL_MS = 60_000;

export type MetricKey = "water_temp" | "ph" | "tds" | "turbidity";

export interface MetricDef {
  label: string;
  chartLabel: string;
  unit: string;
  decimals: number;
  min: number; // left end of the gauge
  max: number; // right end of the gauge
  safeLo: number;
  safeHi: number;
  stableBand: number; // a change smaller than this is shown as "Stable" (text only)
  goodWord: string;
  // "Near limit" when inside the safe range but within NEAR_LIMIT_FRAC of the range
  // width from a limit. The high edge always counts; the low edge only if this is true
  // (a low TDS / turbidity is never a problem).
  nearLowEdge: boolean;
}

export const NEAR_LIMIT_FRAC = 0.1;

export const METRICS: Record<MetricKey, MetricDef> = {
  water_temp: {
    label: "Temperature", chartLabel: "Temp", unit: "°C", decimals: 1,
    min: 20, max: 32, safeLo: 24, safeHi: 28, stableBand: 0.5, goodWord: "Good", nearLowEdge: true,
  },
  ph: {
    label: "pH", chartLabel: "pH", unit: "", decimals: 2,
    min: 5.5, max: 8.5, safeLo: 6.5, safeHi: 7.5, stableBand: 0.2, goodWord: "Good", nearLowEdge: true,
  },
  tds: {
    label: "TDS", chartLabel: "TDS", unit: "ppm", decimals: 0,
    min: 0, max: 600, safeLo: 0, safeHi: 400, stableBand: 10, goodWord: "Good", nearLowEdge: false,
  },
  turbidity: {
    label: "Turbidity", chartLabel: "Clarity", unit: "NTU", decimals: 0,
    // uncalibrated sensor: clear water reads ~1,100-1,800 (keep = TURB_RANGE in gateway config.h)
    min: 0, max: 2500, safeLo: 0, safeHi: 2000, stableBand: 25, goodWord: "Good", nearLowEdge: false,
  },
};

export const METRIC_KEYS = Object.keys(METRICS) as MetricKey[];

// Aquarium / food levels. Calibrated on the dashboard (Tanks card → Calibrate), saved in
// settings/levels; the gateway turns its ultrasonic distances into %.
// *_LOW_PCT must match AQUARIUM_LOW_PCT / FOOD_LOW_PCT in firmware/gateway-node/src/main.cpp
// (below LOW = red + Discord alert). Below GOOD = orange.
export const AQUARIUM_LOW_PCT = 60;
export const AQUARIUM_GOOD_PCT = 80;
export const FOOD_LOW_PCT = 20;
export const FOOD_GOOD_PCT = 40;

// Devices shown in the Devices card (only the ones wired to the gateway).
// Switches write control/{id} = {on, by, ts}, which the gateway's pollControl() reads.
// "auto" devices have no switch: the feeder runs from "Feed now" and the schedule.
export const DEVICES = [
  { id: "drain", name: "Drain pump", onText: "Draining", idleText: "Off", auto: false },
  { id: "refill", name: "Refill pump", onText: "Refilling", idleText: "Off", auto: false },
  { id: "feeder", name: "Feeder", onText: "Feeding", idleText: "Idle", auto: true },
] as const;

export const ALERT_TYPES = [
  { id: "water_quality", label: "Water quality out of the safe range" },
  { id: "trend", label: "Unusual trends found by the AI" },
  { id: "food_low", label: "Food container is low" },
  { id: "tanks", label: "Aquarium water level is low" },
  { id: "offline", label: "Sensor node or gateway goes offline / comes back" },
  { id: "water_change", label: "Water change started / finished" },
  { id: "sensor_fault", label: "A sensor is unplugged or not responding" },
] as const;
