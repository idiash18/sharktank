"use client";

import { useId, useState } from "react";
import { AQUARIUM_GOOD_PCT, AQUARIUM_LOW_PCT, FOOD_GOOD_PCT, FOOD_LOW_PCT } from "@/lib/config";
import { setLevelCal, useValue, type GatewayLatest, type LevelCal, type LevelContainer, type LevelSettings } from "@/lib/data";
import type { Level } from "@/lib/format";
import { Button, Card, Modal } from "./ui";

// Aquarium and food levels come from the two ultrasonic sensors on the gateway.
// Calibration (sensor distance at empty and at full) is set here with "Calibrate" and
// saved in settings/levels; the gateway turns its distances into % and raises the low alerts.

interface Tank {
  id: LevelContainer;
  name: string;
  pct?: number;
  levelMm?: number; // height above empty
  distMm?: number; // live sensor distance
  good: number; // >= good: green
  low: number; // < low: red (and a Discord alert from the gateway)
  words: [string, string, string]; // normal / getting low / low
}

const FILL: Record<Level, string> = { good: "#10b981", watch: "#f59e0b", bad: "#f43f5e", unknown: "#cbd5e1" };
const TEXT: Record<Level, string> = {
  good: "text-emerald-700",
  watch: "text-amber-700",
  bad: "text-rose-600",
  unknown: "text-slate-500",
};

function levelOf(t: Tank): Level {
  if (t.pct === undefined) return "unknown";
  return t.pct >= t.good ? "good" : t.pct >= t.low ? "watch" : "bad";
}

export default function TanksCard({ gateway }: { gateway: GatewayLatest | null }) {
  const levels = useValue<LevelSettings>("settings/levels").data;
  const [calibrating, setCalibrating] = useState<LevelContainer | null>(null);

  const tanks: Tank[] = [
    {
      id: "aquarium",
      name: "Aquarium",
      pct: gateway?.water_level_pct,
      levelMm: gateway?.water_level_mm,
      distMm: gateway?.water_dist_mm,
      good: AQUARIUM_GOOD_PCT,
      low: AQUARIUM_LOW_PCT,
      words: ["Water level normal", "Getting low", "Low – refill"],
    },
    {
      id: "food",
      name: "Food",
      pct: gateway?.food_level_pct,
      levelMm: gateway?.food_level_mm,
      distMm: gateway?.food_dist_mm,
      good: FOOD_GOOD_PCT,
      low: FOOD_LOW_PCT,
      words: ["Enough food", "Getting low", "Refill food"],
    },
  ];
  const open = tanks.find((t) => t.id === calibrating);

  return (
    <Card title="Tanks and food" subtitle="How full each container is right now">
      <div className="grid grid-cols-2 gap-3">
        {tanks.map((t) => {
          const level = levelOf(t);
          const status =
            level === "unknown"
              ? "Not calibrated – press Calibrate"
              : t.words[level === "good" ? 0 : level === "watch" ? 1 : 2];
          return (
            <div key={t.id} className="flex flex-col items-center text-center">
              <Container pct={t.pct} color={FILL[level]} />
              <p className="mt-2 text-2xl font-bold tabular-nums text-slate-900">
                {t.pct !== undefined ? `${Math.round(t.pct)}%` : t.levelMm !== undefined ? `${Math.round(t.levelMm)} mm` : "–"}
              </p>
              <p className="text-sm font-medium text-slate-700">{t.name}</p>
              <p className={`mt-0.5 text-xs font-medium ${TEXT[level]}`}>{status}</p>
              <p className="mt-0.5 text-[11px] tabular-nums text-slate-400">
                {t.distMm !== undefined
                  ? `${Math.round(t.levelMm ?? 0)} mm above empty · sensor ${Math.round(t.distMm)} mm`
                  : "No echo from the sensor"}
              </p>
              <Button variant="ghost" className="mt-1 px-2 py-1 text-xs" onClick={() => setCalibrating(t.id)}>
                Calibrate
              </Button>
            </div>
          );
        })}
      </div>
      {open && (
        <CalibrateDialog
          key={open.id}
          tank={open}
          cal={levels?.[open.id] ?? {}}
          onClose={() => setCalibrating(null)}
        />
      )}
    </Card>
  );
}

