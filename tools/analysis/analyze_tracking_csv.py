#!/usr/bin/env python3
"""
Analyze an astro-mount tracking CSV log.

The logger writes the columns documented in docs/pl/rejestracja_csv_sledzenia.md.
This script uses only the Python standard library so it can run on a minimal
observatory machine.

Usage:
    python3 tools/analysis/analyze_tracking_csv.py <tracking.csv>

It prints:
  - dataset metadata and logger-quality checks,
  - startup transient,
  - steady-state RA/Dec error statistics and robust drift,
  - axis-1 motion stalls (zero servo increment while tracking),
  - actual rate distribution,
  - periodic-error harmonics (PEC candidates).
"""

import csv
import math
import sys
from collections import Counter
from datetime import datetime

DEFAULT_CSV = "/mnt/f/tracking_target_ra5.3114_dec46.022_20261207_231805Z.csv"
PEC_WORM_PERIOD_S = 638.0


def read_rows(path):
    with open(path, newline="") as fh:
        reader = csv.reader(fh)
        header = next(reader)
        idx = {name: i for i, name in enumerate(header)}
        rows = [row for row in reader if len(row) == len(header)]
    return header, idx, rows


def fv(row, idx, name):
    try:
        return float(row[idx[name]])
    except (KeyError, ValueError):
        return float("nan")


def stats(name, values, unit=""):
    n = len(values)
    mean = sum(values) / n
    std = math.sqrt(sum((v - mean) ** 2 for v in values) / n)
    rms = math.sqrt(sum(v * v for v in values) / n)
    ordered = sorted(values)

    def pct(q):
        return ordered[min(n - 1, max(0, int(q * (n - 1))))]

    print(
        f"{name}: n={n} mean={mean:+.3f}{unit} std={std:.3f}{unit} "
        f"rms={rms:.3f}{unit} min={ordered[0]:+.3f} p5={pct(.05):+.3f} "
        f"p50={pct(.5):+.3f} p95={pct(.95):+.3f} max={ordered[-1]:+.3f}{unit}"
    )
    return mean, std, ordered


def linfit(xs, ys):
    n = len(xs)
    sx = sum(xs)
    sy = sum(ys)
    sxx = sum(x * x for x in xs)
    sxy = sum(xs[i] * ys[i] for i in range(n))
    den = n * sxx - sx * sx
    slope = (n * sxy - sx * sy) / den
    intercept = (sy - slope * sx) / n
    return slope, intercept


def moving_average(values, window):
    prefix = [0.0]
    for v in values:
        prefix.append(prefix[-1] + v)
    half = window // 2
    out = []
    for i in range(len(values)):
        a = max(0, i - half)
        b = min(len(values), i + half + 1)
        out.append((prefix[b] - prefix[a]) / (b - a))
    return out


