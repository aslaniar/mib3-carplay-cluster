# Path B pacing and timing

Why the sender shapes the phone's stream before it reaches the cluster, and how
the current implementation does it. Every interval below was measured; the code
carries the constants and a one-line reason, this file carries the evidence.

## The problem: the phone does not send a stream

Captured from a real phone session over 41 s:

- 226 frames 16 ms apart, then 53 frames stamped inside a single millisecond;
- 99 stalls longer than 34 ms;
- holes of 600-840 ms whenever the map was static;
- overall 17.15 fps, cadence stray 83% at p95, fourteen silences of 350-490 ms in
  a 20 s window.

The unit's own `multi-screen-server` has none of this: it re-encodes the Weston
surface on a ~100 ms clock for as long as it is up, and MHI2 writes to a MOST
isochronous channel. Both guarantee the receiver is never starved and never
clumped. The ECU is built for that stream.

The failure mode is not lost frames. A passive tap on the wire measured it
lossless while the picture was visibly broken: the receiver was being handed
pictures in clumps. One 192 KB access unit left as 144 datagrams inside a 25 ms
window against the unit's own peak of 61 on the same interface, and the receiver's
finite ring buffer drops on that overshoot, after which the decoder paints garbage
over the macroblocks whose bits were lost.

## The model: every unit gets a slot

A unit is muxed **the moment it arrives**, and every datagram is given a deadline
inside that unit's slot:

    slotStart  = max(now, nextSlotStart)
    slotLength = max(interval * spread%, unitBytes / rateCeiling)
    deadline(i) = slotStart + slotLength * (payloadBytesThroughDatagram(i) / unitBytes)
    nextSlotStart = slotStart + max(interval, slotLength)

There is **one buffer**, and it is a schedule rather than a queue. Depth is simply
how far ahead `nextSlotStart` runs; nothing tries to hold it at a value.

Four properties fall out of that shape:

- **Units cannot interleave.** Slots are monotone, so a unit's datagrams are
  always appended after the previous unit's. The old implementation needed an
  explicit "one unit in flight" rule and a drain path to enforce this; here it is
  a consequence of the ordering.
- **No clump inside a unit.** The deadline is byte-proportional, at the midpoint
  of the datagram's byte range, so spacing follows payload actually delivered
  rather than a packet count.
- **The rate ceiling is a slot length, not a check.** A unit whose bytes could not
  leave that fast gets a longer slot, so the ceiling cannot be violated by a late
  frame. The ceiling is 2000 bytes/ms, deliberately below the unit's own peak of
  2782 bytes/ms: a catch-up may be fast, never faster than the stream this ECU
  already renders.
- **Catch-up is a shift, not a dump.** If the schedule runs further ahead than
  the latency allowance, every pending deadline is pulled forward by the same
  amount. Spacing is preserved exactly, so the wire gets faster without getting
  denser — which is the whole difference between catching up and clumping.

The **start depth** (`--jit-ms`, default 300 ms) delays the first slot so the
phone's first hole does not starve the wire immediately. After that it is a
standing depth: the schedule is advanced by the phone's interval, so if the source
and the estimate agree, depth stays where it started.

`--no-jit` sets the depth to zero and writes every datagram immediately: the
unspaced control the benches compare against, unchanged in meaning.

## The interval estimate

The schedule advances by the phone's **long-run** interval, measured by counting
arrivals over a one-second window. Not by averaging gaps: a mean is dominated by
the many short ones and ignores the few holes, which measured 65 ms while the
stream truly sustained 74.6 ms. Releasing 15% too fast drained the buffer and
starved the wire.

The adopted interval moves only when it must. Inside ±10% it is left alone;
outside that band the new value has to hold for two windows and is then blended,
so it cannot jump. Cost: up to ~2 s to follow a genuine rate change. Deliberate —
the interval is what the eye reads as judder, and a transient is not a rate change.

Until the first window closes the interval is unknown, so the schedule uses a
40 ms fallback rather than leaving the opening frames unpaced.

## The media clock stays independent of the schedule

The timeline stamped into the container advances by a **constant step per unit**,
calibrated from an EWMA of arrival intervals and slewed against wall time. It is
deliberately *not* derived from the slot schedule; unifying the two is a later
change, and it would put the pacing schedule into the decoder's PTS.

Three earlier schemes failed on the wire, and the reasons still govern:

- **wall-clock deltas** put a jump in the timeline at every phone silence — five
  jumps of 162-382 ms in five seconds, against a unit stream whose largest step is
  103 ms. The PCR rides every unit and equals the PTS, so a jump is a PCR
  discontinuity, and a demuxer that resynchronises restarts its decode pipeline.
- **a clamp** bounded the jumps without removing them: consecutive units got 990,
  1440, 4500, 5040, 9000 ticks while the frames arrived every ~32 ms. The unit's
  own stream is a fixed-rate encoder: 9000 ticks for every unit.
