"""Train a Logistic Regression classifier on aquarium sensor data.

Examples:
    python train.py                              # synthetic data
    python train.py --data data/readings.csv     # CSV with a 'label' column
    python train.py --data data/export.json      # Firebase RTDB export
    python train.py --data data/readings.csv --no-search --C 0.5
"""

import argparse
import json
from datetime import datetime
from pathlib import Path

import joblib
from sklearn.metrics import classification_report, confusion_matrix, roc_auc_score
from sklearn.model_selection import GridSearchCV, StratifiedKFold, train_test_split

from data import load_data
from pipeline import DEFAULT_FEATURES, PARAM_GRID, build_pipeline, feature_names

HERE = Path(__file__).parent


def parse_args():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--data", help="CSV or Firebase JSON export; omit for synthetic data")
    p.add_argument("--node", default="node1", help="node id inside a Firebase export")
    p.add_argument("--target", default="label", help="label column (0/1)")
    p.add_argument("--features", nargs="+", default=DEFAULT_FEATURES)
    p.add_argument("--test-size", type=float, default=0.2)
    p.add_argument("--C", type=float, default=1.0, help="used with --no-search")
    p.add_argument("--no-search", action="store_true", help="skip GridSearchCV")
    p.add_argument("--no-deviation", action="store_true", help="raw features only (no |x - median|)")
    p.add_argument("--time-split", action="store_true",
                   help="test on the latest rows (by ts) instead of a random split; fairer for 2 s readings")
    p.add_argument("--cv", type=int, default=5)
    p.add_argument("--seed", type=int, default=42)
    p.add_argument("--out", default=str(HERE / "models"))
    return p.parse_args()


def main():
    args = parse_args()
    df = load_data(args.data, args.target, args.node)

    missing = [f for f in args.features if f not in df]
    if missing:
        raise SystemExit(f"missing feature columns: {missing}")

    df = df.dropna(subset=[args.target])
    X, y = df[args.features], df[args.target].astype(int)
    print(f"[data] {len(df)} rows, class balance: {y.value_counts().to_dict()}")

    if args.time_split:
        if "ts" not in df:
            raise SystemExit("--time-split needs a 'ts' column")
        order = df["ts"].argsort().to_numpy()
        cut = int(len(df) * (1 - args.test_size))
        train_idx, test_idx = order[:cut], order[cut:]
        X_train, X_test, y_train, y_test = X.iloc[train_idx], X.iloc[test_idx], y.iloc[train_idx], y.iloc[test_idx]
        print(f"[split] time: train {len(X_train)} oldest rows, test {len(X_test)} newest")
    else:
        X_train, X_test, y_train, y_test = train_test_split(
            X, y, test_size=args.test_size, stratify=y, random_state=args.seed)

    if args.no_search:
        model = build_pipeline(C=args.C, random_state=args.seed, deviation=not args.no_deviation).fit(X_train, y_train)
        best_params = {"clf__C": args.C}
    else:
        search = GridSearchCV(
            build_pipeline(random_state=args.seed, deviation=not args.no_deviation), PARAM_GRID, scoring="f1",
            cv=StratifiedKFold(args.cv, shuffle=True, random_state=args.seed), n_jobs=-1)
        search.fit(X_train, y_train)
        model, best_params = search.best_estimator_, search.best_params_
        print(f"[cv] best params {best_params}, F1 {search.best_score_:.3f}")

    y_pred = model.predict(X_test)
    y_prob = model.predict_proba(X_test)[:, 1]
    report = classification_report(y_test, y_pred, output_dict=True)
    print(classification_report(y_test, y_pred))
    print("confusion matrix:\n", confusion_matrix(y_test, y_pred))
    auc = roc_auc_score(y_test, y_prob)
    print(f"ROC AUC: {auc:.3f}")

    clf = model.named_steps["clf"]
    coefs = dict(zip(feature_names(args.features, not args.no_deviation), clf.coef_[0].round(4).tolist()))
    print("coefficients (scaled features):", coefs)

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    joblib.dump({"model": model, "features": args.features}, out / "logreg.joblib")
    metrics = {
        "trained_at": datetime.now().isoformat(timespec="seconds"),
        "data": args.data or "synthetic",
        "rows": len(df),
        "features": args.features,
        "best_params": best_params,
        "roc_auc": auc,
        "report": report,
        "coefficients": coefs,
        "intercept": float(clf.intercept_[0]),
    }
    (out / "metrics.json").write_text(json.dumps(metrics, indent=2, default=str), encoding="utf-8")
    print(f"[save] {out / 'logreg.joblib'}")


if __name__ == "__main__":
    main()
