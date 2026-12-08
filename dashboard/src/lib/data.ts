"use client";

import { useEffect, useState } from "react";
import { onAuthStateChanged, type User } from "firebase/auth";
import {
  limitToLast,
  onValue,
  orderByKey,
  push,
  query,
  ref,
  serverTimestamp,
  set,
  update,
  type Query,
} from "firebase/database";
import { auth, db } from "./firebase";
import type { MetricKey } from "./config";

// ---------- Shapes of the data in the Realtime Database (see SCHEMA.md) ----------

export interface NodeLatest {
  node: string;
  seq: number;
  ts: number;
  ph?: number;
  water_temp?: number;
  turbidity?: number;
  tds?: number;
  temp_ok?: boolean;
  ph_ok?: boolean;
  turb_ok?: boolean;
  tds_ok?: boolean;
  ph_v?: number; // raw module voltages, used for calibration
  tds_v?: number;
  turb_v?: number;
  temp_raw?: number; // gateway DS18B20 before calibration (°C)
  rx?: number;
  lost?: number;
}

export interface GatewayLatest {
  node: string;
  ts: number;
  air_temp?: number;
  humidity?: number;
  pressure?: number;
  lux?: number;
  water_dist_mm?: number; // ultrasonic: sensor -> aquarium water surface (median of 3 pings)
  water_level_mm?: number; // aquarium water height above the empty level
  water_level_pct?: number; // 0-100, only once settings/levels/aquarium is calibrated
  food_dist_mm?: number; // ultrasonic: sensor -> food surface in the feeder container
  food_level_mm?: number; // food height above the empty level
  food_level_pct?: number; // 0-100, only once settings/levels/food is calibrated
  rssi?: number;
  uptime_s?: number;
}

export type HistoryPoint = { ts: number } & Partial<Record<MetricKey, number>>;


/** ai/status, written by the gateway's on-device AI (E7) every 10 s. */
export interface AiStatus {
  updated?: number;
  anomaly?: boolean;
  summary?: string;
  abnormal_share?: number;
  window?: number;
  auto?: boolean;
  /** false while the gateway has fewer than 10 readings (no verdict yet) */
  ready?: boolean;
  /** what AI mode is doing about an anomaly (started / could not start / cooldown / switch pumps by hand) */
  auto_note?: string;
}

/** settings/ai: the dashboard's AI switch. */
export interface AiSettings {
  auto?: boolean;
  by?: string;
  ts?: number;
}

export interface DeviceState {
  on?: boolean;
  note?: string;
  ts?: number;
}

/** settings/levels: sensor distances (mm) at empty and full, set with "Calibrate". */
export type LevelContainer = "aquarium" | "food";
export interface LevelCal {
  empty_mm?: number;
  full_mm?: number;
}
export type LevelSettings = Partial<Record<LevelContainer, LevelCal>>;

export interface Alert {
  title: string;
  ts: number;
  level?: "info" | "warn" | "crit";
  type?: string;
  discord?: boolean; // true once the gateway has posted it to Discord
}

export interface Schedule {
  feed_times?: string[]; // "HH:MM"
  portions?: number;
  led_on?: string;
  led_off?: string;
}

export interface FeedLogEntry {
  ts: number;
  portions?: number;
  by?: string;
}

export interface WaterChange {
  last_at?: number;
  last_pct?: number;
  running?: boolean;
  step?: "drain" | "refill";
}

export interface ControlState {
  estop?: { on: boolean; ts?: number; by?: string };
  [device: string]: unknown;
}

/** An entry under /commands that the gateway has not run (and deleted) yet. */
export interface QueuedCommand {
  cmd: CommandName;
  ts?: number;
  by?: string;
}

// ---------- Hooks ----------

type Loadable<T> = { data: T | null; loading: boolean; error: string | null };

/** Live value at a database path (re-renders whenever it changes). */
export function useValue<T>(path: string | null): Loadable<T> {
  return useQueryValue<T>(path, (r) => r);
}

/** Live value of the last `n` children (by key) under a path. */
export function useLastChildren<T>(path: string | null, n: number): Loadable<Record<string, T>> {
  return useQueryValue<Record<string, T>>(path, (r) => query(r, orderByKey(), limitToLast(n)), n);
}

