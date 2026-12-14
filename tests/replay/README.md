# Offline replay harness — Path B sender

The sender's only input is a Unix socket, so the whole live chain can be driven
on a desk: a synthetic source plays the phone, the real sender re-muxes and
paces it, and a trace records every decision. No car, no SSH, no service.

This exists because the pipe rewrite was measured on the car twice and failed
twice (`e86665f2` could not refill; `be201b63` limit-cycled). A bench that only
says "pass" cannot tell you whether it is exercising the thing that broke. This
one is required to **reproduce both failures with the old control laws** before
its pass on the new one means anything.

## Quick start

```sh
tests/replay/run_replay.sh            # full matrix, ~15 min of real time
tests/replay/run_replay.sh --quick    # production + one failure check, ~6 min
```

Artifacts land in `tests/build/replay/`:

| file | what it is |
|---|---|
| `plan.<scenario>.jsonl` | the synthetic source (time, kind, bytes, IDR, drop) |
| `trace.<scenario>-v<n>.tsv` | the sender's event log: arrival, schedule, emission, control tick |
| `arrivals.<scenario>-v<n>.tsv` | when the feeder actually wrote each record |
| `metrics.<scenario>-v<n>.json` | everything `measure.py` computed |
| `report.<scenario>-v<n>.txt` | one line per run |
| `sender.<scenario>-v<n>.log` | the sender's own log |
| `full-matrix.log` | the last full run, verbatim |

The harness itself: `calibrate.py` (capture → `calibration.json`), `gen_plan.py`
(calibration → a seeded source plan), `replay.py` (real-time feeder over the
Unix socket), `measure.py` (trace → the numbers), `run_replay.sh` (the matrix),
and `model.py` (a discrete-event twin of the pipe used to tune gains cheaply —
not the proof; `run_replay.sh` is).

## The calibrated source

`calibrate.py` reads the committed 2026-11-18 capture (in
`car-projects/MIB3_RE/data/PIPELINE_CAP_20261118/`) and writes
`calibration.json`:

- **rate** — 2,580 one-second phone reports (`sentFramesAvg`): p50 18 fps,
  p95 27, max 57. The plan replays the series itself, second by second, so the
  rate changes are the capture's, not a synthetic ramp.
- **bursts** — frames leave in clumps of 1–9, 1.2–6 ms apart, then a cadence
  gap. This is what makes depth the wrong thing to hoard.
- **holes** — 380–590 ms between bursts, at the capture's own cadence: the
  sender's arrival log measured a >500 ms gap in 55% of 2-second windows over
  580 s — a hole every ~3.6–6 s. (An earlier revision of this plan fired holes
  every ~2 s and capped them at 470 ms; both were wrong in opposite
  directions, and together they hid a genuine starvation the car would have
  found.) The 600–840 ms static-map silences are a pause, not jitter, and are
  deliberately not buffered (`--hole-max` exists to report them; they are not
  pass/fail).
- **keyframes** — one codec-config record per 5.673 access units (8,121 configs
  / 46,068 AUs), so 16.7% of units are IDRs.
- **drops** — 2.55% overall, in storms: ~1.5 s at 55%, every ~33 s.

Sizes come from the 730 access-unit bodies the shim sampled. The IDR pool is
the top quartile; the mixture reproduces the measured overall p50 of 8.3 KB.

Everything is seeded (`--seed`, default 1); the same plan is byte-identical
across runs.

## Scenarios

| scenario | source | question it answers |
|---|---|---|
| `steady` | constant 23 fps active + calibrated bursts/holes/drops | Is the adopted interval stable, or is the loop limit-cycling? |
| `startup` | the capture's first 60 s: 57 → 18 fps step | Can the loop refill after a rate change, or does it sit at zero depth? |
| `bursty` | a real 120 s navigation window (start 600 s) | Depth, underrun, peak density on the source that actually broke it. |

## The four builds

One source, compiled with `-DPATHB_PACE_VARIANT=n`:

