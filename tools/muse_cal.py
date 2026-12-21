#!/usr/bin/env python3
"""Fits sensor calibration curves from the bench logs and emits the commands.

The board stores coefficients and applies them; the fitting happens here, where
there is room to look at the residuals before anything is written to flash.

A calibration point is one log file in which a channel's probe and the reference
probe sat in the same bath. This tool takes the settled part at the end of each
file, pairs the channel's resistance with the reference temperature, fits
Steinhart-Hart over all the points, and prints the commands to send.

    python3 tools/muse_cal.py --channel rectal logs/A-ICE.jsonl logs/A-20.jsonl ...
    python3 tools/muse_cal.py --channel rectal --emit logs/A-*.jsonl | \
        python3 tools/muse_monitor.py -p COM3 --stdin-commands

The model is 1/T = a + b*ln(R) + c*ln(R)^3 with T in kelvin, which is linear in
the three coefficients, so the fit is ordinary least squares and needs no
external library.

Three or more points are required, since there are three coefficients. Four or
more is better: the extra point is what tells you the fit is good rather than
merely exact.
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import sys
from typing import Dict, List, Optional, Sequence, Tuple

# These must match ThermistorConfig in the firmware, or the resistance the PC
# fits against is not the resistance the board will compute.
ADC_FULL_SCALE = 16383
SERIES_OHM = 10000.0
RAW_MIN = 50
RAW_MAX = 16330

CHANNEL_FIELDS = {
    "plate": "plate",
    "rectal": "rectal",
    "coolant_in": "coolant_in",
    "coolant_out": "coolant_out",
}


def raw_to_resistance(raw: int) -> Optional[float]:
    """Mirror of rawToResistance() in the firmware. None means a fault code."""
    if raw < RAW_MIN or raw > RAW_MAX:
        return None
    fraction = raw / ADC_FULL_SCALE
    if fraction <= 0.0 or fraction >= 1.0:
        return None
    resistance = SERIES_OHM * (fraction / (1.0 - fraction))
    return resistance if resistance > 0.0 else None


def solve3(matrix: List[List[float]], rhs: List[float]) -> Optional[List[float]]:
    """Gaussian elimination with partial pivoting on a 3x3 system.

    The pivot test is relative to the size of the entries, not absolute. The
    normal equations here hold terms around ln(R)^6, so entries run to 1e6, and
    an absolute threshold would call a thoroughly singular system solvable and
    return coefficients built out of rounding error. Those coefficients would
    then be written to the board's flash.
    """
    scale = max((abs(value) for row in matrix for value in row), default=0.0)
    if scale == 0.0:
        return None
    tolerance = 1e-12 * scale
    a = [row[:] + [rhs[i]] for i, row in enumerate(matrix)]
    for col in range(3):
        pivot = max(range(col, 3), key=lambda r: abs(a[r][col]))
        if abs(a[pivot][col]) < tolerance:
            return None  # singular: the points do not pin the curve down
        a[col], a[pivot] = a[pivot], a[col]
        for row in range(3):
            if row == col:
                continue
            factor = a[row][col] / a[col][col]
            for k in range(col, 4):
                a[row][k] -= factor * a[col][k]
    return [a[i][3] / a[i][i] for i in range(3)]


def fit_steinhart(points: Sequence[Tuple[float, float]]) -> Optional[Dict[str, float]]:
    """points are (resistance_ohm, celsius). Returns the coefficients and residuals.

    Least squares through the normal equations. The design matrix is only three
    columns and the points are few, so the conditioning that would argue for QR
    does not arise here.
    """
    rows = []
    for resistance, celsius in points:
        if resistance is None or resistance <= 0.0:
            return None
        kelvin = celsius + 273.15
        if kelvin <= 0.0:
            return None
        ln_r = math.log(resistance)
        rows.append(([1.0, ln_r, ln_r ** 3], 1.0 / kelvin))
    if len(rows) < 3:
        return None

    ata = [[0.0] * 3 for _ in range(3)]
    atb = [0.0] * 3
    for design, y in rows:
        for i in range(3):
            atb[i] += design[i] * y
            for j in range(3):
                ata[i][j] += design[i] * design[j]

    coefficients = solve3(ata, atb)
    if coefficients is None:
        return None
    a, b, c = coefficients

    residuals = []
    for (resistance, celsius) in points:
        ln_r = math.log(resistance)
        inv_t = a + b * ln_r + c * ln_r ** 3
        if inv_t <= 0.0:
            return None
        residuals.append(1.0 / inv_t - 273.15 - celsius)

    rms = math.sqrt(sum(r * r for r in residuals) / len(residuals))
    return {
        "a": a,
        "b": b,
        "c": c,
        "rms_c": rms,
        "max_abs_c": max(abs(r) for r in residuals),
        "residuals_c": residuals,
    }


def read_point(path: pathlib.Path, channel: str, settle_s: float) -> Optional[Dict[str, object]]:
    """Takes the settled tail of one log file as a single calibration point.

    Readings the reference marked as warm-up are dropped: a 1524 that has just
    powered up answers 0.000 a few times, and those are not measurements.
    """
    field = CHANNEL_FIELDS[channel]
    reference: List[Tuple[float, float]] = []
    channel_raw: List[Tuple[float, int]] = []
    label = None

    with path.open(encoding="utf-8") as handle:
        for line in handle:
            line = line.strip()
            if not line:
                continue
            try:
                entry = json.loads(line)
            except json.JSONDecodeError:
                continue
            direction = entry.get("dir")
            if direction == "meta":
                label = (entry.get("meta") or {}).get("run_id")
            elif direction == "ref":
                reading = entry.get("reading") or {}
                if reading.get("warmup") or not reading.get("valid"):
                    continue
                reference.append((float(entry.get("host_time", 0.0)),
                                  float(reading["value"])))
            elif direction == "rx":
                parsed = entry.get("parsed") or {}
                if parsed.get("type") != "status":
                    continue
                if not parsed.get(f"{field}_valid"):
                    continue
                raw = parsed.get(f"{field}_raw")
                if isinstance(raw, int) and raw >= 0:
                    channel_raw.append((float(entry.get("host_time", 0.0)), raw))

    if not reference or not channel_raw:
        return None

    end = min(reference[-1][0], channel_raw[-1][0])
    start = end - settle_s
    ref_tail = [value for stamp, value in reference if stamp >= start]
    raw_tail = [value for stamp, value in channel_raw if stamp >= start]
    if not ref_tail or not raw_tail:
        return None

    mean_ref = sum(ref_tail) / len(ref_tail)
    mean_raw = sum(raw_tail) / len(raw_tail)
    resistance = raw_to_resistance(int(round(mean_raw)))
    if resistance is None:
        return None

    # The spread over the settled window is what says whether the point is any
    # good. A reference that is still moving means the bath has not settled; a
    # channel that is still moving means the same for the probe.
    ref_spread = max(ref_tail) - min(ref_tail)
    raw_spread = max(raw_tail) - min(raw_tail)

    return {
        "file": path.name,
        "label": label,
        "reference_c": mean_ref,
        "raw": mean_raw,
        "resistance_ohm": resistance,
        "reference_spread_c": ref_spread,
        "raw_spread": raw_spread,
        "samples": min(len(ref_tail), len(raw_tail)),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("logs", nargs="+", help="one jsonl log per calibration point")
    parser.add_argument("--channel", required=True, choices=sorted(CHANNEL_FIELDS),
                        help="which channel's probe sat in the bath")
    parser.add_argument("--settle", type=float, default=30.0,
                        help="seconds at the end of each file to average over")
    parser.add_argument("--margin", type=float, default=0.0,
                        help="widen the stored span by this many °C beyond the points")
    parser.add_argument("--label", help="label stored with the calibration, e.g. A-2026-12-21")
    parser.add_argument("--emit", action="store_true",
                        help="print the cal and calsave commands, one JSON object per line")
    parser.add_argument("--max-spread", type=float, default=0.05,
                        help="warn when a point's reference moved more than this during settling")
    args = parser.parse_args()

    points = []
    for name in args.logs:
        path = pathlib.Path(name)
        if not path.exists():
            print(f"Finner ikke {path}", file=sys.stderr)
            return 2
        point = read_point(path, args.channel, args.settle)
        if point is None:
            print(f"{path.name}: ingen brukbare par av referanse og {args.channel}",
                  file=sys.stderr)
            continue
        points.append(point)

    if len(points) < 3:
        print(f"Trenger minst 3 punkter for tre koeffisienter, fant {len(points)}.",
              file=sys.stderr)
        return 1

    points.sort(key=lambda p: p["reference_c"])

    if not args.emit:
        print(f"Kanal: {args.channel}, {len(points)} punkter, "
              f"snitt over siste {args.settle:.0f} s av hver fil.\n")
        print(f"{'fil':24} {'merke':10} {'ref °C':>9} {'rå':>8} {'ohm':>10} "
              f"{'ref-spenn':>10} {'rå-spenn':>9}")
        for p in points:
            print(f"{p['file'][:24]:24} {str(p['label'] or '')[:10]:10} "
                  f"{p['reference_c']:9.4f} {p['raw']:8.1f} {p['resistance_ohm']:10.1f} "
                  f"{p['reference_spread_c']:10.4f} {p['raw_spread']:9.1f}")
        unsettled = [p for p in points if p["reference_spread_c"] > args.max_spread]
        for p in unsettled:
            print(f"\nADVARSEL: {p['file']} beveget seg {p['reference_spread_c']:.4f} °C "
                  f"under de siste {args.settle:.0f} s. Badet hadde ikke satt seg.")

    fit = fit_steinhart([(p["resistance_ohm"], p["reference_c"]) for p in points])
    if fit is None:
        print("Tilpasningen gikk ikke opp. Punktene bestemmer ikke kurven.", file=sys.stderr)
        return 1

    t_min = points[0]["reference_c"] - args.margin
    t_max = points[-1]["reference_c"] + args.margin

    if not args.emit:
        print(f"\n1/T = a + b·ln(R) + c·ln(R)³")
        print(f"  a = {fit['a']:.9g}")
        print(f"  b = {fit['b']:.9g}")
        print(f"  c = {fit['c']:.9g}")
        print(f"\nRestavvik: rms {fit['rms_c'] * 1000:.1f} mK, "
              f"største {fit['max_abs_c'] * 1000:.1f} mK")
        for p, residual in zip(points, fit["residuals_c"]):
            print(f"  {p['reference_c']:8.3f} °C: {residual * 1000:+7.1f} mK")
        print(f"\nLagret område: {t_min:.3f} til {t_max:.3f} °C. "
              f"Utenfor dette rapporterer kortet måling ugyldig.")
        if len(points) == 3:
            print("Merk: med nøyaktig tre punkter går kurven gjennom alle tre, så "
                  "restavviket er null uansett hvor gode målingene er. Et fjerde "
                  "punkt er det som faktisk sier noe.")
        print("\nKommandoer (kjør igjen med --emit for bare disse linjene):")

    label = args.label or "cal"
    print(json.dumps({"cmd": "cal", "channel": args.channel, "enabled": True,
                      "a": float(f"{fit['a']:.9g}"), "b": float(f"{fit['b']:.9g}"),
                      "c": float(f"{fit['c']:.9g}"),
                      "min": round(t_min, 3), "max": round(t_max, 3)},
                     separators=(",", ":")))
    print(json.dumps({"cmd": "calsave", "label": label[:15]}, separators=(",", ":")))
    print(json.dumps({"cmd": "calget"}, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
