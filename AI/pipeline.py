"""Scikit-learn pipeline: impute -> |x - median| features -> scale -> LogisticRegression."""

import numpy as np
from sklearn.base import BaseEstimator, TransformerMixin
from sklearn.impute import SimpleImputer
from sklearn.linear_model import LogisticRegression
from sklearn.pipeline import Pipeline
from sklearn.preprocessing import StandardScaler

# Sensor fields written by the gateway to readings/node1 (see dashboard/SCHEMA.md).
DEFAULT_FEATURES = ["ph", "water_temp", "turbidity", "tds"]


class AbsDeviation(TransformerMixin, BaseEstimator):
    """Append |x - training median| for every column.

    pH and temperature are bad when too low *and* when too high; a linear model
    cannot learn that from the raw value, but it can from the distance to the middle.
    The median is learned in fit(), so single readings at predict time work too.
    """

    def fit(self, X, y=None):
        self.center_ = np.median(np.asarray(X, dtype=float), axis=0)
        return self

    def transform(self, X):
        X = np.asarray(X, dtype=float)
        return np.hstack([X, np.abs(X - self.center_)])


def feature_names(features: list[str], deviation: bool = True) -> list[str]:
    return list(features) + ([f"|{f}-median|" for f in features] if deviation else [])


def build_pipeline(C: float = 1.0, class_weight: str | None = "balanced",
                   max_iter: int = 1000, random_state: int = 42,
                   deviation: bool = True) -> Pipeline:
    """Missing sensors are omitted by the gateway, so impute with the median first."""
    steps = [("imputer", SimpleImputer(strategy="median"))]
    if deviation:
        steps.append(("deviation", AbsDeviation()))
    return Pipeline(steps + [
        ("scaler", StandardScaler()),
        ("clf", LogisticRegression(C=C, class_weight=class_weight,
                                   max_iter=max_iter, random_state=random_state)),
    ])


# Search space for GridSearchCV (keys use the "clf__" step prefix).
PARAM_GRID = {
    "clf__C": [0.01, 0.1, 1.0, 10.0, 100.0],
    "clf__class_weight": [None, "balanced"],
}
