"""Synthetic sensor history for readings/node1 in Firebase (training data for the AI).

    python synth_firebase.py              # write data/synthetic/part_*.json (nothing uploaded)
    python synth_firebase.py --delete     # write data/synthetic/delete_*.json (null for every synthetic key)

Then upload each file from dashboard/ (Firebase CLI, logged in):
    firebase database:update /readings/node1 ../AI/data/synthetic/part_00.json -f

Rows look like the gateway's (same fields) plus `synthetic: true` and `label` (0 normal, 1 abnormal).
Keys are real Firebase push ids built from `ts`, so they sort by time between real readings
(the dashboard reads readings/ by key). The random part comes from SEED, so --delete can
rebuild exactly the same keys later.
"""

import argparse
import json
import math
from datetime import datetime, timedelta, timezone
from pathlib import Path

import numpy as np

from data import SAFE_RANGES

SEED = 20261204
TZ = timezone(timedelta(hours=7))
START = datetime(2026, 12, 4, 0, 0, tzinfo=TZ)   # no real data from 12-04 to 12-06
DAYS = 3
STEP_S = 2                                       # one reading every 2 s, like the node
PART_ROWS = 10000                                # rows per upload file (~2.5 MB)
OUT = Path(__file__).parent / "data" / "synthetic"

PUSH_CHARS = "-0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz"


def push_id(ts_ms: int, rand: np.ndarray) -> str:
    head = ""
    for _ in range(8):
        head = PUSH_CHARS[ts_ms % 64] + head
        ts_ms //= 64
    return head + "".join(PUSH_CHARS[i] for i in rand)


# ---- Inverse of the node / gateway conversions, so the raw voltages are consistent ----
def ph_to_v(ph):   # node's default 3-point curve (sensor-node main.cpp)
    acid = 2.256 + (ph - 6.86) * (2.256 - 2.815) / (6.86 - 4.01)
    alk = 2.256 + (ph - 6.86) * (1.862 - 2.256) / (9.18 - 6.86)
    return np.where(ph <= 6.86, acid, alk)


def ntu_to_v(ntu):   # DFRobot: ntu = -1120.4 v^2 + 5742.3 v - 4352.9  (larger root)
    a, b, c = -1120.4, 5742.3, -4352.9 - ntu
    return (-b - np.sqrt(np.maximum(b * b - 4 * a * c, 0))) / (2 * a)


def tds_to_v(tds, temp):   # gateway voltageToTDS(), solved by bisection
    lo, hi = np.zeros_like(tds), np.full_like(tds, 3.3)
    for _ in range(40):
        mid = (lo + hi) / 2
        cv = mid / (1 + 0.02 * (temp - 25))
        val = (133.42 * cv**3 - 255.86 * cv**2 + 857.39 * cv) * 0.5
        lo, hi = np.where(val < tds, mid, lo), np.where(val < tds, hi, mid)
    return (lo + hi) / 2