- **a 100 ms ceiling** was a rate limit in disguise. It meant that below 10 AU/s
  the media clock advanced slower than real time and could never catch up: a live
  capture showed the PES clock advancing 8.82 s over 9.80 s of wall time — a
  stream permanently running at 0.90x. The ceiling is now a sanity bound (1 s) and
  a slew correction keeps the integrated media time tracking wall time: at most
  ±10% per unit, rebased instead of raced when the error exceeds 2 s.

## How deep, and why not deeper

Depth is the dominant latency term: every frame in the schedule is a frame the
driver sees late, and nothing downstream can take that delay out again.

The only outside number for "how late is acceptable" is Apple's CarPlay
requirement (WWDC 2016, session 722): **less than 140 ms from touch input to
display update**, for the *whole* chain — the touch on the head unit, the phone's
re-render, its encode, Wi-Fi or USB, and the car's decode.

It is not this sender's budget: this stage sits downstream of that chain, and the
cluster is a mirror rather than a touch surface. But the comparison is still the
useful one, because it exposes a structural fact rather than a tuning choice:

- the phone's worst in-stream hole is **486 ms** (about nine units at 17 fps), and
  its bursts run to **53 frames inside a single millisecond**;
- a buffer deep enough never to starve on that source must therefore be deeper
  than Apple's entire end-to-end allowance, before this stage has done anything.

So no amount of tuning makes a re-muxing sender meet that envelope. Preserving the
phone's timing *is* the latency cost. The industry resolves it the other way: the
head unit decodes, renders locally and re-encodes against its own clock, so the
phone's jitter never reaches the display link. That is the media-clock-provider
pattern of IEEE 1722/AVB, and it is what the unit's own sender does with its fixed
~100 ms clock.

Path B deliberately skips those stages, so the buffer has to absorb the jitter the
architecture chose to keep. The default 300 ms start depth covers most holes, not
the worst; the catch-up allowance (`LATENCY_CAP_MS`, 400 ms, or the start depth if
that is larger) bounds how far the schedule may run ahead. Less depth means
underruns during holes; more means latency. The static-map silences of 600-840 ms
are deliberately *not* buffered: they are a pause, not jitter, and the recovery
path is the shim's 500 ms keyframe pump.

This is a number to sweep, not a defect to fix, and it needs a car session. What
would change it structurally is not a smaller buffer but a different architecture.

## What the previous implementation did, and why it was replaced

Kept here because the measurements behind it are still the reason the current
model looks the way it does. The old sender kept a **queue of whole frames** and
controlled release with a **depth setpoint**: a target depth (2-10 frames), a
±20% deadband, growth on a starved tick, shrinking after four seconds of calm, a
pre-roll, and a latency cap that overrode the interval when the oldest frame was
older than 400 ms. A separate backlog guard dropped frames when the shim's socket
held more than 512 KB.

Each piece answered a real measurement — the deadband because depths of 9, 10 and
11 produced three different intervals in three consecutive frames; the latency cap
because a zoom put latency at 1.5 s; the guard because a burst knocked the cluster
into its placeholder. But they formed two coupled feedback loops on one output, so
every fix needed a filter to stop the loops fighting.

The pipe replaces the setpoint with geometry: if the source and the estimate agree,
depth does not move; if the schedule falls behind, it is pulled forward in one
operation. The backlog guard is subsumed — the schedule cannot run further ahead
than the latency allowance — and a frame is refused only when the pipe is full,
which is counted and reported.

## Wire facts that are not pacing

These were discovered while chasing pacing problems but are properties of what
this ECU decodes. They are settled and must not be "simplified" away.

- **Idle fill was measured and refuted.** With pacing and fill the wire had zero
  gaps over 150 ms and 429 byte-identical repeats, and the cluster still fell back
  after ~0.5 s — while a repeat re-uses `frame_num`, which a strict decoder
  latches as an error. The real starvation was incomplete units at the datagram
  boundary. Recovery is the shim's 500 ms keyframe pump.
- **The sequence header rides only IDRs**, or when it genuinely changed. With a
  header in front of every frame the cluster decoded the opening IDR and then
  never updated the picture: the map grid froze for one to two minutes.
- **The start gate** holds everything until the sequence header and an IDR are
  both in hand; the ECU's map app does not retry within an acquisition it cannot
  decode. The gate re-arms per connection but not on a transient reconnect, and
  it is reset when the sender has fallen behind.

## The rate loop (2026-11-17/18)

The pipe's geometry says how a unit is spread, not how fast units are admitted.
That gap is what the two car builds fell into. The production loop:

- **The rate comes from counted arrivals, not from depth.** Depth is a phase; it
  trims the rate within ±45% but never sets it. An empty pipe freezes the trim:
  a silence is not a rate error, and slowing into one is what turned the next
  burst into an overshoot.
- **A burst is drained by rate, not buffered.** A unit may not schedule the
  stream further ahead than the budget; if it would, that unit gets a shorter
  slot. The schedule never grows into a queue, and the datagrams inside the slot
  stay spaced. A release-time floor (no datagram sooner than its own bytes at
  2000 B/ms) means a stalled reader costs latency, never density.