function useQueryValue<T>(
  path: string | null,
  build: (r: ReturnType<typeof ref>) => Query,
  key: unknown = null,
): Loadable<T> {
  const [state, setState] = useState<Loadable<T> & { path: string | null }>({
    data: null, loading: true, error: null, path,
  });

  useEffect(() => {
    if (!path) return;
    return onValue(
      build(ref(db, path)),
      (snap) => setState({ data: snap.val() as T | null, loading: false, error: null, path }),
      (err) => setState({ data: null, loading: false, error: err.message, path }),
    );
    // `build` is an inline arrow; `key` stands in for whatever it captures.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [path, key]);

  // Ignore a stale result from a previous path.
  if (state.path !== path) return { data: null, loading: !!path, error: null };
  return state;
}

/** Signed-in Firebase user: undefined while checking, null when signed out. */
export function useAuthUser(): User | null | undefined {
  const [user, setUser] = useState<User | null | undefined>(undefined);
  useEffect(() => onAuthStateChanged(auth, setUser), []);
  return user;
}

/**
 * Current time in ms, corrected by Firebase's server-time offset so "x s ago"
 * labels agree with the `ts` values the gateway writes. Ticks every second.
 */
export function useServerNow(): number {
  const offset = useValue<number>(".info/serverTimeOffset").data ?? 0;
  const [now, setNow] = useState(() => Date.now());
  useEffect(() => {
    const id = setInterval(() => setNow(Date.now()), 1000);
    return () => clearInterval(id);
  }, []);
  return now + offset;
}

/**
 * Water-quality history for the trend chart.
 * Prefers `hourly/{node}` (one averaged point per hour, cheap to download for
 * 7 days). Falls back to the most recent raw `readings/{node}` when the
 * gateway does not write hourly averages yet.
 */
export function useHistory(nodeId: string): { points: HistoryPoint[]; source: "hourly" | "raw" | "none"; loading: boolean } {
  const hourly = useLastChildren<HistoryPoint>(`hourly/${nodeId}`, 24 * 7);
  const needRaw = !hourly.loading && !hourly.data;
  const raw = useLastChildren<HistoryPoint>(needRaw ? `readings/${nodeId}` : null, 2000);

  const pick = hourly.data ? hourly.data : raw.data;
  const points = pick
    ? Object.values(pick)
        .filter((p) => p && typeof p.ts === "number")
        .sort((a, b) => a.ts - b.ts)
    : [];
  return {
    points,
    source: hourly.data ? "hourly" : raw.data ? "raw" : "none",
    loading: hourly.loading || (needRaw && raw.loading),
  };
}

// ---------- Writes (commands the gateway picks up) ----------

export type CommandName = "feed" | "water_change" | "estop" | "resume";

/** Queue a command for the gateway under /commands. */
export async function sendCommand(cmd: CommandName, extra: Record<string, unknown> = {}) {
  await push(ref(db, "commands"), {
    cmd,
    ...extra,
    by: auth.currentUser?.email ?? "dashboard",
    ts: serverTimestamp(),
  });
}

export async function setEmergencyStop(on: boolean) {
  await set(ref(db, "control/estop"), {
    on,
    by: auth.currentUser?.email ?? "dashboard",
    ts: serverTimestamp(),
  });
  await sendCommand(on ? "estop" : "resume");
}

/** Manual on/off for a device; the gateway applies it unless e-stop is active. */
export async function setDevice(id: string, on: boolean) {
  await set(ref(db, `control/${id}`), {
    on,
    by: auth.currentUser?.email ?? "dashboard",
    ts: serverTimestamp(),
  });
}

/** Daily feeding times ("HH:MM"); the gateway feeds at each one. */
export async function setFeedTimes(times: string[]) {
  const clean = [...new Set(times.filter((t) => /^([01]\d|2[0-3]):[0-5]\d$/.test(t)))].sort();
  await set(ref(db, "settings/schedule/feed_times"), clean.length ? clean : null);
}

/**
 * settings/calibration: water sensors, set with "Calibrate" on the Water quality card.
 * The gateway reads it every 10 s and applies it before uploading / alerting (SCHEMA.md).
 */
export interface PhPoint {
  v: number; // ph_v (module volts) measured in the buffer
  ph: number; // the buffer's pH
}
export interface CalibrationSettings {
  ph?: { points?: PhPoint[] | Record<string, PhPoint>; ts?: number };
  tds?: { k?: number; ts?: number };
  // clear_v: old format, read as the point {v: clear_v, ntu: 0}
  turbidity?: { points?: TurbPoint[] | Record<string, TurbPoint>; clear_v?: number; ts?: number };
  temperature?: { points?: TempPoint[] | Record<string, TempPoint>; ts?: number };
}
export interface TempPoint {
  raw: number; // temp_raw (DS18B20 °C before calibration)
  c: number; // the real temperature (reference thermometer)
}
export interface TurbPoint {
  v: number; // turb_v (module volts) measured in the sample
  ntu: number; // the sample's real turbidity
}
export type CalSensor = keyof CalibrationSettings;

export function phPoints(c: CalibrationSettings | null | undefined): PhPoint[] {
  const p = c?.ph?.points;
  if (!p) return [];
  return (Array.isArray(p) ? p : Object.values(p)).filter(
    (x) => x && typeof x.v === "number" && typeof x.ph === "number",
  );
}

export async function savePhPoints(points: PhPoint[]) {
  const clean = [...points]
    .sort((a, b) => a.ph - b.ph)
    .map((p) => ({ v: Math.round(p.v * 1000) / 1000, ph: Math.round(p.ph * 100) / 100 }));
  await set(ref(db, "settings/calibration/ph"), clean.length ? { points: clean, ts: serverTimestamp() } : null);
}

export async function setTdsK(k: number) {
  await set(ref(db, "settings/calibration/tds"), { k: Math.round(k * 10000) / 10000, ts: serverTimestamp() });
}

export function turbPoints(c: CalibrationSettings | null | undefined): TurbPoint[] {
  const t = c?.turbidity;
  const p = t?.points;
  if (!p) return typeof t?.clear_v === "number" ? [{ v: t.clear_v, ntu: 0 }] : [];
  return (Array.isArray(p) ? p : Object.values(p)).filter(
    (x) => x && typeof x.v === "number" && typeof x.ntu === "number",
  );
}

/** Replaces settings/calibration/turbidity (also drops the old clear_v). */
export async function saveTurbPoints(points: TurbPoint[]) {
  const clean = [...points]
    .sort((a, b) => a.ntu - b.ntu)
    .map((p) => ({ v: Math.round(p.v * 1000) / 1000, ntu: Math.round(p.ntu * 10) / 10 }));
  await set(ref(db, "settings/calibration/turbidity"), clean.length ? { points: clean, ts: serverTimestamp() } : null);
}

export function tempPoints(c: CalibrationSettings | null | undefined): TempPoint[] {
  const p = c?.temperature?.points;
  if (!p) return [];
  return (Array.isArray(p) ? p : Object.values(p)).filter(
    (x) => x && typeof x.raw === "number" && typeof x.c === "number",
  );
}

export async function saveTempPoints(points: TempPoint[]) {
  const clean = [...points]
    .sort((a, b) => a.c - b.c)
    .map((p) => ({ raw: Math.round(p.raw * 100) / 100, c: Math.round(p.c * 100) / 100 }));
  await set(ref(db, "settings/calibration/temperature"), clean.length ? { points: clean, ts: serverTimestamp() } : null);
}

/** Back to the node's default curve. TDS keeps k = 1 (no date = not calibrated). */
export async function resetCalibration(sensor: CalSensor) {
  await set(ref(db, `settings/calibration/${sensor}`), sensor === "tds" ? { k: 1 } : null);
}

/** Write calibration values (whole mm) to settings/levels/{container}; the gateway reads them within ~10 s. */
export async function setLevelCal(container: LevelContainer, values: LevelCal) {
  const clean = Object.fromEntries(Object.entries(values).map(([k, v]) => [k, Math.round(v as number)]));
  await update(ref(db, `settings/levels/${container}`), clean);
}

export async function setAlertPref(type: string, enabled: boolean) {
  await set(ref(db, `settings/alerts/${type}`), enabled);
}

/** AI mode: on = the gateway's on-device AI starts a water change when readings look abnormal. */
export async function setAiAuto(on: boolean) {
  await set(ref(db, "settings/ai"), {
    auto: on,
    by: auth.currentUser?.email ?? "dashboard",
    ts: serverTimestamp(),
  });
}