def detect_zero_runs(servo_values, dt):
    runs = []
    i = 0
    n = len(servo_values)
    while i < n - 1:
        if servo_values[i + 1] == servo_values[i]:
            j = i + 1
            while j < n - 1 and servo_values[j + 1] == servo_values[j]:
                j += 1
            runs.append((i, j, (j - i) * dt))
            i = j
        else:
            i += 1
    return runs


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_CSV
    header, idx, rows = read_rows(path)
    n = len(rows)

    print("=" * 78)
    print("TRACKING CSV ANALYSIS")
    print("=" * 78)
    print(f"file: {path}")
    print(f"columns: {len(header)}")
    print(f"samples: {n}")

    timestamps = [
        datetime.strptime(row[idx["timestamp"]], "%Y-%m-%dT%H:%M:%SZ")
        for row in rows
    ]
    span = (timestamps[-1] - timestamps[0]).total_seconds()
    fs = (n - 1) / span
    dt = 1.0 / fs
    print(f"start: {timestamps[0].isoformat()}Z")
    print(f"end:   {timestamps[-1].isoformat()}Z")
    print(f"span:  {span:.3f} s = {span / 3600:.4f} h")
    print(f"mean sample interval: {dt:.6f} s ({fs:.4f} Hz)")

    seconds = Counter(int((t - timestamps[0]).total_seconds()) for t in timestamps)
    missing = [s for s in range(int(span) + 1) if s not in seconds]
    print(
        f"timestamp seconds: {len(seconds)}/{int(span) + 1}, "
        f"missing={len(missing)}"
    )

    for flag in ("tracking", "guiding", "slewing"):
        values = [int(fv(row, idx, flag)) for row in rows]
        print(f"{flag}: min={min(values)} max={max(values)} mean={sum(values) / n:.4f}")

    err_ra_col = [fv(row, idx, "tracking_error_ra_arcsec") for row in rows]
    err_dec_col = [fv(row, idx, "tracking_error_dec_arcsec") for row in rows]
    nonzero = sum(1 for a, b in zip(err_ra_col, err_dec_col) if a != 0.0 or b != 0.0)
    print(f"logger tracking_error_* nonzero rows: {nonzero} "
          f"({'OK' if nonzero else 'BUG: columns never populated'})")

    ra = [fv(row, idx, "mount_ra_hours") for row in rows]
    dec = [fv(row, idx, "mount_dec_deg") for row in rows]
    target_ra = [fv(row, idx, "target_ra_hours") for row in rows]
    target_dec = [fv(row, idx, "target_dec_deg") for row in rows]
    servo1 = [fv(row, idx, "servo_axis1_deg") for row in rows]
    actual_rate1 = [fv(row, idx, "actual_rate_axis1_dps") for row in rows]
    commanded_rate1 = [fv(row, idx, "commanded_rate_axis1_dps") for row in rows]

    cos_dec = math.cos(math.radians(target_dec[0]))

    def wrap_hours(delta):
        return (delta + 12.0) % 24.0 - 12.0

    ra_error = [
        wrap_hours(ra[i] - target_ra[i]) * 15.0 * 3600.0 * cos_dec
        for i in range(n)
    ]
    dec_error = [(dec[i] - target_dec[i]) * 3600.0 for i in range(n)]

    print("\n=== startup transient (60 s envelope) ===")
    envelope60 = moving_average(ra_error, max(1, int(60 * fs)))
    final_median = sorted(envelope60[int(5 * 3600 * fs):])[
        len(envelope60[int(5 * 3600 * fs):]) // 2
    ]
    settle = None
    hold = int(600 * fs)
    for i in range(0, n - hold, max(1, int(10 * fs))):
        if all(
            abs(envelope60[j] - final_median) <= 10.0
            for j in range(i, i + hold, max(1, int(5 * fs)))
        ):
            settle = i
            break
    print(f"final 60 s envelope median: {final_median:+.3f}\"")
    if settle is not None:
        print(f"settles within +/-10\" at t={settle / fs:.1f} s "
              f"({timestamps[settle].isoformat()}Z)")
    for minute in (0, 5, 10, 15, 30):
        i = min(n - 1, int(minute * 60 * fs))
        print(f"  {minute:3d} min: envelope={envelope60[i]:+8.3f}\" "
              f"raw={ra_error[i]:+8.3f}\"")

    print("\n=== axis-1 stalls (servo position unchanged) ===")
    runs = detect_zero_runs(servo1, dt)
    for threshold in (1.0, 2.0, 3.0, 5.0):
        selected = [r for r in runs if r[2] >= threshold]
        total = sum(r[2] for r in selected)
        print(
            f"  >= {threshold:3.1f} s: {len(selected):4d} events, "
            f"{total:8.1f} s total, {len(selected) / (span / 3600):6.1f}/h, "
            f"duty {100.0 * total / span:5.2f}%"
        )
    print("  top 20:")
    for a, b, duration in sorted(runs, key=lambda r: r[2], reverse=True)[:20]:
        delta_ra = (ra[b] - ra[a]) * 15.0 * 3600.0 * cos_dec
        print(
            f"    {timestamps[a].strftime('%H:%M:%S')} dur={duration:6.2f}s "
            f"RAerr {ra_error[a]:+7.2f}\" -> {ra_error[b]:+7.2f}\" "
            f"dRA={delta_ra:+7.2f}\""
        )

    stall_mask = [False] * n
    for a, b, duration in runs:
        if duration >= 1.0:
            lo = max(0, a - int(10 * fs))
            hi = min(n, b + int(10 * fs) + 1)
            for i in range(lo, hi):
                stall_mask[i] = True

    steady_start = int(600 * fs)
    steady = [i for i in range(steady_start, n) if not stall_mask[i]]
    print(f"\n=== steady state (first 10 min and stall windows removed) ===")
    print(f"selected samples: {len(steady)} ({100.0 * len(steady) / n:.1f}%)")
    if len(steady) < 100:
        print("not enough samples for steady-state analysis")
        return
    stats("RA error", [ra_error[i] for i in steady], " arcsec")
    stats("Dec error", [dec_error[i] for i in steady], " arcsec")

    # Robust drift from 10-minute medians (after the first 10 minutes).
    xs, ys_ra, ys_dec = [], [], []
    bin_s = 600
    b = 600
    while b < span:
        inds = [i for i in range(n) if b <= i / fs < b + bin_s]
        if inds:
            xs.append(b + bin_s / 2)
            ys_ra.append(sorted(ra_error[i] for i in inds)[len(inds) // 2])
            ys_dec.append(sorted(dec_error[i] for i in inds)[len(inds) // 2])
        b += bin_s
    if len(xs) > 2:
        slope_ra, _ = linfit(xs, ys_ra)
        slope_dec, _ = linfit(xs, ys_dec)
        print(f"robust RA drift:  {slope_ra * 3600:+.4f} arcsec/hour")
        print(f"robust Dec drift: {slope_dec * 3600:+.4f} arcsec/hour")

    # Percent inside bands around the mean.
    mean_ra = sum(ra_error[i] for i in steady) / len(steady)
    for limit in (5, 10, 15, 20):
        inside = sum(1 for i in steady if abs(ra_error[i] - mean_ra) <= limit)
        print(f"|RAerr-mean| <= {limit:2d}\": {100.0 * inside / len(steady):5.1f}%")

    print("\n=== actual axis-1 rate distribution ===")
    bands = [(-10, 0.1), (0.1, 0.5), (0.5, 1.0), (1.0, 1.4),
             (1.4, 1.6), (1.6, 1.8), (1.8, 2.2), (2.2, 10.0)]
    for lo, hi in bands:
        count = sum(1 for v in actual_rate1 if lo <= v < hi)
        print(f"  [{lo:4.1f},{hi:4.1f}) dps: {100.0 * count / n:5.1f}%")
    print(f"  commanded axis1: {commanded_rate1[0]:.6f} dps")

    print("\n=== periodic error (10 s low-pass, full session, detrended) ===")
    lowpass10 = moving_average(ra_error, max(1, int(10 * fs)))
    full_t = [i * dt for i in range(n)]
    slope, intercept = linfit(full_t, lowpass10)
    residual = [
        lowpass10[i] - (intercept + slope * full_t[i])
        for i in range(n)
    ]
    candidate_periods = [
        PEC_WORM_PERIOD_S, 566.0, 319.0, 208.0, 159.5, 106.0
    ]
    for period in candidate_periods:
        w = 2 * math.pi / period
        sc = sum(r * math.cos(w * t) for r, t in zip(residual, full_t))
        ss = sum(r * math.sin(w * t) for r, t in zip(residual, full_t))
        amplitude = 2 * math.sqrt(sc * sc + ss * ss) / len(residual)
        print(f"  period={period:8.2f} s  amplitude={amplitude:7.4f}\"")

    print("\nDone.")


if __name__ == "__main__":
    main()