- **The phase filter is asymmetric.** This source runs clump-then-silence: a
  burst lifts depth, then a 380–590 ms hole follows it. A symmetric filter lags
  high after the burst, the trim turns positive, and the wire pumps the buffer
  out INTO the hole that is about to starve it — measured on the desk as a
  550 ms gap with 27 ms of buffer left. So the filter falls fast below the
  bank (a refill is ordered at once) and rises slowly above it (a burst is the
  budget's business, not the trim's).
- **The bank ratchets.** The organ the old queue sender had that the pipe
  rewrite dropped, restored. Each source hole — a silence past the cadence —
  steps the defended bank up 50 ms to a 600 ms cap, and ten seconds of calm
  steps it back down. A fixed bank always loses to a stacked drought (silence,
  thin clump, silence): the second silence finds it half-refilled. The
  car-proven build never exceeded a 278 ms wire gap across 580 s of driving
  precisely because its queue target grew on starvation.
- **A deep drain gets a deep trim.** Below two fifths of the bank the trim may
  slow the wire to ~0.3× nominal, closing the vulnerable window after a drain.
  The proven build's own emission cadence on the car was ~139 ms median, so a
  briefly slow wire is demonstrably tolerable; a fallback is not.
- **A phase governor trims the estimate.** If filtered depth sits below 70% (or
  above 130%) of the bank for two seconds, the base rate takes one small step
  and the count window restarts; a starved phase (under a fifth of the bank)
  steps harder. This removes a biased estimate without the wind-up that
  limit-cycled on the car (`be201b63`), and it is what lets the loop refill
  after a genuine rate drop (`e86665f2`).
- **The unknown is biased slow.** Until the first count window closes the
  opening pace is clamped to ≥50 ms, and a one-window "faster" reading is never
  adopted without confirmation. Too slow costs depth the budget drains at the
  wire floor; too fast starves the wire, and nothing downstream repairs that.

The interval the estimate is measured over is 8 s for the production build, not
4 s: with a ~500 ms hole every ~2 s, a 4 s window alternates between one hole and
two and swings the estimate by 25% with nothing changing.

## How deep, revisited (2026-11-18)

The 2026-11-18 capture answers the question this file used to leave open. The
phone's in-stream holes are not 300–470 ms: the sender's own arrival log shows a
>500 ms gap in 55% of 2-second windows, a window-max median of 503 ms and a p95
of 586 ms. A 300 ms buffer is smaller than the source's normal silence, and the
replay confirmed it directly — with capture-faithful holes, a 300 ms target
produced wire gaps to 543 ms, over the ECU's ~0.5 s fallback.

The target is therefore **450 ms** and the budget is a **latency cap** at
bank+50 (≈500 ms), not an allowance above it. The two knobs are independent:
the target is the bank a hole draws on; the budget is the most future the
schedule may ever hold. That is the operating point the pre-rewrite sender had
already found empirically — 7–10 frames banked, effective wait capped near
400–470 ms — now reached deliberately. The bank itself RATCHETS: each source
hole steps it up 50 ms to a 600 ms cap and ten seconds of calm steps it back,
which is the restored organ the queue sender had ("grows on starvation, shrinks
when idle") and the reason a fixed bank kept losing to stacked droughts.

Measured against the capture-faithful source (holes 380–590 ms at the measured
cadence, drop storms, keyframe-heavy): worst wire gap **418 ms**, second worst
below 400; peak 23 datagrams per 25 ms against the reference's 61; essentially
zero catch-up shifts. Both historical failure signatures are reproduced by the
reconstructed control laws in the same run (`tests/replay/full-matrix.log`).

## What is still unverified

Nothing here has been measured on the car since the pipe replaced the queue. The
desk evidence is now:

- the container is byte-identical, and both benches pass;
- `tests/run_wire_shape.sh` measures the emission shape under a bursty, holey
  feed;
- `tests/replay/` replays the captured source over the sender's Unix socket in
  real time, measures depth, adopted interval, latency, underrun and peak
  datagrams per 25 ms, and is required to reproduce the two car failures before
  its pass counts.

That is the strongest desk case this project has had, and it is still not the
ECU. The remaining car questions are the depth sweep around 450 ms and whether
the cluster tolerates the ~100 fps drain bursts the budget uses to clear a
clump.

## References

- Apple WWDC 2016 session 722, *Developing CarPlay Systems, Part 1*: "less than
  140 ms latency from touch input to display update", and the car-side decoder
  requirement (H.264 High Profile 3.1, 30 Hz with 60 Hz recommended).
- Apple WWDC 2017 session 717, *Developing Wireless CarPlay Systems*: Wi-Fi carries
  video, audio and the CarPlay protocol; Bluetooth is discovery and reconnection
  only; latency and throughput must hold under Wi-Fi coexistence.
- IEEE 1722 (AVTP) and IEEE 802.1AS (gPTP), and AUTOSAR Foundation R24-11
  *Requirements on IEEE1722* (doc ID 1092): presentation time against a
  network-wide clock, and the media clock provider/consumer roles.
- ISO/IEC 13818-1: the system time clock, PCR/PTS, and clock recovery at the
  receiver when no shared clock exists.
- IETF RFC 2250 and RFC 3550: the RTP timestamp as a media/transport clock, and
  receiver-side jitter estimation.
