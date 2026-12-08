"""Loading training data: CSV, Firebase RTDB JSON export, or synthetic."""

import json
from pathlib import Path

import numpy as np
import pandas as pd

from pipeline import DEFAULT_FEATURES

# Safe ranges used to label synthetic data (and rows that have no label).
SAFE_RANGES = {
    "ph": (6.0, 8.0),
    "water_temp": (24.0, 32.0),
    "turbidity": (0.0, 2000.0), # uncalibrated sensor: clear water reads ~1,100-1,800
    "tds": (5.0, 300.0),        # ppm
}


def rule_label(df: pd.DataFrame) -> pd.Series:
    """1 = abnormal (any sensor outside its safe range), 0 = normal."""
    bad = pd.Series(False, index=df.index)
    for col, (lo, hi) in SAFE_RANGES.items():
        if col in df:
            bad |= (df[col] < lo) | (df[col] > hi)
    return bad.astype(int)


def load_csv(path: str | Path) -> pd.DataFrame:
    return pd.read_csv(path)


def load_firebase_json(path: str | Path, node: str = "node1") -> pd.DataFrame:
    """Read an RTDB export. Accepts the whole DB, the `readings` object, or `readings/<node>`."""
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    if "readings" in data:
        data = data["readings"]
    if node in data:
        data = data[node]
    df = pd.DataFrame.from_dict(data, orient="index")
    if "ts" in df:
        df = df.sort_values("ts").reset_index(drop=True)
    return df


def make_synthetic(n: int = 2000, abnormal_frac: float = 0.25, seed: int = 42) -> pd.DataFrame:
    """Fake sensor readings for trying the pipeline before real data exists."""
    rng = np.random.default_rng(seed)
    df = pd.DataFrame({
        "ph": rng.normal(7.2, 0.25, n),
        "water_temp": rng.normal(27.0, 1.0, n),
        "turbidity": rng.gamma(2.0, 8.0, n),
        "tds": rng.normal(280, 50, n),
    })
    # Push a fraction of rows out of range on one random sensor.
    idx = rng.choice(n, int(n * abnormal_frac), replace=False)
    shifts = {"ph": (-1.5, 1.5), "water_temp": (-5, 5), "turbidity": (60, 120), "tds": (300, 500)}
    for i in idx:
        col = rng.choice(DEFAULT_FEATURES)
        lo, hi = shifts[col]
        df.loc[i, col] += rng.uniform(lo, hi) if col in ("turbidity", "tds") else rng.choice([lo, hi])
    # Sensor dropouts, like the gateway omitting a missing sensor.
    mask = rng.random(df.shape) < 0.02
    df = df.mask(mask)
    df["label"] = rule_label(df.fillna(df.median()))
    return df


def load_data(path: str | None, target: str, node: str = "node1") -> pd.DataFrame:
    if path is None:
        return make_synthetic()
    p = Path(path)
    df = load_firebase_json(p, node) if p.suffix.lower() == ".json" else load_csv(p)
    if target not in df:
        print(f"[data] no '{target}' column, labelling with SAFE_RANGES rules")
        df[target] = rule_label(df)
    return df
