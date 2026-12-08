"use client";

import { useState } from "react";
import {
  phPoints,
  resetCalibration,
  savePhPoints,
  saveTempPoints,
  saveTurbPoints,
  setTdsK,
  tempPoints,
  turbPoints,
  type CalibrationSettings,
  type CalSensor,
  type NodeLatest,
} from "@/lib/data";
import { fmtNumber } from "@/lib/format";
import { Button, Modal } from "./ui";

// Calibrate pH / TDS / turbidity / temperature from the dashboard. Values go to settings/calibration;
// the gateway reads them within ~10 s and uses them for everything it uploads.

const PH_BUFFERS = [4.01, 6.86, 9.18];
const MAX_POINTS = 6; // same as CAL_MAX_POINTS in the gateway

const INFO: Record<CalSensor, { title: string; volt: "ph_v" | "tds_v" | "turb_v" | "temp_raw"; value: "ph" | "tds" | "turbidity" | "water_temp"; ok: "ph_ok" | "tds_ok" | "turb_ok" | "temp_ok"; unit: string; decimals: number }> = {
  ph: { title: "Calibrate pH", volt: "ph_v", value: "ph", ok: "ph_ok", unit: "", decimals: 2 },
  tds: { title: "Calibrate TDS", volt: "tds_v", value: "tds", ok: "tds_ok", unit: "ppm", decimals: 0 },
  turbidity: { title: "Calibrate turbidity", volt: "turb_v", value: "turbidity", ok: "turb_ok", unit: "NTU", decimals: 1 },
  temperature: { title: "Calibrate water temperature", volt: "temp_raw", value: "water_temp", ok: "temp_ok", unit: "°C", decimals: 2 },
};

