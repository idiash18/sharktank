"use client";

import { useState } from "react";
import { DEVICES } from "@/lib/config";
import { setDevice, type ControlState, type DeviceState } from "@/lib/data";
import { Card, StatusDot, Switch } from "./ui";

// A request the gateway has not confirmed after this long is shown as a warning.
const CONFIRM_SLOW_MS = 15_000;

type ControlEntry = { on?: boolean; ts?: number; by?: string } | undefined;

// The switch shows what was asked for (control/{id}), so a click always sends the opposite
// of what you see, even before the gateway answers. devices/{id} is what the gateway has
// actually done; while the two differ the row says "waiting for the gateway".
export default function DevicesCard({ devices, control, estopOn, aiModeOn, now }: {
  devices: Record<string, DeviceState> | null;
  control: ControlState | null;
  estopOn: boolean;
  /** AI mode: the gateway's AI drives the drain / refill pumps, the switches are locked */
  aiModeOn: boolean;
  now: number;
}) {
  const [busy, setBusy] = useState<string | null>(null);
  const [error, setError] = useState("");

  async function toggle(id: string, on: boolean) {
    setBusy(id);
    setError("");
    try {
      await setDevice(id, on);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(null);
    }
  }

  return (
    <Card title="Devices">
      <ul className="divide-y divide-slate-100">
        {DEVICES.map((d) => {
          const st = devices?.[d.id];
          const known = typeof st?.on === "boolean";
          const on = !!st?.on;                       // what the gateway reports
          const req = control?.[d.id] as ControlEntry;
          const byAi = aiModeOn && !d.auto;   // drain / refill follow the AI, not the switch
          const wanted = d.auto || byAi || typeof req?.on !== "boolean" ? on : req.on;   // what was asked for
          const pending = known && !d.auto && !byAi && wanted !== on;
          const slow = pending && typeof req?.ts === "number" && now - req.ts > CONFIRM_SLOW_MS;

          let text: string;
          if (!known) text = "No status from the gateway";
          else if (slow) text = `Gateway has not confirmed "${wanted ? "on" : "off"}" yet – is it online?`;
          else if (pending) text = wanted ? "Turning on… waiting for the gateway" : "Turning off… waiting for the gateway";
          else if (byAi) text = on ? `${d.onText} (AI)` : "AI drives this pump";
          else if (st?.note) text = st.note;
          else text = on ? d.onText : d.idleText;

          return (
            <li key={d.id} className="flex items-center justify-between gap-3 py-2.5">
              <div className="flex min-w-0 items-center gap-3">
                <StatusDot level={!known ? "unknown" : slow ? "bad" : pending ? "watch" : on ? "good" : "unknown"} pulse={on || pending} />
                <div className="min-w-0">
                  <p className="text-sm font-medium text-slate-900">{d.name}</p>
                  <p className={`truncate text-xs ${slow ? "text-rose-600" : "text-slate-500"}`}>{text}</p>
                </div>
              </div>
              {d.auto ? (
                <span className="shrink-0 rounded-md bg-slate-100 px-2 py-0.5 text-[11px] font-medium text-slate-500">Auto only</span>
              ) : (
                <Switch
                  checked={wanted}
                  disabled={!known || estopOn || byAi || busy === d.id}
                  onChange={(v) => toggle(d.id, v)}
                  label={`Turn ${d.name} ${wanted ? "off" : "on"}`}
                />
              )}
            </li>
          );
        })}
      </ul>
      {estopOn && <p className="mt-2 text-xs text-rose-600">Emergency stop is on – devices cannot be switched.</p>}
      {!estopOn && aiModeOn && (
        <p className="mt-2 text-xs text-violet-700">AI mode is on – the AI switches the pumps. Turn AI mode off to use them by hand.</p>
      )}
      {error && <p className="mt-2 text-xs text-rose-600">Could not switch: {error}</p>}
    </Card>
  );
}
