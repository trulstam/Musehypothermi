"""Curve fitting and log reading in tools/muse_cal.py.

Run: python3 tests/test_muse_cal.py
"""

from __future__ import annotations

import json
import math
import pathlib
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import muse_cal  # noqa: E402

# A 10 k thermistor with beta 3988, as Steinhart-Hart coefficients.
TRUE_A = 1.1279e-3
TRUE_B = 2.3429e-4
TRUE_C = 8.7298e-8


def resistance_at(celsius: float) -> float:
    """Inverse of the model, so a test can ask for a resistance at a temperature."""
    target = 1.0 / (celsius + 273.15)
    low, high = 100.0, 1.0e6
    for _ in range(200):
        mid = math.sqrt(low * high)
        ln_r = math.log(mid)
        value = TRUE_A + TRUE_B * ln_r + TRUE_C * ln_r ** 3
        if value > target:  # more resistance means colder
            high = mid
        else:
            low = mid
    return math.sqrt(low * high)


def raw_at(celsius: float) -> int:
    resistance = resistance_at(celsius)
    fraction = resistance / (resistance + muse_cal.SERIES_OHM)
    return int(round(fraction * muse_cal.ADC_FULL_SCALE))


def write_log(path: pathlib.Path, celsius: float, run_id: str, *,
              warmup_value: float | None = None, samples: int = 40,
              channel: str = "rectal") -> None:
    raw = raw_at(celsius)
    with path.open("w", encoding="utf-8") as handle:
        handle.write(json.dumps({"host_time": 1000.0, "dir": "meta",
                                 "meta": {"run_id": run_id}}) + "\n")
        if warmup_value is not None:
            # What a just-powered 1524 sends: a few 0.000 before real values.
            handle.write(json.dumps({
                "host_time": 1000.5, "dir": "ref", "source": "fluke1524",
                "reading": {"valid": True, "value": warmup_value, "channel": 1,
                            "warmup": True, "host_time": 1000.5}}) + "\n")
        for i in range(samples):
            stamp = 1001.0 + i
            handle.write(json.dumps({
                "host_time": stamp, "dir": "ref", "source": "fluke1524",
                "reading": {"valid": True, "value": celsius, "channel": 1,
                            "host_time": stamp}}) + "\n")
            handle.write(json.dumps({
                "host_time": stamp, "dir": "rx",
                "line": "...",
                "parsed": {"type": "status", f"{channel}_valid": True,
                           f"{channel}_raw": raw}}) + "\n")


def check(failures, condition, message):
    if not condition:
        print(f"FAIL {message}")
        failures.append(message)


