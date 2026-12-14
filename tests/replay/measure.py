#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""measure.py -- turn the sender's --trace log into the numbers the harness judges.

Definitions, stated once because they are the whole argument:

  depth       nextSlotStart - now. The standing phase of the schedule, in ms.
  interval    the controller's adopted output interval, in ms.
  latency     now - the unit's arrival, sampled at its first datagram.
  underrun    a gap between two emitted datagrams. The ECU falls back after
              ~0.5 s without a complete unit, so max gap is the hard one.
  peak/25ms   the most datagrams emitted inside any 25 ms window. The unit's own
              stream peaks at 61 on this interface; above that is denser than
              the reference and is what the receiver's ring drops on.

The analysis window starts `--warmup` ms after the gate opens (the first IDR),
so startup pre-roll is reported separately rather than averaged in.

usage: measure.py --trace trace.tsv [--target 300] [--warmup 3000]
                  [--arrivals arrivals.tsv] [--json out.json] [--label name]
"""
import json
import os
import statistics
import sys


def option(name, default):
    if name in sys.argv:
        return type(default)(sys.argv[sys.argv.index(name) + 1])
    return default


def percentile(values, fraction):
    if not values:
        return 0
    ordered = sorted(values)
    index = min(len(ordered) - 1, max(0, int(round(fraction * (len(ordered) - 1)))))
    return ordered[index]


def parse_trace(path):
    events = {"A": [], "U": [], "E": [], "P": [], "C": [], "G": []}
    for line in open(path, errors="replace"):
        parts = line.rstrip("\n").split("\t")
        if parts and parts[0] in events:
            events[parts[0]].append(parts[1:])
    return events


def main():
    trace_path = option("--trace", "")
    target = option("--target", 300)
    warmup = option("--warmup", 3000)
    label = option("--label", os.path.basename(trace_path))
    json_path = option("--json", "")
    if not trace_path:
        print(__doc__)
        return 2

    events = parse_trace(trace_path)
    if not events["P"] or not events["E"]:
        print("measure: %s has no P/E events (was --trace set?)" % trace_path)
        return 2

    gate_ns = int(events["G"][0][0]) if events["G"] else int(events["P"][0][0]) * 1000000
    window_ns = gate_ns + warmup * 1000000

    depth = [int(value[1]) for value in events["P"] if int(value[0]) * 1000000 >= window_ns]
    intervals = [int(value[2]) for value in events["P"] if int(value[0]) * 1000000 >= window_ns]
    estimates = [int(value[3]) for value in events["P"] if int(value[0]) * 1000000 >= window_ns]
    arrivals_rate = [int(value[7]) for value in events["P"] if int(value[0]) * 1000000 >= window_ns]
    # The ratcheted bank (v3's trace carries it): the target the trim actually
    # defended, which is the honest band to judge the phase against.
    banks = [int(value[9]) for value in events["P"]
             if len(value) > 9 and int(value[0]) * 1000000 >= window_ns]
    if banks:
        effective_target = percentile(banks, 0.50)
    else:
        effective_target = target

    emitted = [(int(value[0]), int(value[1]), int(value[5])) for value in events["E"]
               if int(value[0]) >= window_ns]
    emit_ns = [value[0] for value in emitted]
    latencies = [value[2] for value in emitted]

    if not depth or len(emit_ns) < 10:
        print("measure: %s window is too short" % trace_path)
        return 2

    gap_low = int(effective_target * 0.8)
    gap_high = int(effective_target * 1.2)
    in_band = sum(1 for value in depth if gap_low <= value <= gap_high)
    tick_ms = 100

    # Active depth: the phase that belongs to the controller, not the drain a
    # phone silence causes. A tick is active when a picture arrived in the last
    # 250 ms; during a 300-470 ms hole the buffer is *supposed* to empty, and
    # counting that as a control error would hide the difference between a
    # controller that holds its phase and one that never reaches it.
    import bisect
    arrival_ms = sorted(int(value[0]) / 1e6 for value in events["A"]
                        if len(value) > 4 and value[4] == "1")
    active_depth = []
    if arrival_ms:
        for event in events["P"]:
            stamp = int(event[0])
            if stamp * 1000000 < window_ns:
                continue
            index = bisect.bisect_right(arrival_ms, stamp)
            if index and stamp - arrival_ms[index - 1] <= 250:
                active_depth.append(int(event[1]))
    if not active_depth:
        active_depth = depth
    active_in_band = sum(1 for value in active_depth if gap_low <= value <= gap_high)
    band_low, band_high = gap_low, gap_high

    longest_below_ms = 0
    longest_above_ms = 0
    run_start = None
    for index, value in enumerate(depth):
        if value < band_low:
            if run_start is None:
                run_start = index
            longest_below_ms = max(longest_below_ms, (index - run_start + 1) * tick_ms)
        else:
            run_start = None
    run_start = None
    for index, value in enumerate(depth):
        if value > band_high:
            if run_start is None:
                run_start = index
            longest_above_ms = max(longest_above_ms, (index - run_start + 1) * tick_ms)
        else:
            run_start = None

    gaps_ms = [(b - a) / 1000000.0 for a, b in zip(emit_ns, emit_ns[1:])]
    underruns = {
        "max_ms": round(max(gaps_ms) if gaps_ms else 0, 2),
        "over_500ms": sum(1 for gap in gaps_ms if gap >= 500),
        "over_200ms": sum(1 for gap in gaps_ms if gap >= 200),
        "over_100ms": sum(1 for gap in gaps_ms if gap >= 100),
        "total_over_100ms": round(sum(gap for gap in gaps_ms if gap >= 100), 1),
    }

    # Peak datagrams in any 25 ms window (two pointers; emit times sorted).
    peak = 0
    right = 0
    for left in range(len(emit_ns)):
        if right < left:
            right = left
        while right < len(emit_ns) and emit_ns[right] - emit_ns[left] <= 25_000_000:
            right += 1
        peak = max(peak, right - left)

    # Limit-cycle signature: interval reversing direction with real amplitude.
    reversals = 0
    last_direction = 0
    last_extreme = intervals[0] if intervals else 0
    for value in intervals[1:]:
        direction = 0
        if value > last_extreme + 4:
            direction = 1
        elif value < last_extreme - 4:
            direction = -1
        if direction and last_direction and direction != last_direction:
            reversals += 1
            last_extreme = value
        elif direction:
            last_extreme = value
        last_direction = direction or last_direction

    catchups = [value for value in events["C"] if len(value) > 1 and value[1] == "catchup"]
    drops = [value for value in events["C"] if len(value) > 1 and value[1] == "drop"]
    arrival_events = events["A"]
    idr_count = sum(1 for value in arrival_events if len(value) > 3 and value[3] == "1")

    actual_interval = 0.0
    vcl_events = [value for value in arrival_events if len(value) > 4 and value[4] == "1"]
    if len(vcl_events) > 1:
        first_ns = min(int(value[0]) for value in vcl_events)
        last_ns = max(int(value[0]) for value in vcl_events)
        span_s = (last_ns - first_ns) / 1e9
        if span_s > 0:
            actual_interval = span_s * 1000.0 / (len(vcl_events) - 1)
    estimate_bias = 0.0
    if estimates and actual_interval:
        estimate_bias = (statistics.median(estimates) - actual_interval) / actual_interval * 100.0

    depth_min = min(depth)
    depth_max = max(depth)
    interval_min = min(intervals)
    interval_max = max(intervals)

    metrics = {
        "label": label,
        "window_s": round((emit_ns[-1] - window_ns) / 1e9, 2) if emit_ns else 0,
        "target_ms": target,
        "effective_target_ms": effective_target,
        "bank_ms": {
            "p50": percentile(banks, 0.50) if banks else 0,
            "max": max(banks) if banks else 0,
        },
        "band_ms": [band_low, band_high],
        "depth_ms": {
            "p5": percentile(depth, 0.05), "p50": percentile(depth, 0.50),
            "p95": percentile(depth, 0.95), "min": depth_min, "max": depth_max,
            "active_p50": percentile(active_depth, 0.50),
            "active_p5": percentile(active_depth, 0.05),
            "active_p95": percentile(active_depth, 0.95),
            "active_in_band_pct": round(100.0 * active_in_band / len(active_depth), 1),
            "in_band_pct": round(100.0 * in_band / len(depth), 1),
            "zero_pct": round(100.0 * sum(1 for value in depth if value <= 10) / len(depth), 1),
            "longest_below_band_ms": longest_below_ms,
            "longest_above_band_ms": longest_above_ms,
        },
        "interval_ms": {
            "p5": percentile(intervals, 0.05), "p50": percentile(intervals, 0.50),
            "p95": percentile(intervals, 0.95), "min": interval_min, "max": interval_max,
            "reversals": reversals,
        },
        "latency_ms": {
            "p50": percentile(latencies, 0.50), "p95": percentile(latencies, 0.95),
            "max": max(latencies) if latencies else 0,
        },
        "underrun": underruns,
        "peak_datagrams_25ms": peak,
        "catchups": len(catchups),
        "catchup_shift_ms": sum(int(value[2]) for value in catchups if len(value) > 2),
        "sender_drops": len(drops),
        "arrivals": len(arrival_events),
        "arrival_fps": round(1000.0 / actual_interval, 2) if actual_interval else 0,
        "idr_fraction": round(idr_count / len(arrival_events), 3) if arrival_events else 0,
        "estimate_ms_median": statistics.median(estimates) if estimates else 0,
        "actual_interval_ms": round(actual_interval, 2),
        "estimate_bias_pct": round(estimate_bias, 2),
        "arrival_rate_fps_p95": percentile(arrivals_rate, 0.95) if arrivals_rate else 0,
    }

    verdict = {
        "depth_p50_in_band": band_low <= metrics["depth_ms"]["active_p50"] <= band_high,
        "depth_in_band_pct": metrics["depth_ms"]["active_in_band_pct"],
        "underrun_below_ecu_fallback": underruns["max_ms"] < 500,
        "peak_under_61": peak < 61,
    }
    # The two failures the car already paid for. These are *diagnoses*, not pass
    # criteria: a build that shows them is rejected by the harness on sight.
    interval_spread = metrics["interval_ms"]["p95"] - metrics["interval_ms"]["p5"]
    diagnosis = {
        "refill_failure": metrics["depth_ms"]["active_p50"] < band_low
                           and metrics["depth_ms"]["active_in_band_pct"] < 60,
        "limit_cycle": interval_spread >= 20 and reversals >= 10
                       and (depth_max - depth_min) >= 250,
    }
    metrics["verdict"] = verdict
    metrics["diagnosis"] = diagnosis

    print("%-10s depth p5/p50/p95=%d/%d/%d (active p50=%d in %.0f%%) ms "
          "(band %d-%d of bank %d, in %.0f%%, zero %.0f%%) "
          "interval p5/p50/p95=%d/%d/%d (range %d-%d, rev %d) "
          "lat p50/p95/max=%d/%d/%d | underrun max=%.0fms >500=%d "
          "peak/25ms=%d catchup=%d/%dms est-bias=%+.1f%%"
          % (label, metrics["depth_ms"]["p5"], metrics["depth_ms"]["p50"],
             metrics["depth_ms"]["p95"], metrics["depth_ms"]["active_p50"],
             metrics["depth_ms"]["active_in_band_pct"],
             band_low, band_high, effective_target,
             metrics["depth_ms"]["in_band_pct"], metrics["depth_ms"]["zero_pct"],
             metrics["interval_ms"]["p5"], metrics["interval_ms"]["p50"],
             metrics["interval_ms"]["p95"], interval_min, interval_max, reversals,
             metrics["latency_ms"]["p50"], metrics["latency_ms"]["p95"],
             metrics["latency_ms"]["max"], underruns["max_ms"], underruns["over_500ms"],
             peak, len(catchups), metrics["catchup_shift_ms"], estimate_bias))
    print("%-10s verdict %s  diagnosis %s"
          % ("", json.dumps(verdict, sort_keys=True), json.dumps(diagnosis, sort_keys=True)))

    if json_path:
        with open(json_path, "w") as handle:
            json.dump(metrics, handle, indent=1, sort_keys=True)
            handle.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
