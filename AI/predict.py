"""Predict with a trained model.

Examples:
    python predict.py --ph 7.1 --water_temp 27 --turbidity 12 --tds 300
    python predict.py --data data/new_readings.csv --out predictions.csv
"""

import argparse
from pathlib import Path

import joblib
import pandas as pd

from data import load_csv, load_firebase_json

HERE = Path(__file__).parent


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--model", default=str(HERE / "models" / "logreg.joblib"))
    p.add_argument("--data", help="CSV or Firebase JSON export")
    p.add_argument("--out", help="write predictions CSV here")
    p.add_argument("--threshold", type=float, default=0.5)
    args, rest = p.parse_known_args()

    bundle = joblib.load(args.model)
    model, features = bundle["model"], bundle["features"]

    if args.data:
        df = load_firebase_json(args.data) if args.data.lower().endswith(".json") else load_csv(args.data)
    else:
        # Single reading from --<feature> flags; unset sensors become NaN and are imputed.
        fp = argparse.ArgumentParser()
        for f in features:
            fp.add_argument(f"--{f}", type=float)
        df = pd.DataFrame([vars(fp.parse_args(rest))], dtype=float)

    prob = model.predict_proba(df.reindex(columns=features))[:, 1]
    df["abnormal_prob"] = prob.round(4)
    df["abnormal"] = (prob >= args.threshold).astype(int)

    if args.out:
        df.to_csv(args.out, index=False)
        print(f"wrote {len(df)} rows to {args.out}")
    else:
        print(df.to_string(index=False))


if __name__ == "__main__":
    main()