def main() -> int:
    failures = []

    # The resistance helper has to agree with the model, or every other check
    # here is measuring the helper rather than the fit.
    ln_r = math.log(resistance_at(25.0))
    model_t = 1.0 / (TRUE_A + TRUE_B * ln_r + TRUE_C * ln_r ** 3) - 273.15
    check(failures, abs(model_t - 25.0) < 1e-3, f"the helper inverts the model ({model_t})")

    # Four exact points must recover the coefficients they came from.
    points = [(resistance_at(t), t) for t in (0.0, 15.0, 30.0, 45.0)]
    fit = muse_cal.fit_steinhart(points)
    check(failures, fit is not None, "four points fit")
    if fit:
        for name, true_value in (("a", TRUE_A), ("b", TRUE_B), ("c", TRUE_C)):
            rel = abs(fit[name] - true_value) / abs(true_value)
            check(failures, rel < 1e-3,
                  f"coefficient {name} is recovered ({fit[name]:.6g} vs {true_value:.6g})")
        check(failures, fit["rms_c"] < 1e-3, f"exact points leave no residual ({fit['rms_c']})")

    # Two points cannot pin down three coefficients. They are refused twice
    # over: by the explicit count, and by the rank of the normal equations.
    check(failures, muse_cal.fit_steinhart(points[:2]) is None,
          "two points are refused rather than fitted")

    # A repeated point leaves the system singular: it must be refused, not
    # solved with whatever the pivoting happens to produce.
    repeated = [(resistance_at(20.0), 20.0)] * 3
    check(failures, muse_cal.fit_steinhart(repeated) is None,
          "three identical points are refused")

    # Noise must show up in the residuals rather than being absorbed silently.
    noisy = [(resistance_at(t), t + offset) for t, offset in
             ((0.0, 0.05), (15.0, -0.05), (30.0, 0.05), (45.0, -0.05))]
    noisy_fit = muse_cal.fit_steinhart(noisy)
    check(failures, noisy_fit is not None and noisy_fit["rms_c"] > 0.01,
          "scatter in the points shows up as residual")

    # The resistance conversion must mirror the firmware, including its faults.
    check(failures, muse_cal.raw_to_resistance(0) is None, "a zero code is a fault")
    check(failures, muse_cal.raw_to_resistance(16383) is None, "full scale is a fault")
    half = muse_cal.raw_to_resistance(8191)
    check(failures, half is not None and abs(half - muse_cal.SERIES_OHM) < 5.0,
          f"half scale is one series resistance ({half})")

    # Reading a log: the settled tail is averaged and the warm-up dropped.
    with tempfile.TemporaryDirectory() as tmp:
        directory = pathlib.Path(tmp)
        ice = directory / "A-ICE.jsonl"
        write_log(ice, 0.0, "A-ICE", warmup_value=0.0)
        point = muse_cal.read_point(ice, "rectal", settle_s=30.0)
        check(failures, point is not None, "a log yields a point")
        if point:
            check(failures, abs(point["reference_c"]) < 1e-9,
                  f"the reference mean is right ({point['reference_c']})")
            check(failures, point["label"] == "A-ICE", "the run id is picked up")
            check(failures, point["reference_spread_c"] == 0.0,
                  "a steady reference shows no spread")
            check(failures, abs(point["resistance_ohm"] - resistance_at(0.0)) < 50.0,
                  "the resistance matches the code that was logged")

        # A warm-up value far from the real one must not move the mean. If it
        # leaked in, the mean of 40 zeroes plus one 12.3 would be about 0.3.
        poisoned = directory / "A-ICE-warm.jsonl"
        write_log(poisoned, 0.0, "A-ICE", warmup_value=12.3)
        warm_point = muse_cal.read_point(poisoned, "rectal", settle_s=3600.0)
        check(failures, warm_point is not None and abs(warm_point["reference_c"]) < 1e-9,
              f"warm-up readings are excluded even when the window covers them "
              f"({warm_point['reference_c'] if warm_point else None})")

        # A log for another channel yields nothing for this one, rather than a
        # point built from whatever field happened to be there.
        plate_log = directory / "plate.jsonl"
        write_log(plate_log, 20.0, "B1", channel="plate")
        check(failures, muse_cal.read_point(plate_log, "rectal", 30.0) is None,
              "a log without the asked-for channel yields no point")
        check(failures, muse_cal.read_point(plate_log, "plate", 30.0) is not None,
              "and the channel it does have still works")

        # An invalid channel reading must not become a point. The raw code here
        # is a perfectly plausible one, so only the validity flag can reject it:
        # a fault code like 0 would be caught by the resistance conversion
        # instead, and the flag would go untested.
        broken = directory / "broken.jsonl"
        with broken.open("w", encoding="utf-8") as handle:
            handle.write(json.dumps({"host_time": 1.0, "dir": "ref", "source": "fluke1524",
                                     "reading": {"valid": True, "value": 0.0}}) + "\n")
            handle.write(json.dumps({"host_time": 1.0, "dir": "rx",
                                     "parsed": {"type": "status", "rectal_valid": False,
                                                "rectal_raw": 8000}}) + "\n")
        check(failures, muse_cal.read_point(broken, "rectal", 30.0) is None,
              "a channel reading flagged invalid yields no point")

    print(f"{'FAILED' if failures else 'OK'}: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