export default function SensorCalibrateDialog({ sensor, node, live, cal, onClose }: {
  sensor: CalSensor;
  node: NodeLatest | null;
  live: boolean; // the sensor node is online
  cal: CalibrationSettings | null;
  onClose: () => void;
}) {
  const info = INFO[sensor];
  const volt = node?.[info.volt];
  const value = node?.[info.value];
  const isTemp = sensor === "temperature";
  const faulty = node?.[info.ok] === false;
  // temperature: the raw DS18B20 reading in °C (-127 / 85 = sensor error, never uploaded)
  const hasVolt =
    typeof volt === "number" && Number.isFinite(volt) && (isTemp ? volt > -20 && volt < 80 : volt > 0.05 && volt < 5.5);
  // Why the "Set" buttons are disabled, if they are
  const blocked = !live
    ? "The sensor node is offline – no live reading to calibrate with."
    : faulty
      ? "This sensor reports a fault (unplugged?) – fix it before calibrating."
      : !hasVolt
        ? isTemp
          ? "No raw temperature yet – flash the new gateway firmware and wait for a reading."
          : "No valid voltage from this sensor yet."
        : "";

  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const [saved, setSaved] = useState("");
  const [customPh, setCustomPh] = useState("");
  const [refPpm, setRefPpm] = useState("");
  const [customNtu, setCustomNtu] = useState("");
  const [customC, setCustomC] = useState("");

  async function run(fn: () => Promise<void>, msg: string) {
    setBusy(true);
    setError("");
    setSaved("");
    try {
      await fn();
      setSaved(msg);
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  }

  // ---- pH ----
  const points = phPoints(cal).sort((a, b) => a.ph - b.ph);
  function setPh(ph: number) {
    if (!hasVolt || blocked) return setError(blocked);
    if (!Number.isFinite(ph) || ph <= 0 || ph > 14) return setError("pH must be between 0 and 14.");
    const others = points.filter((p) => Math.abs(p.ph - ph) >= 0.005); // replaces a point with the same pH
    const clash = others.find((p) => Math.abs(p.v - volt!) < 0.001);
    if (clash) return setError(`Same voltage as the pH ${clash.ph} point – rinse the probe and wait for the reading to settle.`);
    if (others.length >= MAX_POINTS) return setError(`At most ${MAX_POINTS} points – delete one first.`);
    run(() => savePhPoints([...others, { v: volt!, ph }]), `Saved ${volt!.toFixed(3)} V = pH ${ph}`);
  }

  // ---- TDS ----
  const k = cal?.tds?.k ?? 1;
  function setTds() {
    if (blocked) return setError(blocked);
    const ref = Number(refPpm);
    if (!refPpm || !Number.isFinite(ref) || ref < 1 || ref > 2000) return setError("Reference must be 1–2000 ppm.");
    if (typeof value !== "number" || value <= 0) return setError("TDS reads 0 – put the probe in the reference solution first.");
    const uncal = value / k; // what the node reads before the current k
    const newK = ref / uncal;
    if (newK < 0.05 || newK > 20) return setError(`That needs a factor of ${newK.toFixed(2)} – check the probe and the reference.`);
    run(() => setTdsK(newK), `Saved k = ${newK.toFixed(3)} (${uncal.toFixed(0)} → ${ref} ppm)`);
  }

  // ---- Turbidity ----
  const tPoints = turbPoints(cal).sort((a, b) => a.ntu - b.ntu);
  function setTurb(ntu: number) {
    if (!hasVolt || blocked) return setError(blocked);
    if (!Number.isFinite(ntu) || ntu < 0 || ntu > 3000) return setError("NTU must be between 0 and 3000.");
    const others = tPoints.filter((p) => Math.abs(p.ntu - ntu) >= 0.05); // replaces a point with the same NTU
    const clash = others.find((p) => Math.abs(p.v - volt!) < 0.001);
    if (clash) return setError(`Same voltage as the ${clash.ntu} NTU point – wait for the reading to settle.`);
    if (others.length >= MAX_POINTS) return setError(`At most ${MAX_POINTS} points – delete one first.`);
    run(() => saveTurbPoints([...others, { v: volt!, ntu }]), `Saved ${volt!.toFixed(3)} V = ${ntu} NTU`);
  }

  // ---- Temperature ----
  const cPoints = tempPoints(cal).sort((a, b) => a.c - b.c);
  function setTemp(c: number) {
    if (!hasVolt || blocked) return setError(blocked);
    if (!Number.isFinite(c) || c < 0 || c > 50) return setError("Temperature must be between 0 and 50 °C.");
    const others = cPoints.filter((p) => Math.abs(p.c - c) >= 0.005); // replaces a point with the same °C
    const clash = others.find((p) => Math.abs(p.raw - volt!) < 0.01);
    if (clash) return setError(`Same raw reading as the ${clash.c} °C point – use water at another temperature.`);
    if (others.length >= MAX_POINTS) return setError(`At most ${MAX_POINTS} points – delete one first.`);
    run(() => saveTempPoints([...others, { raw: volt!, c }]), `Saved raw ${volt!.toFixed(2)} °C = ${c} °C`);
  }

  return (
    <Modal open onClose={onClose} title={info.title} footer={<Button onClick={onClose}>Done</Button>}>
      <dl className="grid grid-cols-[auto_1fr] gap-x-4 gap-y-1 rounded-lg bg-slate-50 p-3">
        <dt className="text-slate-500">{isTemp ? "Raw reading now" : "Raw voltage now"}</dt>
        <dd className="font-semibold tabular-nums text-slate-900">
          {!hasVolt ? "–" : isTemp ? `${volt!.toFixed(2)} °C` : `${volt!.toFixed(3)} V`}
        </dd>
        <dt className="text-slate-500">Calibrated value</dt>
        <dd className="font-semibold tabular-nums text-slate-900">
          {fmtNumber(value, info.decimals)} {info.unit}
        </dd>
      </dl>
      <p className="mt-1 text-xs text-slate-400">Updates with every reading (~5 s). A new calibration is used within ~10 s.</p>
      {blocked && <p className="mt-2 text-amber-700">{blocked}</p>}

      {sensor === "ph" && (
        <>
          <p className="mt-4">Put the probe in a buffer, wait until the voltage is steady, then press its pH.</p>
          <div className="mt-2 flex flex-wrap gap-2">
            {PH_BUFFERS.map((ph) => (
              <Button key={ph} variant="primary" disabled={busy || !!blocked} onClick={() => setPh(ph)}>
                Set as pH {ph}
              </Button>
            ))}
          </div>
          <form
            className="mt-2 flex items-center gap-2"
            onSubmit={(e) => {
              e.preventDefault();
              setPh(Number(customPh));
            }}
          >
            <span className="text-slate-600">Set as pH</span>
            <input
              type="number"
              step="0.01"
              min={0}
              max={14}
              value={customPh}
              onChange={(e) => setCustomPh(e.target.value)}
              className="w-24 rounded-lg border border-slate-300 px-2.5 py-1.5 text-sm tabular-nums text-slate-900"
            />
            <Button type="submit" disabled={busy || !!blocked || !customPh}>Set</Button>
          </form>
          <p className="mt-4 text-xs font-semibold tracking-wider text-slate-500">SAVED POINTS</p>
          {points.length === 0 ? (
            <p className="mt-1 text-slate-400">None – using the default curve.</p>
          ) : (
            <ul className="mt-1 space-y-1">
              {points.map((p) => (
                <li key={p.ph} className="flex items-center justify-between rounded-lg bg-white px-3 py-1.5 ring-1 ring-slate-200">
                  <span className="tabular-nums">pH {p.ph} = {p.v.toFixed(3)} V</span>
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => run(() => savePhPoints(points.filter((x) => x !== p)), `Deleted pH ${p.ph}`)}
                    className="text-xs text-slate-400 hover:text-rose-600"
                  >
                    Delete
                  </button>
                </li>
              ))}
            </ul>
          )}
          {points.length === 1 && <p className="mt-1 text-xs text-slate-500">1 point: the default slope is shifted to match it.</p>}
        </>
      )}

      {sensor === "tds" && (
        <>
          <p className="mt-4">
            Put the probe in a solution of known TDS (or next to a TDS pen), then enter its reading. Current factor k = {k.toFixed(3)}.
          </p>
          <form
            className="mt-2 flex items-center gap-2"
            onSubmit={(e) => {
              e.preventDefault();
              setTds();
            }}
          >
            <span className="text-slate-600">Reference reading (ppm)</span>
            <input
              type="number"
              min={1}
              max={2000}
              value={refPpm}
              onChange={(e) => setRefPpm(e.target.value)}
              className="w-24 rounded-lg border border-slate-300 px-2.5 py-1.5 text-sm tabular-nums text-slate-900"
            />
            <Button type="submit" variant="primary" disabled={busy || !!blocked || !refPpm}>Set</Button>
          </form>
        </>
      )}

      {sensor === "turbidity" && (
        <>
          <p className="mt-4">
            Put the probe in water of known turbidity, wait until the voltage is steady, then save it. Clear water
            is 0 NTU.
          </p>
          <Button className="mt-2" variant="primary" disabled={busy || !!blocked} onClick={() => setTurb(0)}>
            Set as clear water (0 NTU)
          </Button>
          <form
            className="mt-2 flex items-center gap-2"
            onSubmit={(e) => {
              e.preventDefault();
              setTurb(Number(customNtu));
            }}
          >
            <span className="text-slate-600">Set current as</span>
            <input
              type="number"
              step="0.1"
              min={0}
              max={3000}
              value={customNtu}
              onChange={(e) => setCustomNtu(e.target.value)}
              className="w-24 rounded-lg border border-slate-300 px-2.5 py-1.5 text-sm tabular-nums text-slate-900"
            />
            <span className="text-slate-600">NTU</span>
            <Button type="submit" disabled={busy || !!blocked || !customNtu}>Set</Button>
          </form>
          <p className="mt-4 text-xs font-semibold tracking-wider text-slate-500">SAVED POINTS</p>
          {tPoints.length === 0 ? (
            <p className="mt-1 text-slate-400">None – using the default curve.</p>
          ) : (
            <ul className="mt-1 space-y-1">
              {tPoints.map((p) => (
                <li key={p.ntu} className="flex items-center justify-between rounded-lg bg-white px-3 py-1.5 ring-1 ring-slate-200">
                  <span className="tabular-nums">{p.ntu} NTU = {p.v.toFixed(3)} V</span>
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => run(() => saveTurbPoints(tPoints.filter((x) => x !== p)), `Deleted ${p.ntu} NTU`)}
                    className="text-xs text-slate-400 hover:text-rose-600"
                  >
                    Delete
                  </button>
                </li>
              ))}
            </ul>
          )}
          {tPoints.length === 1 && (
            <p className="mt-1 text-xs text-slate-500">1 point: the standard curve is shifted to match it.</p>
          )}
        </>
      )}

      {sensor === "temperature" && (
        <>
          <p className="mt-4">
            Put the probe next to a reference thermometer, wait until the reading is steady, then enter the
            thermometer&apos;s temperature.
          </p>
          <form
            className="mt-2 flex items-center gap-2"
            onSubmit={(e) => {
              e.preventDefault();
              setTemp(Number(customC));
            }}
          >
            <span className="text-slate-600">Set current as</span>
            <input
              type="number"
              step="0.1"
              min={0}
              max={50}
              value={customC}
              onChange={(e) => setCustomC(e.target.value)}
              className="w-24 rounded-lg border border-slate-300 px-2.5 py-1.5 text-sm tabular-nums text-slate-900"
            />
            <span className="text-slate-600">°C</span>
            <Button type="submit" variant="primary" disabled={busy || !!blocked || !customC}>Set</Button>
          </form>
          <p className="mt-4 text-xs font-semibold tracking-wider text-slate-500">SAVED POINTS</p>
          {cPoints.length === 0 ? (
            <p className="mt-1 text-slate-400">None – using the raw sensor reading.</p>
          ) : (
            <ul className="mt-1 space-y-1">
              {cPoints.map((p) => (
                <li key={p.c} className="flex items-center justify-between rounded-lg bg-white px-3 py-1.5 ring-1 ring-slate-200">
                  <span className="tabular-nums">{p.c} °C = raw {p.raw.toFixed(2)} °C</span>
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => run(() => saveTempPoints(cPoints.filter((x) => x !== p)), `Deleted ${p.c} °C`)}
                    className="text-xs text-slate-400 hover:text-rose-600"
                  >
                    Delete
                  </button>
                </li>
              ))}
            </ul>
          )}
          {cPoints.length === 1 && <p className="mt-1 text-xs text-slate-500">1 point: a fixed offset is added to the raw reading.</p>}
        </>
      )}

      <div className="mt-4 border-t border-slate-100 pt-3">
        <Button
          variant="ghost"
          className="-ml-3"
          disabled={busy}
          onClick={() => run(() => resetCalibration(sensor), isTemp ? "Back to the raw sensor reading" : "Back to the default curve")}
        >
          Reset to default
        </Button>
      </div>
      {error && <p className="mt-2 text-rose-600">{error}</p>}
      {saved && <p className="mt-2 text-emerald-700">✓ {saved}</p>}
    </Modal>
  );
}
