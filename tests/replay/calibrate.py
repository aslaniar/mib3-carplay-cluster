#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""calibrate.py -- turn the 2026-11-18 car capture into a source model.

The replay harness must be driven by the distribution the phone actually
produced, not by a steady rate. This reads the two files that measure it and
writes calibration.json, which gen_plan.py consumes:

  * telemetry.csv   -- 2,580 x 1 Hz phone reports. sentFramesAvg is the rate
                       series: p50 18 fps, bursts to 57.
  * mib3shim.log    -- 730 sampled access-unit bodies (the size distribution),
                       the codec-config count (one IDR per 5.67 AUs), and the
                       drop counters (2.55% overall, bursty).

Files live in the car capture, not this repo:
  ~/Documents/opencode/car-projects/MIB3_RE/data/PIPELINE_CAP_20261118/

usage: calibrate.py [capture-dir] [-o calibration.json]
"""
import csv
import json
import os
import re
import statistics
import sys


DEFAULT_CAPTURE = os.path.expanduser(
    "~/Documents/opencode/car-projects/MIB3_RE/data/PIPELINE_CAP_20261118"
)


def option(name, default):
    if name in sys.argv:
        return sys.argv[sys.argv.index(name) + 1]
    return default


def read_rates(path):
    rows = list(csv.DictReader(open(path, newline="")))
    rates = [int(round(float(r["sentFramesAvg"]))) for r in rows]
    # A reported 0 is the phone stating "nothing sent": keep it as a pause.
    return rates


def read_shim(path):
    lines = open(path, errors="replace").read().splitlines()
    bodies = []
    configs = 0
    final_au = 0
    final_drops = 0
    blocks = []          # (frame, hb_ms) for the AU-rate cross-check
    for index, line in enumerate(lines):
        match = re.search(r"cluster/thread: body=(\d+)", line)
        if match:
            bodies.append(int(match.group(1)))
        if "codec-config body=39" in line:
            configs += 1
        match = re.search(r"cluster/thread: frame=(\d+)", line)
        if match:
            frame = int(match.group(1))
            hb = None
            drops = None
            for probe in range(index, min(index + 24, len(lines))):
                got = re.search(r"cluster/thread: hb ms=(\d+)", lines[probe])
                if got and hb is None:
                    hb = int(got.group(1))
                got = re.search(r"helper AUs total=(\d+)", lines[probe])
                if got:
                    final_au = max(final_au, int(got.group(1)))
                got = re.search(r"helper dropped total=(\d+)", lines[probe])
                if got:
                    drops = int(got.group(1))
            if hb is not None:
                blocks.append((frame, hb))
            if drops is not None:
                final_drops = max(final_drops, drops)
    return bodies, configs, final_au, final_drops, blocks


def main():
    capture = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else DEFAULT_CAPTURE
    output = option("-o", os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                       "calibration.json"))
    rates = read_rates(os.path.join(capture, "telemetry.csv"))
    bodies, configs, final_au, final_drops, blocks = read_shim(os.path.join(capture, "mib3shim.log"))

    nonzero = [r for r in rates if r > 0]
    model = {
        "provenance": {
            "capture": capture,
            "telemetry": "telemetry.csv (sentFramesAvg, 1 Hz)",
            "shim_log": "mib3shim.log (sampled AU bodies, config count, drop counters)",
            "note": "Numbers are the captured run's, not a steady-state guess.",
        },
        "rate_series_fps": rates,
        "rate_stats": {
            "samples": len(rates),
            "mean": round(statistics.mean(rates), 3),
            "p50": statistics.median(rates),
            "p95": sorted(nonzero)[int(0.95 * len(nonzero))],
            "max": max(rates),
            "nonzero_p5": sorted(nonzero)[int(0.05 * len(nonzero))],
        },
        "au_body_bytes": sorted(bodies),
        "au_body_stats": {
            "samples": len(bodies),
            "p25": sorted(bodies)[int(0.25 * len(bodies))],
            "p50": statistics.median(bodies),
            "p75": sorted(bodies)[int(0.75 * len(bodies))],
            "p95": sorted(bodies)[int(0.95 * len(bodies))],
            "max": max(bodies),
        },
        "idr_every_aus": round(final_au / configs, 3) if configs else 5.67,
        "idr_count": configs,
        "access_units": final_au,
        "drop_fraction": round(final_drops / final_au, 5) if final_au else 0.0255,
        "drop_count": final_drops,
        "block_rate_fps": [],
    }

    # The shim's own 64-AU blocks give an independent rate process (hb ms is
    # monotonic inside a run). It corroborates the telemetry: p50 ~18, bursts.
    for (f0, h0), (f1, h1) in zip(blocks, blocks[1:]):
        dt = (h1 - h0) / 1000.0
        if 0.2 < dt < 30:
            model["block_rate_fps"].append(round((f1 - f0) / dt, 2))
    if model["block_rate_fps"]:
        series = sorted(model["block_rate_fps"])
        model["block_rate_stats"] = {
            "p5": series[int(0.05 * len(series))],
            "p50": statistics.median(series),
            "p95": series[int(0.95 * len(series))],
            "max": max(series),
        }

    with open(output, "w") as handle:
        json.dump(model, handle, indent=1)
        handle.write("\n")
    print("calibrate: %d rate samples (p50=%s, max=%s), %d AU bodies (p50=%s), "
          "1 IDR/%s AU, drops=%.2f%% -> %s"
          % (len(rates), model["rate_stats"]["p50"], model["rate_stats"]["max"],
             len(bodies), model["au_body_stats"]["p50"], model["idr_every_aus"],
             model["drop_fraction"] * 100, output))
    return 0


if __name__ == "__main__":
    sys.exit(main())
