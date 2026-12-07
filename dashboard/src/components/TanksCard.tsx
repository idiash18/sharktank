"use client";

import { useId } from "react";
import { FOOD_LOW_PCT, WATER_CHANGE_USES_PCT } from "@/lib/config";
import type { GatewayLatest, Tanks } from "@/lib/data";
import type { Level } from "@/lib/format";
import { Card } from "./ui";

// Aquarium and food levels come from the ultrasonic sensors on the gateway. The
// gateway holds the calibration (EMPTY / FULL distances): until a FULL distance is
// set it sends only the height above empty in mm, with no %.

export default function TanksCard({ gateway, tanks }: { gateway: GatewayLatest | null; tanks: Tanks | null }) {
  const aq = gateway?.water_pct;
  const changesLeft = (p: number) => Math.floor(p / WATER_CHANGE_USES_PCT);

  const items: { name: string; pct?: number; levelMm?: number; note: string; level: Level; color: string }[] = [
    {
      name: "Aquarium",
      pct: aq,
      levelMm: gateway?.water_level_mm,
      note:
        aq !== undefined
          ? aq >= 90 ? "Full" : aq >= 75 ? "Slightly low" : "Low – check for leaks"
          : gateway?.water_level_mm !== undefined ? "above empty · full level not set" : "No level reading",
      level: aq === undefined ? "unknown" : aq >= 75 ? "good" : aq >= 60 ? "watch" : "bad",
      color: "#0284c7",
    },
    {
      name: "Fresh water",
      pct: tanks?.fresh,
      note: tanks?.fresh === undefined ? "No sensor data" : `${changesLeft(tanks.fresh)} changes left`,
      level: tanks?.fresh === undefined ? "unknown" : changesLeft(tanks.fresh) >= 2 ? "good" : changesLeft(tanks.fresh) >= 1 ? "watch" : "bad",
      color: "#0ea5e9",
    },
    {
      name: "Waste tank",
      pct: tanks?.waste,
      note: tanks?.waste === undefined ? "No sensor data" : `Room for ${changesLeft(100 - tanks.waste)}`,
      level: tanks?.waste === undefined ? "unknown" : changesLeft(100 - tanks.waste) >= 2 ? "good" : changesLeft(100 - tanks.waste) >= 1 ? "watch" : "bad",
      color: "#78716c",
    },
    {
      name: "Food",
      pct: tanks?.food,
      levelMm: gateway?.food_level_mm,
      note:
        tanks?.food !== undefined
          ? tanks.food < FOOD_LOW_PCT ? "Refill soon" : "OK"
          : gateway?.food_level_mm !== undefined ? "above empty · full level not set" : "No sensor data",
      level: tanks?.food === undefined ? "unknown" : tanks.food < FOOD_LOW_PCT / 2 ? "bad" : tanks.food < FOOD_LOW_PCT ? "watch" : "good",
      color: "#d97706",
    },
  ];

  return (
    <Card title="Tanks and food" subtitle="How full each container is right now">
      <div className="grid grid-cols-4 gap-3">
        {items.map((it) => (
          <div key={it.name} className="flex flex-col items-center text-center">
            <Container pct={it.pct} color={it.color} />
            <p className="mt-2 text-lg font-semibold tabular-nums text-slate-900">
              {it.pct !== undefined
                ? `${Math.round(it.pct)}%`
                : it.levelMm !== undefined
                  ? `${Math.round(it.levelMm)} mm`
                  : "–"}
            </p>
            <p className="text-sm font-medium text-slate-700">{it.name}</p>
            <p
              className={`mt-0.5 text-xs ${
                it.level === "bad" ? "text-rose-600" : it.level === "watch" ? "text-amber-700" : "text-slate-500"
              }`}
            >
              {it.note}
            </p>
            {it.pct !== undefined && it.levelMm !== undefined && (
              <p className="text-[11px] tabular-nums text-slate-400">{Math.round(it.levelMm)} mm above empty</p>
            )}
          </div>
        ))}
      </div>
    </Card>
  );
}

function Container({ pct, color }: { pct?: number; color: string }) {
  const h = 76;
  const fill = pct === undefined ? 0 : Math.max(0, Math.min(100, pct));
  const y = 4 + (h * (100 - fill)) / 100;
  const clipId = useId();
  return (
    <svg viewBox="0 0 48 84" className="h-24 w-14" aria-hidden>
      <rect x="2" y="2" width="44" height="80" rx="8" fill="#f8fafc" stroke="#cbd5e1" strokeWidth="2" />
      <clipPath id={clipId}>
        <rect x="4" y="4" width="40" height={h} rx="6" />
      </clipPath>
      <rect x="4" y={y} width="40" height={h + 4 - y} fill={color} opacity={pct === undefined ? 0 : 0.85} clipPath={`url(#${clipId})`} />
    </svg>
  );
}