def generate():
    rng = np.random.default_rng(SEED)
    n = DAYS * 86400 // STEP_S
    t = np.arange(n) * STEP_S                     # seconds from START
    hour = (t / 3600) % 24
    day = t / 86400

    # Normal behaviour: daily cycles, slow drift, sensor noise
    temp = 27.5 + 0.8 * np.sin((hour - 9) / 24 * 2 * math.pi) + rng.normal(0, 0.06, n)
    ph = 7.25 + 0.12 * np.sin((hour - 8) / 24 * 2 * math.pi) + rng.normal(0, 0.03, n)
    tds = 150 + 25 * day + rng.normal(0, 3, n)    # rises as water evaporates
    turb = 1300 + 150 * np.sin(day * 2 * math.pi * 3) + rng.normal(0, 40, n)   # uncalibrated: clear water ~1,100-1,500
    for fh in (8, 18):                            # feeding twice a day: a short cloudy bump
        for d in range(DAYS):
            k = (t - (d * 86400 + fh * 3600)) / 60
            turb += np.where(k >= 0, 250 * np.exp(-np.maximum(k, 0) / 20), 0)

    # Incidents (start hour from START, length in hours) - these produce the abnormal labels
    def ramp(start_h, hours, ramp_h=0.5):
        x = (t / 3600 - start_h)
        up = np.clip(x / ramp_h, 0, 1)
        down = np.clip((hours - x) / ramp_h, 0, 1)
        return np.minimum(up, down)

    temp += -5.5 * ramp(6, 4, 1.0)                # heater failure, night of day 1
    turb += 1200 * ramp(20, 3)                    # dirty water after overfeeding (> 2000)
    ph += -1.7 * ramp(31, 3)                      # pH crash (< 6)
    temp += 6.0 * ramp(38, 3, 1.0)                # overheating afternoon of day 2
    tds += 220 * ramp(50, 4)                      # TDS spike (wrong dosing)
    turb += 900 * ramp(57, 2)
    ph += 1.2 * ramp(57, 2)                       # pH too high
    water_change = t >= 62 * 3600                 # water change: TDS back down
    tds = np.where(water_change, tds - 70, tds)
    temp += -4.0 * ramp(66, 2, 0.5)               # cold water from the refill
    turb = np.maximum(turb, 0)
    tds = np.maximum(tds, 5)

    # Sensor faults: short dropouts (value missing, *_ok false), like the gateway uploads
    ok = {k: rng.random(n) > 0.003 for k in ("ph", "water_temp", "turbidity", "tds")}
    ok["turbidity"] &= ~((t >= 45 * 3600) & (t < 45 * 3600 + 600))   # 10 min unplugged

    vals = {"ph": ph, "water_temp": temp, "turbidity": turb, "tds": tds}
    bad = np.zeros(n, bool)
    for col, (lo, hi) in SAFE_RANGES.items():
        bad |= ok[col] & ((vals[col] < lo) | (vals[col] > hi))

    ph_v, turb_v, tds_v = ph_to_v(ph), ntu_to_v(np.minimum(turb, 3000)), tds_to_v(tds, temp)
    lost = np.cumsum(rng.random(n) < 0.002)
    start_ms = int(START.timestamp() * 1000)
    rand = rng.integers(0, 64, (n, 12))

    rows = {}
    for i in range(n):
        ts = start_ms + int(t[i]) * 1000 + int(rng.integers(0, 40))
        r = {"node": "node1", "seq": int(i + 1), "ts": ts, "synthetic": True, "label": int(bad[i]),
             "ph_v": round(float(ph_v[i]), 4), "turb_v": round(float(turb_v[i]), 4),
             "tds_v": round(float(tds_v[i]), 4),
             "temp_ok": bool(ok["water_temp"][i]), "ph_ok": bool(ok["ph"][i]),
             "turb_ok": bool(ok["turbidity"][i]), "tds_ok": bool(ok["tds"][i]),
             "rx": int(i + 1 - lost[i]), "lost": int(lost[i])}
        if ok["ph"][i]:         r["ph"] = round(float(ph[i]), 3)
        if ok["water_temp"][i]: r["water_temp"] = round(float(temp[i]), 3)
        if ok["turbidity"][i]:  r["turbidity"] = round(float(turb[i]), 2)
        if ok["tds"][i]:        r["tds"] = round(float(tds[i]), 2)
        rows[push_id(ts, rand[i])] = r
    return rows


def write_parts(rows: dict, prefix: str):
    OUT.mkdir(parents=True, exist_ok=True)
    for old in OUT.glob(f"{prefix}_*.json"):
        old.unlink()
    keys = list(rows)
    for p in range(0, len(keys), PART_ROWS):
        part = {k: rows[k] for k in keys[p:p + PART_ROWS]}
        (OUT / f"{prefix}_{p // PART_ROWS:02d}.json").write_text(json.dumps(part, separators=(",", ":")))
    return math.ceil(len(keys) / PART_ROWS)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--delete", action="store_true", help="write files that remove the synthetic rows")
    args = ap.parse_args()
    rows = generate()
    if args.delete:
        parts = write_parts({k: None for k in rows}, "delete")
        print(f"{len(rows)} keys -> {parts} delete_*.json files in {OUT}")
    else:
        parts = write_parts(rows, "part")
        labels = np.array([r["label"] for r in rows.values()])
        print(f"{len(rows)} rows, {labels.mean():.1%} abnormal -> {parts} part_*.json files in {OUT}")
