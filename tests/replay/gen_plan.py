#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""gen_plan.py -- synthesize the phone's arrival plan from the calibrated capture.

Every record in the plan is one thing the shim would send over its Unix socket:
either a codec-config record (SPS/PPS, ahead of an IDR) or one access unit. The
timing, the size, the keyframe cadence and the drop bursts are all drawn from
calibration.json, deterministically for a given seed.

The shape that matters, and why it is not a steady rate:

  * bursts      -- frames leave in clumps of 2-9, 1.5-6 ms apart, then a pause.
                   The clump is what makes depth the wrong thing to buffer.
  * holes       -- every ~15 bursts the phone goes quiet for 320-570 ms, the
                   measured in-stream maximum. A 300 ms buffer cannot cover it,
                   which is why the refill policy matters.
  * IDR cadence -- one codec-config record per 5.673 AUs (the capture's 8,121
                   configs / 46,068 AUs), so 17.6% of units are keyframes.
  * drops       -- 2.55% overall, in storms: ~1.5 s at 55%, every ~33 s. This is
                   what makes the apparent source rate differ from the phone's.

usage: gen_plan.py [-o plan.jsonl] [--seconds 120] [--start 0] [--seed 1]
                   [--rate-scale 1.0] [--no-drops] [--json]
"""
import json
import os
import random
import sys


HERE = os.path.dirname(os.path.abspath(__file__))
CALIBRATION = os.path.join(HERE, "calibration.json")


def option(name, default):
    if name in sys.argv:
        return type(default)(sys.argv[sys.argv.index(name) + 1])
    return default


def flag(name):
    return name in sys.argv


def size_pool(bodies):
    """Split the measured AU sizes into keyframe and delta pools.

    The capture's 730 sampled bodies are the real mixture. IDR payloads are the
    top quartile; delta frames the rest. Mixture at 17.6% keyframes reproduces
    the measured overall p50 (8.3 KB)."""
    ordered = sorted(bodies)
    cut = ordered[int(0.75 * len(ordered))]
    return [value for value in ordered if value < cut], [value for value in ordered if value >= cut]


def main():
    model = json.load(open(CALIBRATION))
    output = option("-o", os.path.join(HERE, "plan.jsonl"))
    seconds = option("--seconds", 120)
    start = option("--start", 0)
    seed = option("--seed", 1)
    scale = option("--rate-scale", 1.0)
    fixed_rate = option("--rate", 0)
    # Defaults are the capture's own hole distribution: the 2026-11-18 sender
    # log measured a >500 ms inter-arrival gap in 55% of 2 s windows, with a
    # window-max p50 of 503 ms and p95 of 586 ms. The 600-840 ms static-map
    # silences are a pause, not jitter; they stay out of scope (the shim's
    # keyframe pump recovers them) and can be reported with --hole-max 840.
    hole_min = option("--hole-min", 380.0)
    hole_max = option("--hole-max", 590.0)
    holes_on = not flag("--no-holes")
    drops_on = not flag("--no-drops")

    rng = random.Random(seed)
    rates = model["rate_series_fps"][start:start + seconds]
    if fixed_rate:
        rates = [int(fixed_rate)] * seconds
    if not rates:
        print("gen_plan: window is empty")
        return 2
    normal_pool, idr_pool = size_pool(model["au_body_bytes"])
    idr_every = float(model["idr_every_aus"])

    records = []
    now_ms = 0.0
    keyframe_debt = 0.0
    bursts_until_hole = rng.randint(9, 18)
    storm_in = rng.uniform(20.0, 40.0)
    storm_left = 0.0
    sent = 0
    dropped = 0
    idrs = 0
    first = True

    def emit(kind, size, idr, drop):
        nonlocal now_ms, sent, dropped, idrs
        # The first unit must open the gate; force it to be a clean IDR.
        records.append({
            "t": round(now_ms, 3),
            "kind": kind,
            "bytes": int(size),
            "idr": int(idr),
            "drop": int(drop),
            "seq": 0 if drop else sent + 1,
        })
        if drop:
            dropped += 1
        else:
            sent += 1
        if idr:
            idrs += 1

    for second, rate in enumerate(rates):
        rate = max(1, int(round(rate * scale)))
        second_start = second * 1000.0
        if now_ms < second_start:
            now_ms = second_start
        remaining = rate
        guard = 0
        while remaining > 0 and guard < 1000:
            guard += 1
            period = rng.uniform(120.0, 210.0)
            count = max(1, int(round(rate * period / 1000.0)) + rng.choice((-1, 0, 0, 1)))
            count = min(count, remaining, 9)
            spacing = rng.uniform(1.2, 6.0)
            if count * spacing > period - 30:
                spacing = max(0.5, (period - 30) / count)

            for index in range(count):
                keyframe_debt += 1.0
                is_idr = 0
                if first or keyframe_debt >= idr_every:
                    is_idr = 1
                    keyframe_debt = 0.0
                size = rng.choice(idr_pool if is_idr else normal_pool)
                size = int(size * rng.uniform(0.85, 1.15))
                size = max(70, min(87240, size))

                in_storm = storm_left > 0
                drop = 0
                if drops_on and not first:
                    probability = 0.55 if in_storm else 0.001
                    drop = 1 if rng.random() < probability else 0

                if is_idr and not drop:
                    # The shim stamps the parameter sets as their own record.
                    emit("cfg", 36, 0, 0)
                emit("au", size, is_idr, drop)
                first = False
                now_ms += spacing
            remaining -= count
            # The gap to the next burst: normally the rest of the cadence, but a
            # hole REPLACES that gap rather than being added to it (adding was
            # producing 800 ms silences the phone never produced).
            gap = max(0.0, period - count * spacing)
            bursts_until_hole -= 1
            if holes_on and bursts_until_hole <= 0 and rate >= 12:
                gap = rng.uniform(hole_min, hole_max)
                # Capture-faithful cadence: the sender log shows a >500 ms gap
                # in 55% of 2 s windows over 580 s -- a hole every ~3.6-6 s, not
                # the every-~2 s an earlier revision of this plan used.
                bursts_until_hole = rng.randint(18, 36)
            now_ms += gap

        # The rate series is per second; the burst cadence follows from it. A
        # hole can overrun the second, which is the phone's behaviour too.
        storm_in -= 1.0
        if storm_left > 0:
            storm_left -= 1.0
        elif storm_in <= 0:
            storm_left = rng.uniform(1.3, 1.8)
            storm_in = rng.uniform(25.0, 41.0)

    duration = records[-1]["t"] / 1000.0
    total = len(records)
    au_records = sum(1 for r in records if r["kind"] == "au")
    dropped_au = sum(1 for r in records if r["kind"] == "au" and r["drop"])
    header = {
        "kind": "plan",
        "seed": seed,
        "seconds": seconds,
        "start": start,
        "rate_scale": scale,
        "records": total,
        "access_units": au_records,
        "idr_fraction": round(idrs / max(1, au_records), 4),
        "drop_fraction": round(dropped_au / max(1, au_records), 4),
        "duration_s": round(duration, 3),
        "mean_fps": round((au_records - dropped_au) / max(0.001, duration), 3),
        "hole_ms": [hole_min, hole_max],
        "calibration": {
            "rate_p50": model["rate_stats"]["p50"],
            "rate_max": model["rate_stats"]["max"],
            "au_body_p50": model["au_body_stats"]["p50"],
            "idr_every_aus": model["idr_every_aus"],
            "drop_fraction": model["drop_fraction"],
        },
    }

    with open(output, "w") as handle:
        handle.write(json.dumps(header, sort_keys=True) + "\n")
        for record in records:
            handle.write(json.dumps(record, sort_keys=True) + "\n")

    print("gen_plan: %d records, %d AUs, %.1fs, mean %.1f fps, IDR %.1f%%, drops %.2f%% -> %s"
          % (total, au_records, duration, header["mean_fps"],
             header["idr_fraction"] * 100, header["drop_fraction"] * 100, output))
    if flag("--json"):
        print(json.dumps(header, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