function CalibrateDialog({ tank, cal, onClose }: { tank: Tank; cal: LevelCal; onClose: () => void }) {
  const [full, setFull] = useState(cal.full_mm?.toString() ?? "");
  const [empty, setEmpty] = useState(cal.empty_mm?.toString() ?? "");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const [saved, setSaved] = useState("");
  const dist = tank.distMm;

  async function write(values: LevelCal, msg: string) {
    setBusy(true);
    setError("");
    setSaved("");
    try {
      await setLevelCal(tank.id, values);
      setSaved(msg);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  }

  // "Set current as ...": the other value is only checked if it has been saved before.
  function setCurrent(which: "full_mm" | "empty_mm") {
    if (dist === undefined) return;
    const d = Math.round(dist);
    if (which === "full_mm" && cal.empty_mm !== undefined && d >= cal.empty_mm) {
      setError(`Full (${d} mm) must be closer to the sensor than empty (${cal.empty_mm} mm).`);
      return;
    }
    if (which === "empty_mm" && cal.full_mm !== undefined && d <= cal.full_mm) {
      setError(`Empty (${d} mm) must be further from the sensor than full (${cal.full_mm} mm).`);
      return;
    }
    if (which === "full_mm") setFull(String(d));
    else setEmpty(String(d));
    write({ [which]: d }, `Saved ${which === "full_mm" ? "full" : "empty"} = ${d} mm`);
  }

  function save() {
    const f = Number(full);
    const e = Number(empty);
    if (!full || !empty || !Number.isFinite(f) || !Number.isFinite(e) || f <= 0 || e <= 0) {
      setError("Enter both distances in mm (greater than 0).");
      return;
    }
    if (f >= e) {
      setError("Full must be smaller than empty: the surface is closer to the sensor when full.");
      return;
    }
    write({ full_mm: f, empty_mm: e }, `Saved: full ${Math.round(f)} mm, empty ${Math.round(e)} mm`);
  }

  return (
    <Modal
      open
      onClose={onClose}
      title={`Calibrate ${tank.name.toLowerCase()} level`}
      footer={<Button onClick={onClose}>Done</Button>}
    >
      <p>
        Sensor distance now:{" "}
        <b className="tabular-nums text-slate-900">{dist !== undefined ? `${Math.round(dist)} mm` : "no echo"}</b>
        <span className="text-slate-400"> · updates every 10 s</span>
      </p>
      <div className="mt-3 flex flex-wrap gap-2">
        <Button variant="primary" disabled={busy || dist === undefined} onClick={() => setCurrent("full_mm")}>
          Set current as full
        </Button>
        <Button disabled={busy || dist === undefined} onClick={() => setCurrent("empty_mm")}>
          Set current as empty
        </Button>
      </div>

      <div className="mt-4 grid grid-cols-2 gap-3">
        <label className="text-xs text-slate-500">
          Full (mm from sensor)
          <input
            type="number"
            min={1}
            value={full}
            onChange={(e) => setFull(e.target.value)}
            className="mt-1 w-full rounded-lg border border-slate-300 px-2.5 py-1.5 text-sm tabular-nums text-slate-900"
          />
        </label>
        <label className="text-xs text-slate-500">
          Empty (mm from sensor)
          <input
            type="number"
            min={1}
            value={empty}
            onChange={(e) => setEmpty(e.target.value)}
            className="mt-1 w-full rounded-lg border border-slate-300 px-2.5 py-1.5 text-sm tabular-nums text-slate-900"
          />
        </label>
      </div>
      <Button className="mt-3" disabled={busy} onClick={save}>
        {busy ? "Saving…" : "Save"}
      </Button>
      {error && <p className="mt-3 text-rose-600">{error}</p>}
      {saved && <p className="mt-3 text-emerald-700">✓ {saved} · the gateway uses it within ~10 s</p>}
    </Modal>
  );
}

function Container({ pct, color }: { pct?: number; color: string }) {
  const h = 76;
  // Not calibrated: show the tank greyed out (full height, light grey) instead of a level
  const fill = pct === undefined ? 100 : Math.max(0, Math.min(100, pct));
  const y = 4 + (h * (100 - fill)) / 100;
  const clipId = useId();
  return (
    <svg viewBox="0 0 48 84" className="h-24 w-14" aria-hidden>
      <rect x="2" y="2" width="44" height="80" rx="8" fill="#f8fafc" stroke="#cbd5e1" strokeWidth="2" />
      <clipPath id={clipId}>
        <rect x="4" y="4" width="40" height={h} rx="6" />
      </clipPath>
      <rect
        x="4"
        y={y}
        width="40"
        height={h + 4 - y}
        fill={color}
        opacity={pct === undefined ? 0.35 : 0.85}
        clipPath={`url(#${clipId})`}
      />
    </svg>
  );
}
