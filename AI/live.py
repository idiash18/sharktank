"""PC fallback: run the trained model on the newest readings and write ai/status.

The gateway now runs the model itself (E7, firmware/gateway-node/src/gateway/ai.cpp) and
writes ai/status - only use this when the gateway runs older firmware, never both at once.

    python live.py              # every 30 s until Ctrl+C
    python live.py --once       # one check, then exit
    python live.py --interval 60 --window 30

Uses the Firebase CLI you are logged into (run from any folder; it works in ../dashboard,
where firebase.json is). ai/status = {updated, anomaly, summary, abnormal_share, window, model}
(see dashboard/SCHEMA.md); the dashboard's status card shows `summary` and, when `anomaly`
is true, "AI found unusual readings".
"""

import argparse
import json
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

import joblib
import numpy as np
import pandas as pd

HERE = Path(__file__).parent
DASHBOARD = HERE.parent / "dashboard"
FIREBASE = "firebase.cmd" if sys.platform == "win32" else "firebase"
NAMES = {"ph": "pH", "water_temp": "temperature", "turbidity": "turbidity", "tds": "TDS"}


def firebase(*args: str) -> str:
    out = subprocess.run([FIREBASE, *args], cwd=DASHBOARD, capture_output=True, text=True,
                         encoding="utf-8", timeout=60)
    if out.returncode != 0:
        raise RuntimeError(out.stderr.strip() or out.stdout.strip())
    return out.stdout


def latest_readings(node: str, n: int) -> pd.DataFrame:
    raw = json.loads(firebase("database:get", f"/readings/{node}", "--order-by-key", "--limit-to-last", str(n)) or "null")
    df = pd.DataFrame.from_dict(raw or {}, orient="index")
    return df.sort_values("ts") if "ts" in df else df


def main_causes(model, features, X: pd.DataFrame, top: int = 2) -> list[str]:
    """Features that push the window's median reading most toward 'abnormal'."""
    x = X.median().to_frame().T
    steps = dict(model.steps)
    z = x.to_numpy(float)
    for name in ("imputer", "deviation", "scaler"):
        if name in steps:
            z = steps[name].transform(pd.DataFrame(z, columns=x.columns) if name == "imputer" else z)
    contrib = (steps["clf"].coef_[0] * z[0])
    n = len(features)
    per_feature = contrib[:n] + (contrib[n:2 * n] if len(contrib) >= 2 * n else 0)
    order = np.argsort(per_feature)[::-1]
    return [NAMES.get(features[i], features[i]) for i in order[:top] if per_feature[i] > 0]


def check(bundle, node: str, window: int, share_alarm: float) -> dict:
    model, features = bundle["model"], bundle["features"]
    df = latest_readings(node, window)
    if df.empty:
        return {"anomaly": False, "summary": "AI has no readings to check yet."}
    X = df.reindex(columns=features).astype(float)
    prob = model.predict_proba(X)[:, 1]
    share = float((prob >= 0.5).mean())
    anomaly = share >= share_alarm
    if anomaly:
        causes = main_causes(model, features, X)
        why = f" (mostly {' and '.join(causes)})" if causes else ""
        summary = f"AI: {round(share * 100)}% of the last {len(df)} readings look unusual{why}."
    else:
        summary = f"AI found no unusual pattern in the last {len(df)} readings."
    return {"anomaly": anomaly, "summary": summary, "abnormal_share": round(share, 3), "window": len(df)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--model", default=str(HERE / "models" / "logreg.joblib"))
    p.add_argument("--node", default="node1")
    p.add_argument("--window", type=int, default=30, help="newest readings to check (30 = ~1 min at 2 s)")
    p.add_argument("--share", type=float, default=0.5, help="anomaly when this share of the window is abnormal")
    p.add_argument("--interval", type=int, default=30, help="seconds between checks")
    p.add_argument("--once", action="store_true")
    args = p.parse_args()

    bundle = joblib.load(args.model)
    while True:
        try:
            status = check(bundle, args.node, args.window, args.share)
            status.update({"updated": {".sv": "timestamp"}, "model": "logreg"})
            firebase("database:set", "/ai/status", "--data", json.dumps(status), "-f")
            print(f"{datetime.now():%H:%M:%S} anomaly={status['anomaly']} {status['summary']}")
        except Exception as e:   # network / CLI hiccup: try again next round
            print(f"{datetime.now():%H:%M:%S} failed: {e}")
        if args.once:
            break
        time.sleep(args.interval)


if __name__ == "__main__":
    main()
