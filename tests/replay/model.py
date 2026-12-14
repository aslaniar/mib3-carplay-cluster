#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""model.py -- a discrete-event twin of the sender's pipe, for controller design.

It consumes the same plan.jsonl the real harness replays, schedules datagrams at
their byte-proportional deadlines, and measures the same numbers measure.py
does. It is not the proof -- run_replay.sh is -- but it makes a gain sweep cheap
enough to actually do before burning real-time runs.

usage: model.py [--plan plan.jsonl] [--controller NAME] [--target 300]
                [--param name=value ...] [--seconds N]
"""
import heapq
import json
import os
import sys


HERE = os.path.dirname(os.path.abspath(__file__))


def option(name, default):
    if name in sys.argv:
        return type(default)(sys.argv[sys.argv.index(name) + 1])
    return default


def percentile(values, fraction):
    if not values:
        return 0
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, max(0, int(round(fraction * (len(ordered) - 1)))))]


class Pipe:
    def __init__(self, target_ms, spread=0.60, ceiling_bytes_per_ms=2000.0, high_ms=None):
        self.target = target_ms
        self.spread = spread
        self.ceiling = ceiling_bytes_per_ms
        self.high = high_ms if high_ms is not None else max(target_ms, 400.0)
        self.S = 0.0              # next slot start, ms
        self.pending = []         # heap of (deadline, arrival, bytes, seq)
        self.sequences = 0
        self.latency = []
        self.emitted = []
        self.catchups = 0
        self.catchup_ms = 0.0
        self.dropped = 0

    def depth(self, now):
        return max(0.0, self.S - now)

    def arrival(self, now, size, interval):
        slot = max(interval * self.spread, size / self.ceiling)
        if self.S == 0:
            start = now + self.target
        else:
            high = max(self.target, self.high)
            lag = max(0.0, self.S - now)
            if lag > high:
                shift = lag - high
                self.pending = [(max(now, d - shift), a, s, q) for (d, a, s, q) in self.pending]
                heapq.heapify(self.pending)
                self.S = max(now, self.S - shift)
                self.catchups += 1
                self.catchup_ms += shift
            start = max(now, self.S)
        total = max(1, size)
        done = 0
        first = True
        while done < total:
            chunk = min(1080, total - done)   # 6 TS packets per datagram
            low = done
            done += chunk
            middle = low + (done - low) / 2.0
            deadline = start + slot * (middle / total)
            heapq.heappush(self.pending, (deadline, now, chunk, self.sequences))
            self.sequences += 1
            first = False
        self.S = start + max(interval, slot)

    def release(self, now, until):
        while self.pending and self.pending[0][0] <= until:
            deadline, arrival, size, seq = heapq.heappop(self.pending)
            if deadline > now:
                now = deadline
            self.emitted.append(now)
            self.latency.append(now - arrival)


class Controller:
    def __init__(self, name, target, params):
        self.name = name
        self.target = target
        self.p = dict(interval=40.0, trim=0.0, integral=0.0, rate=25.0,
                      ewma=0.0, count=0, last_tick=None, last_arrivals=[],
                      burst=0.0, trim_int=0.0)
        self.p.update(params)
        self.base = 25.0
        self.interval = 40.0
        self.history = []

    def note_arrival(self, now):
        self.p["count"] += 1

    def tick(self, now, depth, pipe):
        last = self.p["last_tick"]
        self.p["last_tick"] = now
        if last is None:
            return self.interval
        dt = max(0.001, (now - last) / 1000.0)
        instant = self.p["count"] / dt
        self.p["count"] = 0
        alpha = self.p.get("alpha", 0.2)
        self.p["ewma"] = self.p["ewma"] * (1 - alpha) + instant * alpha if self.p["ewma"] else instant
        empty = len(pipe.pending) == 0

        if self.name == "none":
            rate = self.base
        elif self.name == "clamp":
            rate = self.base - 0.024 * (self.target - depth)
            rate = min(max(rate, self.base * 0.85), self.base * 1.15)
        elif self.name == "pi":
            if not empty:
                self.p["integral"] += (self.target - depth) * dt
                self.p["integral"] = min(max(self.p["integral"], -1500), 1500)
            rate = self.base - 0.024 * (self.target - depth) - 0.0072 * self.p["integral"]
            rate = min(max(rate, self.base * 0.5), self.base * 2.0)
        elif self.name == "estimate":
            # rate estimator is done outside (windowed count); phase P only.
            # A source slow-down is adopted fast: sending faster than the source
            # drains the buffer, and that is the failure the car paid for. A
            # source speed-up is left to the slow estimator (a burst is not a
            # rate change), because lagging a burst only costs depth, which the
            # budget drains.
            recent = self.p.get("recent", 0.0)
            if recent > 0 and recent < self.base * self.p.get("dropfrac", 0.8):
                self.p["drop_ticks"] = self.p.get("drop_ticks", 0) + 1
            else:
                self.p["drop_ticks"] = 0
            if self.p.get("drop_ticks", 0) >= int(self.p.get("dropticks", 10)):
                self.base = recent
                self.p["drop_ticks"] = 0
                self.p["reset_estimate"] = 1
            # The phase is filtered: correcting the burst cycle itself is what
            # makes the adopted interval swing, and the interval is the judder.
            dtau = self.p.get("dtau", 0.0)
            if dtau:
                avg = self.p.get("depth_avg", depth)
                alpha = min(1.0, dt / dtau)
                avg = avg * (1.0 - alpha) + depth * alpha
            else:
                avg = depth
            self.p["depth_avg"] = avg
            if self.p.get("gov", 0):
                # PHASE GOVERNOR: the count estimate can be biased; the phase
                # cannot. A sustained low phase means the base rate is too fast,
                # and a sustained high phase means it is too slow. Steps are slow
                # (2 s apart), small, and skipped while the pipe is empty, so a
                # hole cannot wind this up.
                if not empty:
                    if avg < self.target * 0.70:
                        self.p["low_ticks"] = self.p.get("low_ticks", 0) + 1
                    else:
                        self.p["low_ticks"] = 0
                    if avg > self.target * 1.30:
                        self.p["high_ticks"] = self.p.get("high_ticks", 0) + 1
                    else:
                        self.p["high_ticks"] = 0
                if self.p.get("low_ticks", 0) >= int(self.p.get("govticks", 20)):
                    self.base = max(1.0, self.base * self.p.get("govlow", 0.85))
                    self.p["low_ticks"] = 0
                    self.p["reset_estimate"] = 1
                elif self.p.get("high_ticks", 0) >= int(self.p.get("govticks", 20)):
                    self.base = self.base * self.p.get("govhigh", 1.10)
                    self.p["high_ticks"] = 0
                    self.p["reset_estimate"] = 1
            rate = self.base
            if not empty:
                err = (avg - self.target) / self.target
                dead = self.p.get("dead", 0.10)
                gain = self.p.get("gain", 0.5)
                limit = self.p.get("limit", 0.35)
                if abs(err) > dead:
                    err -= dead if err > 0 else -dead
                    rate *= 1.0 + min(max(gain * err, -limit), limit)
        else:
            raise SystemExit("unknown controller %s" % self.name)

        self.rate = min(max(rate, 1.0), 100.0)
        wanted = min(max(1000.0 / self.rate, 10.0), 125.0)
        slew = self.p.get("slew", 0.0)
        if slew and wanted > self.interval * (1.0 + slew):
            wanted = self.interval * (1.0 + slew)
        self.interval = wanted
        self.history.append((now, depth, self.interval, self.base))
        return self.interval


class SourceRate:
    """A sliding count window over arrival timestamps: the mean interval."""
    def __init__(self, window_ms=2000.0, name="window2"):
        self.window = window_ms
        self.times = []
        self.rate = 0.0

    def note(self, now):
        self.times.append(now)

    def update(self, now):
        cutoff = now - self.window
        left = 0
        while left < len(self.times) and self.times[left] < cutoff:
            left += 1
        if left:
            self.times = self.times[left:]
        span = min(self.window, max(250.0, now - (self.times[0] if self.times else now)))
        self.rate = len(self.times) / (span / 1000.0) if self.times else 0.0
        return self.rate

    def interval(self):
        if not self.rate:
            return 40.0
        return min(max(1000.0 / self.rate, 10.0), 125.0)


class MedianRate:
    """Three one-second counts: the median ignores a single hole.

    A 2 s window dips when a 500 ms pause lands in it; a genuine rate change
    lowers every bucket. The median tells those apart, which is what a slow-down
    detector needs."""
    def __init__(self, span_ms=1000.0, buckets=3):
        self.span = span_ms
        self.buckets = buckets
        self.times = []
        self.rate = 0.0

    def note(self, now):
        self.times.append(now)

    def update(self, now):
        self.times = [value for value in self.times if value >= now - self.span * self.buckets]
        counts = []
        for index in range(self.buckets):
            high = now - index * self.span
            low = high - self.span
            counts.append(sum(1 for value in self.times if low < value <= high))
        self.rate = sorted(counts)[len(counts) // 2] * (1000.0 / self.span)
        return self.rate


class LongEstimate:
    """A count window with hysteresis; `adopt` decides how it follows a change."""
    def __init__(self, window_ms=4000.0, adopt="direct", confirm=2, limit=0.4):
        self.window = window_ms
        self.adopt = adopt
        self.confirm = confirm
        self.limit = limit
        self.start = None
        self.count = 0
        self.estimate = 0
        self.band = 0
        self.interval = 40.0

    def note(self, now):
        if self.start is None:
            self.start = now
        self.count += 1

    def tick(self, now):
        if self.start is None:
            return self.interval
        window = now - self.start
        if window < self.window:
            return self.interval
        measured = window / max(1, self.count)
        if not self.estimate:
            self.estimate = measured
        else:
            low = self.estimate * 0.9
            high = self.estimate * 1.1
            if low <= measured <= high:
                self.band = 0
            else:
                self.band += 1
                large = abs(measured - self.estimate) / self.estimate > self.limit
                if self.band >= (1 if large else self.confirm):
                    if self.adopt == "direct":
                        self.estimate = measured
                    elif self.adopt == "half":
                        self.estimate = (self.estimate + measured) / 2.0
                    self.band = 0
        self.estimate = min(max(self.estimate, 10), 125)
        self.start = now
        self.count = 0
        self.interval = self.estimate
        return self.interval


def load_plan(path, limit_s=None):
    header = None
    records = []
    for line in open(path):
        item = json.loads(line)
        if item.get("kind") == "plan":
            header = item
        elif limit_s is None or item["t"] < limit_s * 1000:
            records.append(item)
    return header, records


def main():
    plan_path = option("--plan", os.path.join(HERE, "plan.jsonl"))
    controller = option("--controller", "estimate")
    target = option("--target", 300)
    limit = option("--seconds", 120)
    params = {}
    for index, value in enumerate(sys.argv):
        if value == "--param":
            key, _, raw = sys.argv[index + 1].partition("=")
            try:
                params[key] = float(raw)
            except ValueError:
                params[key] = raw

    header, records = load_plan(plan_path, limit)
    pipe = Pipe(target, high_ms=params.get("high", max(target, 400.0)))
    ctl = Controller(controller, target, params)
    window = SourceRate(window_ms=params.get("window", 2000.0))
    recent_window = MedianRate()
    slow = LongEstimate(window_ms=params.get("estwin", 4000.0),
                        adopt=params.get("adopt", "direct"),
                        confirm=int(params.get("confirm", 2)))

    arrivals = [r for r in records if r["kind"] == "au" and not r["drop"]]
    events = []
    for record in records:
        if record["kind"] == "au" and not record["drop"]:
            events.append((record["t"], 0, record))
    # control ticks
    end = records[-1]["t"]
    tick = 0.0
    while tick < end:
        events.append((tick, 1, None))
        tick += 100.0
    events.sort()

    now = 0.0
    gate = None
    for t, kind, record in events:
        pipe.release(now, t)
        now = t
        if kind == 0:
            if gate is None:
                gate = t
            window.note(t)
            window.update(t)
            recent_window.note(t)
            slow.note(t)
            ctl.note_arrival(t)
            interval = ctl.interval
            budget = params.get("budget", 0.0)
            if budget:
                depth = pipe.depth(t)
                if depth >= budget:
                    interval = 10.0
                elif depth + interval > budget:
                    interval = max(10.0, budget - depth)
            pipe.arrival(t, record["bytes"], interval)
        else:
            slow.tick(t)
            window.update(t)
            recent_window.update(t)
            if controller == "estimate":
                if params.get("est", "slide") == "long":
                    if not params.get("freeze", 0) or pipe.pending:
                        ctl.base = 1000.0 / slow.interval if slow.estimate else 25.0
                else:
                    if not params.get("freeze", 0) or pipe.pending:
                        ctl.base = 1000.0 / window.interval()
                ctl.p["recent"] = recent_window.rate if t > 6000 else 0.0
            else:
                ctl.base = 1000.0 / slow.interval if slow.estimate else 25.0
            depth = pipe.depth(t)
            ctl.tick(t, depth, pipe)
            if ctl.p.pop("reset_estimate", 0):
                slow.estimate = 1000.0 / ctl.base
                slow.start = t
                slow.count = 0
                slow.interval = slow.estimate
    pipe.release(now, end + 5000)

    depth_hist = [d for (stamp, d, _, _) in ctl.history if gate is not None and stamp >= gate + 3000]
    int_hist = [i for (stamp, _, i, _) in ctl.history if stamp >= gate + 3000]
    emitted = [t for t in pipe.emitted if gate is not None and t >= gate + 3000]
    lat = pipe.latency
    low, high = target * 0.8, target * 1.2
    in_band = sum(1 for d in depth_hist if low <= d <= high)
    gaps = [b - a for a, b in zip(emitted, emitted[1:])]
    peak = 0
    right = 0
    for left in range(len(emitted)):
        right = max(right, left)
        while right < len(emitted) and emitted[right] - emitted[left] <= 25:
            right += 1
        peak = max(peak, right - left)
    reversals = 0
    direction = 0
    extreme = int_hist[0] if int_hist else 0
    for value in int_hist[1:]:
        d = 1 if value > extreme + 4 else (-1 if value < extreme - 4 else 0)
        if d and direction and d != direction:
            reversals += 1
            extreme = value
        elif d:
            extreme = value
        direction = d or direction
    print("%-9s depth p5/p50/p95=%d/%d/%d in=%.0f%% range=%d-%d | interval p5/p50/p95=%d/%d/%d range=%d-%d rev=%d | lat p50/p95=%d/%d | gap max=%.0f >500=%d peak25=%d catchups=%d"
          % (controller, percentile(depth_hist, .05), percentile(depth_hist, .5),
             percentile(depth_hist, .95), 100 * in_band / max(1, len(depth_hist)),
             min(depth_hist) if depth_hist else 0, max(depth_hist) if depth_hist else 0,
             percentile(int_hist, .05), percentile(int_hist, .5), percentile(int_hist, .95),
             min(int_hist) if int_hist else 0, max(int_hist) if int_hist else 0, reversals,
             percentile(lat, .5), percentile(lat, .95),
             max(gaps) if gaps else 0, sum(1 for g in gaps if g > 500), peak, pipe.catchups))
    return 0


if __name__ == "__main__":
    sys.exit(main())