| variant | control law | expected |
|---|---|---|
| 0 | no rate feedback | depth collapses, catch-up churn, clumps |
| 1 | clamped proportional on depth | **refill failure** (the car's `e86665f2`) |
| 2 | PI on depth | **limit cycle** (the car's `be201b63`) |
| 3 | production | must pass steady and bursty |

Only 3 ships. 0–2 are reconstructions of the shapes the capture describes, not
the original binaries (those were never committed); their job is to fail in the
recorded way.

## What is measured

`measure.py` reads the sender's `--trace` log. Definitions:

- **depth** — `nextSlotStart − now`, the standing phase of the schedule in ms.
  This is the controller's state, not a frame count.
- **active depth** — depth at ticks where a picture arrived in the last 250 ms.
  During a phone silence the buffer is *supposed* to drain; counting that as a
  control error would hide the difference between a controller that holds its
  phase and one that never reaches it. **Pass/fail uses active depth.**
- **interval** — the adopted output interval (`paceIntervalMs`). Its p5–p95
  spread is the judder the eye reads.
- **latency** — `emission − arrival` at a unit's first datagram.
- **underrun** — a gap between emitted datagrams. The ECU falls back around
  0.5 s, so the max gap is the hard one.
- **peak/25 ms** — the most datagrams emitted inside any 25 ms window. The
  unit's own stream peaks at 61 on this interface; above that is denser than
  the reference and is what its ring drops on.
- **estimate bias** — the count estimate's interval vs the actual AU interval.
  A persistent bias is what the clamped build could not overcome.

The analysis window starts 3 s after the gate opens (the first IDR), so startup
pre-roll is not averaged in.

## The controller (variant 3)

Seven rules. Each one is the answer to a measured failure, not a preference:

1. **The rate comes from counted arrivals, not from depth.** Depth is a phase;
   it trims the rate but never sets it.
2. **An empty pipe is not a rate error.** While nothing is queued the rate is
   nominal and the trim is frozen. Slowing into a silence is what turned the
   next burst into an overshoot.
3. **A burst is drained by rate, not buffered.** A unit may not schedule the
   stream further ahead than the budget (bank + 50 ms, a latency cap); if it
   would, that unit gets a shorter slot. A release-time floor backs this up: no
   datagram leaves sooner than its own bytes at 2000 B/ms, so a stalled reader
   (a large AU arriving) costs latency but can never turn into a clump.
4. **The phase filter is asymmetric.** The source runs clump-then-silence. A
   symmetric filter lags high after a clump, the trim turns positive, and the
   wire pumps the buffer out into the hole that follows — measured as a 550 ms
   gap with 27 ms of buffer left. So the filter falls fast below the bank
   (τ=400 ms; a refill is ordered at once) and rises slowly above it (τ=2.5 s;
   a clump is the budget's business).
5. **The bank ratchets.** This is the organ the old queue sender had that the
   pipe rewrite dropped, restored: the car-proven build never let a wire gap
   exceed 278 ms across 580 s on a source whose silences ran to 670 ms, because
   its queue target grew on starvation. Each source hole (a silence past the
   cadence — ≥300 ms quiet) steps the bank +50 ms up to 600; ten seconds of
   calm steps it back down. Latency rides the source: 450 ms when it is clean,
   up to ~650 while it is being silenced — the same regime the proven build ran
   (its queue rode 10–12 frames).
6. **A deep drain gets a deep trim.** Below 40% of the bank the trim may slow
   the wire to ~0.3× nominal, closing the vulnerable window after a drain.
   The proven build's own emission cadence on the car was ~139 ms median, so a
   briefly slow wire is demonstrably tolerable; a fallback is not.
7. **A phase governor** — if the filtered depth sits below 70% (or above 130%)
   of the bank for two seconds, the base rate takes one small step and the
   count window restarts. A starved phase (under a fifth of the bank) steps
   25%. This removes a biased estimate without the wind-up that limit-cycled
   on the car. It never steps while the pipe is empty.
8. **The unknown is biased slow.** Until the first count window closes the
   opening pace is clamped to ≥50 ms, and a one-window "faster" reading of
   the source rate is never adopted without a second confirming window. Too
   slow costs depth, which the budget drains at the wire floor; too fast
   starves the wire, and nothing downstream repairs that.

The base bank (`--jit-ms`, default 450) is what the trim defends when the
source is clean; the ratchet carries it deeper while the source misbehaves.

## Results

From the last full matrix (`tests/build/replay/full-matrix.log`) — capture-faithful
source (holes 380–590 ms at the measured cadence, drop storms, IDR-heavy).
"bank" is the ratcheted target the trim defended; the band is ±20% of it.

| scenario | build | active depth p50 (bank) | interval p5–p95 (range) | underrun max | peak/25 ms | catch-ups |
|---|---|---|---|---|---|---|
| steady | 0 no feedback | 228 (450) | 50–50 (40–50) | 334 ms | 42 | 52 |
| steady | 1 clamped P | 369 (450) | 48–56 (47–59) | 253 ms | 38 | 230 |
| steady | 2 PI | 452 (450) | 61–86 (43–125) | 104 ms | **61** | **764** |
| steady | **3 production** | **514 (600)** | **50–55 (47–84)** | **143 ms** | **20** | **0** |
| startup | 0 no feedback | 98 (450) | 28–42 (28–59) | **537 ms** | 67 | 222 |
| startup | 1 clamped P | **180 (450)** | 33–47 (28–69) | 457 ms | 67 | 298 |
| startup | 2 PI | 430 (450) | 41–81 (29–125) | 306 ms | **84** | 807 |
| startup | **3 production** | **497 (600)** | **50–60 (39–88)** | **168 ms** | **22** | **~0** |
| bursty | 1 clamped P | 365 (450) | 48–62 (40–98) | **512 ms** | **86** | **846** |
| bursty | **3 production** | **512 (600)** | **47–61 (32–97)** | **418 ms** | **23** | **0** |

What the table says:

- **`1` reproduces `e86665f2`.** On the rate step it holds the phase at 180 ms,
  a third of the band floor — "could not refill against estimate bias" — with
  67-datagram clumps and 298 catch-ups visible.
- **`2` reproduces `be201b63`.** Even on a steady source its interval runs
  43–125 ms with 451 reversals and 764 catch-ups: the limit cycle. Its *mean*
  depth is in band, which is exactly how a limit cycle hides.
- **`0` is the control.** No rate feedback: the depth collapses to 98–228 ms and
  the startup rate step starves the wire outright (537 ms).
- **`3` is the only build with essentially zero catch-ups in every scenario**,
  a peak of 20–23 datagrams per 25 ms against the reference's 61, and a worst
  wire gap of 418 ms on the source the car actually produced.
- The bank ratchets to its 600 ms cap in every scenario here because every
  scenario contains the capture's holes; on a calm stretch it relaxes toward
  the 450 ms base. Latency rides the bank — the price of never starving on a
  source whose silences run to 590 ms.
- File-mode output is byte-identical for all four builds: the container is
  untouched by any of this.


## Limits

- It is not the ECU. It measures the wire the sender produces, not how the
  cluster decodes it. The 61-datagram bound is the only external number here.
- Payloads are structurally valid (start code, NAL type, filler that never
  forms a start code) but not real H.264; the muxer's byte path is proven
  separately by `tests/run_clusterstream_bench.sh` and the file-mode hash below.
- File mode is deterministic only with `--gap-ms 1 --fps 30` (wall-clock PTS is
  otherwise the input). `golden/file_mode.sha256` pins that output; every
  variant must reproduce it.
- The source's AU-level burst shape is inferred from the arrival-gap
  distribution; the record-level p95 in the capture is 70 ms, the plan's AU p95
  is ~190 ms, so the plan is deliberately harsher than the capture's average
  case.
