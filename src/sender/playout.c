/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * playout.c -- raw AU circular ring buffer, single adaptive jitter/rate
 * controller, IDR-skip congestion guard, monotonic 90 kHz playout clock,
 * and honest arrival/emission/latency telemetry.
 * ==========================================================================*/
#include "playout.h"

#define TICKS_PER_MILLISECOND      90ull
#define CLOCK_STEP_FLOOR_TICKS     1350ull   /* 15 ms (66 fps)                 */
#define CLOCK_STEP_CEILING_TICKS   9000ull   /* 100 ms (10 fps, matches ECU)   */
#define CLOCK_DRIFT_DEADBAND_MS    50
#define CLOCK_DRIFT_REBASE_MS      2000
#define CLOCK_SLEW_DIVISOR         10
#define POLL_CAP_NS                2000000ull

#define MIN_INTERVAL_US            ((u64)MINIMUM_INTERVAL_MS * 1000ull)
#define MAX_INTERVAL_US            ((u64)MAXIMUM_INTERVAL_MS * 1000ull)
#define STARTUP_INTERVAL_US        ((u64)STARTUP_INTERVAL_MS * 1000ull)

#define DEPTH_TAU_LOW_MS           500.0
#define DEPTH_TAU_HIGH_MS          1800.0
#define DEPTH_DEADBAND_MS          10.0
#define TRIM_GAIN_LOW_PER_SEC      0.85      /* refill cleanly between 500 ms holes   */
#define TRIM_GAIN_HIGH_PER_SEC     0.35      /* gentle above bank; never chase clumps */
#define TRIM_SLOW_LIMIT            0.45
#define TRIM_DEEP_FRAC             0.40
#define TRIM_DEEP_SLOW_LIMIT       0.65
#define TRIM_FAST_LIMIT            0.35
#define SLEW_SLOW_PERCENT          15u
#define HOLE_MARGIN_MS             40u
#define IDR_SKIP_RING_HIGH         96        /* emergency ring-full fuse only */
#define GOVERNOR_LOW_FRAC          0.70
#define GOVERNOR_STARVE_FRAC       0.35
#define GOVERNOR_LOW_TICKS         15u       /* 1.5 s sustained low depth -> slow base */

static u64 g_arrivalStorage[CADENCE_RING_CAPACITY];
static u64 g_emissionStorage[CADENCE_RING_CAPACITY];
static u64 g_latencyStorage[LATENCY_RING_CAPACITY];

static u64 clamp_interval_us(u64 us)
{
    if (us < MIN_INTERVAL_US) return MIN_INTERVAL_US;
    if (us > MAX_INTERVAL_US) return MAX_INTERVAL_US;
    return us;
}

void playout_init(Playout *p, int explicitJitterMs, u32 spreadPercent,
                  int noFold, int noIdrGate,
                  TsRtpMux *mux, WirePacer *pacer, SupervisorState *sup,
                  AuReader *reader, int *outFd, TraceLog *trace)
{
    memset(p, 0, sizeof *p);
    if (explicitJitterMs == 0) {
        p->jitterEnabled = 0;
        p->minDelayMs = 0;
        p->maxDelayMs = 0;
    } else if (explicitJitterMs > 0) {
        p->jitterEnabled = 1;
        p->minDelayMs = (u64)explicitJitterMs;
        p->maxDelayMs = (u64)explicitJitterMs + 150u;
        if (p->maxDelayMs < DEFAULT_JITTER_MAX_MS) p->maxDelayMs = DEFAULT_JITTER_MAX_MS;
    } else {
        p->jitterEnabled = 1;
        p->minDelayMs = DEFAULT_JITTER_MIN_MS;
        p->maxDelayMs = DEFAULT_JITTER_MAX_MS;
    }

    p->spreadPercent = spreadPercent;
    p->noFold = noFold;
    p->noIdrGate = noIdrGate;
    p->mux = mux;
    p->pacer = pacer;
    p->sup = sup;
    p->reader = reader;
    p->outFd = outFd;
    p->trace = trace;

    ring_init(&p->arrivalRing, g_arrivalStorage, CADENCE_RING_CAPACITY);
    ring_init(&p->emissionRing, g_emissionStorage, CADENCE_RING_CAPACITY);
    ring_init(&p->latencyRing, g_latencyStorage, LATENCY_RING_CAPACITY);

    playout_reset_stream(p, 0);
}

void playout_reset_stream(Playout *p, int keepParameters)
{
    if (!keepParameters) parameter_set_reset(&p->parameters);
    p->ringHead = 0;
    p->ringCount = 0;
    p->headerPending = 1;
    p->streaming = 0;
    p->held = 0;
    p->preRollDone = 0;
    p->firstIdrArrivalNs = 0;

    memset(p->rateBucketCounts, 0, sizeof p->rateBucketCounts);
    memset(p->rateBucketDursUs, 0, sizeof p->rateBucketDursUs);
    p->rateBucketIdx = 0;
    p->rateBucketsFilled = 0;
    p->rateCurStartUs = 0;
    p->rateCurCount = 0;
    p->baseIntervalUs = STARTUP_INTERVAL_US;

    memset(p->holeBuckets, 0, sizeof p->holeBuckets);
    p->holeBucketIdx = 0;
    p->holeBucketStartMs = 0;

    p->targetDelayMs = p->minDelayMs;
    p->depthAvgMs = (double)p->minDelayMs;
    p->trim = 0.0;
    p->paceIntervalUs = STARTUP_INTERVAL_US;
    p->lastControlMs = 0;
    p->lastDecayMs = 0;
    p->lowDepthTicks = 0;
    p->nextFrameStartNs = 0;

    /* Preserve p->clock.ptsTicks so the 90 kHz timeline stays monotonic across
     * reconnects/rebinds (RFC 2250 marker=0 contract), but re-anchor wall slew. */
    p->clock.wallBaseMs = 0;
    p->clock.ptsBaseTicks = p->clock.ptsTicks;

    ring_reset(&p->arrivalRing);
    ring_reset(&p->emissionRing);
    ring_reset(&p->latencyRing);
    p->lastArrivalMs = 0;
    p->lastEmissionMs = 0;
    p->latencyMaxMs = 0;
    p->latencyReportMs = 0;
    p->cadenceReportMs = 0;
    p->arrivalGaps = 0;
    p->prevLate = p->lateFrames;
    p->prevSkips = p->idrSkips;
    p->prevDropped = p->droppedFrames;
    p->prevAuIn = p->sup ? p->sup->accessUnitsIn : 0;
    p->prevAuOut = p->sup ? p->sup->accessUnitsOut : 0;

    if (p->mux) ts_rtp_reset_psi(p->mux);
    if (p->pacer) wire_pacer_reset(p->pacer);
}

void playout_free(Playout *p)
{
    for (int i = 0; i < AU_RING_CAPACITY; i++) {
        free(p->ring[i].bytes);
        p->ring[i].bytes = 0;
        p->ring[i].capacity = 0;
        p->ring[i].length = 0;
    }
    parameter_set_free(&p->parameters);
}

/* Single monotonic 90 kHz playout clock driven at EMISSION time.
 * Advances by the adopted playout step and slews gently against wall time
 * (fixed floor/ceiling clamp — never jumping on a phone silence). */
static u64 playout_advance_clock(Playout *p, u64 nowMs)
{
    PlayoutClock *clk = &p->clock;
    u64 step = (p->paceIntervalUs * TICKS_PER_MILLISECOND) / 1000ull;

    if (step < CLOCK_STEP_FLOOR_TICKS) step = CLOCK_STEP_FLOOR_TICKS;
    if (step > CLOCK_STEP_CEILING_TICKS) step = CLOCK_STEP_CEILING_TICKS;

    if (!clk->wallBaseMs) {
        clk->wallBaseMs = nowMs;
        clk->ptsBaseTicks = clk->ptsTicks;
    } else {
        u64 wall = nowMs >= clk->wallBaseMs ? nowMs - clk->wallBaseMs : 0;
        u64 media = (clk->ptsTicks - clk->ptsBaseTicks) / TICKS_PER_MILLISECOND;
        i64 error = (i64)wall - (i64)media;

        if (error > CLOCK_DRIFT_REBASE_MS || error < -CLOCK_DRIFT_REBASE_MS) {
            clk->wallBaseMs = nowMs;
            clk->ptsBaseTicks = clk->ptsTicks;
        } else if (error > CLOCK_DRIFT_DEADBAND_MS || error < -CLOCK_DRIFT_DEADBAND_MS) {
            i64 adj = (i64)(step / CLOCK_SLEW_DIVISOR);
            if (error > 0) {
                /* Media behind wall: increase step up to ceiling. */
                u64 headroom = CLOCK_STEP_CEILING_TICKS > step ? CLOCK_STEP_CEILING_TICKS - step : 0;
                if ((u64)adj > headroom) adj = (i64)headroom;
                step += (u64)adj;
            } else {
                /* Media ahead of wall: decrease step down to floor. */
                u64 headroom = step > CLOCK_STEP_FLOOR_TICKS ? step - CLOCK_STEP_FLOOR_TICKS : 0;
                if ((u64)adj > headroom) adj = (i64)headroom;
                step -= (u64)adj;
            }
        }
    }

    clk->ptsTicks += step;
    clk->frames++;
    return clk->ptsTicks;
}

static u64 observed_hole_ms(const Playout *p)
{
    u64 best = 0;
    for (int i = 0; i < HOLE_BUCKET_COUNT; i++) {
        if (p->holeBuckets[i] > best) best = p->holeBuckets[i];
    }
    return best;
}

static void note_vcl_arrival(Playout *p, u64 nowNs)
{
    u64 nowUs = nowNs / 1000ull;
    u64 nowMs = nowNs / 1000000ull;

    if (p->lastArrivalMs && nowMs >= p->lastArrivalMs) {
        u64 delta = nowMs - p->lastArrivalMs;
        if (delta > ARRIVAL_GAP_THRESHOLD_MS) p->arrivalGaps++;
        if (delta <= ARRIVAL_INTERVAL_MAX_MS) ring_push(&p->arrivalRing, delta);

        /* Update 4 x 3 s sliding hole tracker (ignores multi-second pauses). */
        if (!p->holeBucketStartMs) p->holeBucketStartMs = nowMs;
        while (nowMs - p->holeBucketStartMs >= HOLE_BUCKET_MS) {
            p->holeBucketIdx = (p->holeBucketIdx + 1) % HOLE_BUCKET_COUNT;
            p->holeBuckets[p->holeBucketIdx] = 0;
            p->holeBucketStartMs += HOLE_BUCKET_MS;
        }
        if (delta <= HOLE_PAUSE_CUTOFF_MS && delta > p->holeBuckets[p->holeBucketIdx]) {
            p->holeBuckets[p->holeBucketIdx] = delta;
        }

        /* Fast attack: widen targetDelayMs immediately when real holes occur. */
        if (p->jitterEnabled) {
            u64 want = observed_hole_ms(p) + HOLE_MARGIN_MS;
            if (want < p->minDelayMs) want = p->minDelayMs;
            if (want > p->maxDelayMs) want = p->maxDelayMs;
            if (want > p->targetDelayMs) {
                p->targetDelayMs = want;
                p->lastDecayMs = nowMs;
                trace_message(p->trace, "C\t%lu\tbank\t%lu\t%lu", nowMs, p->targetDelayMs, delta);
            }
        }
    }
    p->lastArrivalMs = nowMs;

    /* Sliding 4 x 2 s arrival-rate estimator (microsecond precision, 0.5 s startup). */
    if (!p->rateCurStartUs) p->rateCurStartUs = nowUs;
    p->rateCurCount++;

    {
        u64 elapsedUs = nowUs >= p->rateCurStartUs ? nowUs - p->rateCurStartUs : 0;
        if (p->rateBucketsFilled == 0 && elapsedUs >= 500000ull && p->rateCurCount >= 8) {
            u64 initIv = clamp_interval_us(elapsedUs / p->rateCurCount);
            /* Cap the 0.5 s opening guess at ~35 fps (28 ms) so a transient
             * 57 fps connect burst never drains pre-roll before a drop to 18 fps. */
            if (initIv < 28000ull) initIv = 28000ull;
            p->baseIntervalUs = initIv;
        }
        if (elapsedUs >= (u64)RATE_BUCKET_MS * 1000ull) {
            /* Smooth 4 x 2 s (8 s) sliding average: never let a single 2 s burst
             * wipe history and pump the buffer dry into an oncoming hole. */
            p->rateBucketCounts[p->rateBucketIdx] = p->rateCurCount;
            p->rateBucketDursUs[p->rateBucketIdx] = elapsedUs;
            p->rateBucketIdx = (p->rateBucketIdx + 1) % RATE_BUCKET_COUNT;
            if (p->rateBucketsFilled < RATE_BUCKET_COUNT) p->rateBucketsFilled++;

            {
                u64 sumCount = 0, sumDurUs = 0;
                for (int i = 0; i < p->rateBucketsFilled; i++) {
                    sumCount += p->rateBucketCounts[i];
                    sumDurUs += p->rateBucketDursUs[i];
                }
                if (sumCount > 0) {
                    u64 avgIvUs = clamp_interval_us(sumDurUs / sumCount);
                    p->baseIntervalUs = clamp_interval_us((p->baseIntervalUs + avgIvUs) / 2u);
                }
            }
            p->rateCurStartUs = nowUs;
            p->rateCurCount = 0;
        }
    }
}

/* Drop stale un-muxed frames up to an IDR that lands the queue right back near
 * targetDelayMs — NEVER emptying the buffer down to 0 ms (which would starve
 * on the very next hole). When `forceOne` is set (ring full), accept any IDR. */
static int try_idr_skip(Playout *p, u64 nowNs, int forceOne)
{
    u64 nowMs = nowNs / 1000000ull;
    u64 floorKeepMs = (p->targetDelayMs * 85u) / 100u;
    int bestOffset = -1;

    for (int i = 1; i < p->ringCount; i++) {
        int idx = (p->ringHead + i) % AU_RING_CAPACITY;
        if (!p->ring[idx].hasIdr) continue;
        {
            u64 ageMs = nowNs > p->ring[idx].arrivalNs
                      ? (nowNs - p->ring[idx].arrivalNs) / 1000000ull : 0;
            u64 remDepthMs = (u64)(p->ringCount - i) * p->baseIntervalUs / 1000ull;
            if (ageMs >= floorKeepMs && remDepthMs >= floorKeepMs) {
                bestOffset = i; /* keep advancing to trim as close to target as safe */
            } else if (forceOne && bestOffset < 0) {
                bestOffset = i;
            }
        }
    }
    if (bestOffset <= 0) return 0;

    p->ringHead = (p->ringHead + bestOffset) % AU_RING_CAPACITY;
    p->ringCount -= bestOffset;
    p->idrSkips += (u64)bestOffset;
    trace_message(p->trace, "C\t%lu\tidrskip\t%d", nowMs, bestOffset);
    return bestOffset;
}

static void emit_queued_au(Playout *p, const QueuedAu *au, u64 nowNs, int paced)
{
    u64 nowMs = nowNs / 1000000ull;
    u64 ptsTicks = playout_advance_clock(p, nowMs);
    u64 intervalNs = p->paceIntervalUs * 1000ull;
    u64 paceMs = (p->paceIntervalUs + 500ull) / 1000ull;
    u64 slotNs, advanceNs, anchorNs;

    /* Real wire emission cadence (between actual frame starts on the wire). */
    if (p->lastEmissionMs && nowMs >= p->lastEmissionMs &&
        nowMs - p->lastEmissionMs <= 1000) {
        ring_push(&p->emissionRing, nowMs - p->lastEmissionMs);
    }
    p->lastEmissionMs = nowMs;

    /* Real per-frame latency: arrival -> start of transmission. */
    {
        u64 ageMs = nowNs > au->arrivalNs ? (nowNs - au->arrivalNs) / 1000000ull : 0;
        ring_push(&p->latencyRing, ageMs);
        if (ageMs > p->latencyMaxMs) p->latencyMaxMs = ageMs;
    }

    if (p->sup) p->sup->accessUnitsOut++;

    {
        u64 effectiveIntervalNs = intervalNs;
        if (paced && p->jitterEnabled) {
            u64 bufMs = playout_buffered_ms(p);
            u64 capMs = p->targetDelayMs + 120u;
            if (bufMs > capMs) {
                u64 excessMs = bufMs - capMs;
                u64 scaledUs = (p->paceIntervalUs * 160u) / (160u + excessMs);
                scaledUs = clamp_interval_us(scaledUs);
                effectiveIntervalNs = scaledUs * 1000ull;
            }
        }

        slotNs = wire_pacer_load_frame(p->pacer, p->mux,
                                       au->bytes, au->length,
                                       ptsTicks,
                                       nowNs, effectiveIntervalNs, p->spreadPercent,
                                       au->arrivalNs, nowMs, paceMs,
                                       paced);

        trace_message(p->trace, "U\t%lu\t%lu\t%lu\t%lu\t%lu",
                      nowNs, (u64)au->length, nowNs, slotNs, paceMs);

        if (paced) {
            advanceNs = effectiveIntervalNs > slotNs ? effectiveIntervalNs : slotNs;
            /* Phase-locked schedule advance: keep fractional wake-up jitter from
             * accumulating +1-2 ms of systematic slow drift on every frame. */
            if (p->nextFrameStartNs && nowNs >= p->nextFrameStartNs &&
                nowNs - p->nextFrameStartNs < intervalNs) {
                anchorNs = p->nextFrameStartNs;
            } else {
                anchorNs = nowNs;
            }
            p->nextFrameStartNs = anchorNs + advanceNs;
        } else {
            p->nextFrameStartNs = 0;
        }
    }
}

void playout_ingest_record(Playout *p, const AuRecord *record)
{
    AccessUnitInfo info;
    u64 nowNs = current_time_ns();
    u64 nowMs = nowNs / 1000000ull;
    usize_t paramBytes = 0;
    usize_t total;

    access_unit_inspect(record->data, record->length, &info);
    trace_message(p->trace, "A\t%lu\t%lu\t%lu\t%d\t%d\t%d",
                  nowNs, record->sequence, (u64)record->length,
                  info.hasIdr, info.hasVcl, info.hasSps);

    /* Fold VCL-free parameter-set records BEFORE arrival/rate accounting so
     * redundant per-frame SPS/PPS headers never pollute arrival deltas. */
    if (!p->noFold) {
        int changed = 0;
        if (parameter_set_absorb(&p->parameters, record->data, record->length, &info, &changed)) {
            if (changed) p->headerPending = 1;
            return;
        }
    }

    if (p->sup) p->sup->accessUnitsIn++;
    if (!p->outFd || *p->outFd < 0) {
        supervisor_publish(p->sup, 0);
        return;
    }

    /* Start gate: hold until SPS/PPS + IDR are in hand. */
    if (!p->noIdrGate && !p->streaming) {
        if (!info.hasIdr) {
            p->held++;
            if ((p->held & 0x3F) == 1) {
                log_message("gate: waiting for a decodable start (IDR); held %ld",
                            (long)p->held);
            }
            return;
        }
        p->streaming = 1;
        p->firstIdrArrivalNs = nowNs;
        p->preRollDone = (!p->jitterEnabled) ? 1 : 0;
        supervisor_set_ready(p->sup, 1);
        supervisor_publish(p->sup, 1);
        trace_message(p->trace, "G\t%lu\t%lu", nowNs, p->held);
        log_message("gate: IDR in hand after %ld held AU(s) -- starting the stream",
                    (long)p->held);
    } else if (!p->streaming) {
        p->streaming = 1;
        p->firstIdrArrivalNs = nowNs;
        p->preRollDone = (!p->jitterEnabled) ? 1 : 0;
    }

    note_vcl_arrival(p, nowNs);

    if (!p->noFold && p->parameters.length && (p->headerPending || info.hasIdr)) {
        paramBytes = p->parameters.length;
        p->headerPending = 0;
    }
    total = paramBytes + record->length;

    /* Unpaced control (--no-jit): emit immediately without buffering. */
    if (!p->jitterEnabled) {
        QueuedAu *slot = &p->ring[0];
        if (total > slot->capacity) {
            u8 *grown = (u8 *)realloc(slot->bytes, total);
            if (!grown) { p->droppedFrames++; return; }
            slot->bytes = grown;
            slot->capacity = total;
        }
        if (paramBytes) memcpy(slot->bytes, p->parameters.bytes, paramBytes);
        memcpy(slot->bytes + paramBytes, record->data, record->length);
        slot->length = total;
        slot->arrivalNs = nowNs;
        slot->hasIdr = info.hasIdr;
        emit_queued_au(p, slot, nowNs, 0);
        return;
    }

    /* Ring full: try clean IDR-skip before ever dropping an incoming frame. */
    if (p->ringCount >= AU_RING_CAPACITY) {
        if (!try_idr_skip(p, nowNs, 1)) {
            p->droppedFrames++;
            trace_message(p->trace, "C\t%lu\tdrop\t%lu", nowMs, (u64)total);
            return;
        }
    }

    {
        int tail = (p->ringHead + p->ringCount) % AU_RING_CAPACITY;
        QueuedAu *slot = &p->ring[tail];
        if (total > slot->capacity) {
            usize_t newCap = slot->capacity ? slot->capacity : 16384u;
            while (newCap < total) newCap *= 2u;
            u8 *grown = (u8 *)realloc(slot->bytes, newCap);
            if (!grown) {
                p->droppedFrames++;
                trace_message(p->trace, "C\t%lu\tdrop\t%lu", nowMs, (u64)total);
                return;
            }
            slot->bytes = grown;
            slot->capacity = newCap;
        }
        if (paramBytes) memcpy(slot->bytes, p->parameters.bytes, paramBytes);
        memcpy(slot->bytes + paramBytes, record->data, record->length);
        slot->length = total;
        slot->arrivalNs = nowNs;
        slot->hasIdr = info.hasIdr;
        p->ringCount++;
    }
}

u64 playout_buffered_ms(const Playout *p)
{
    u64 nowNs = current_time_ns();
    u64 depthUs = (u64)p->ringCount * p->baseIntervalUs;
    if (p->nextFrameStartNs > nowNs) {
        depthUs += (p->nextFrameStartNs - nowNs) / 1000ull;
    }
    return depthUs / 1000ull;
}

static void update_controller(Playout *p, u64 nowMs)
{
    double dt, depthMs, bank, tau, alpha, errMs, trimLimit, rate;
    u64 wantedUs, slowestUs, paceMs, baseMs;

    if (!p->jitterEnabled) return;
    if (!p->lastControlMs) { p->lastControlMs = nowMs; p->lastDecayMs = nowMs; return; }
    if (nowMs - p->lastControlMs < CONTROL_TICK_MS) return;

    dt = (double)(nowMs - p->lastControlMs) / 1000.0;
    p->lastControlMs = nowMs;

    /* Age out hole buckets even during silence/calm, and relax targetDelayMs gently. */
    if (p->holeBucketStartMs) {
        while (nowMs - p->holeBucketStartMs >= HOLE_BUCKET_MS) {
            p->holeBucketIdx = (p->holeBucketIdx + 1) % HOLE_BUCKET_COUNT;
            p->holeBuckets[p->holeBucketIdx] = 0;
            p->holeBucketStartMs += HOLE_BUCKET_MS;
        }
    }
    if (p->targetDelayMs > p->minDelayMs && nowMs - p->lastDecayMs >= 1000) {
        u64 want = observed_hole_ms(p) + HOLE_MARGIN_MS;
        if (want < p->minDelayMs) want = p->minDelayMs;
        if (want < p->targetDelayMs) {
            u64 step = 15;
            p->targetDelayMs = (p->targetDelayMs - want > step) ? p->targetDelayMs - step : want;
            trace_message(p->trace, "C\t%lu\trelax\t%lu\t%lu", nowMs, p->targetDelayMs, want);
        }
        p->lastDecayMs = nowMs;
    }

    depthMs = (double)playout_buffered_ms(p);
    bank = (double)(p->targetDelayMs ? p->targetDelayMs : 1);

    if (p->ringCount > 0 || wire_pacer_busy(p->pacer)) {
        tau = depthMs < bank ? DEPTH_TAU_LOW_MS : DEPTH_TAU_HIGH_MS;
        alpha = dt * 1000.0 / tau;
        if (alpha > 1.0) alpha = 1.0;
        p->depthAvgMs = p->depthAvgMs * (1.0 - alpha) + depthMs * alpha;

        /* Low-phase governor: if filtered depth stays under 70% of target for
         * 1.5 s, the base interval is too fast (e.g. startup 57 -> 18 fps). */
        if (p->depthAvgMs < bank * GOVERNOR_LOW_FRAC) {
            if (++p->lowDepthTicks >= GOVERNOR_LOW_TICKS) {
                u64 pct = (p->depthAvgMs < bank * GOVERNOR_STARVE_FRAC) ? 130u : 115u;
                p->lowDepthTicks = 0;
                p->baseIntervalUs = clamp_interval_us((p->baseIntervalUs * pct) / 100u);
                trace_message(p->trace, "C\t%lu\tslow\t%lu\t%lu",
                              nowMs, p->baseIntervalUs / 1000ull, (u64)(p->depthAvgMs + 0.5));
            }
        } else {
            p->lowDepthTicks = 0;
        }

        /* Critically damped proportional trim on filtered depth error. */
        errMs = p->depthAvgMs - bank;
        if (errMs > DEPTH_DEADBAND_MS)       errMs -= DEPTH_DEADBAND_MS;
        else if (errMs < -DEPTH_DEADBAND_MS) errMs += DEPTH_DEADBAND_MS;
        else                                 errMs = 0.0;

        p->trim = (errMs < 0.0 ? TRIM_GAIN_LOW_PER_SEC : TRIM_GAIN_HIGH_PER_SEC)
                * (errMs / 1000.0);
        trimLimit = (p->depthAvgMs < bank * TRIM_DEEP_FRAC)
                  ? TRIM_DEEP_SLOW_LIMIT : TRIM_SLOW_LIMIT;
        if (p->trim < -trimLimit) p->trim = -trimLimit;
        if (p->trim > TRIM_FAST_LIMIT) p->trim = TRIM_FAST_LIMIT;
    } else {
        /* Empty buffer: silence is not a rate error; hold nominal rate. */
        p->trim = 0.0;
    }

    rate = (1000000.0 / (double)p->baseIntervalUs) * (1.0 + p->trim);
    if (rate < 1000000.0 / (double)MAX_INTERVAL_US) rate = 1000000.0 / (double)MAX_INTERVAL_US;
    if (rate > 1000000.0 / (double)MIN_INTERVAL_US) rate = 1000000.0 / (double)MIN_INTERVAL_US;

    wantedUs = clamp_interval_us((u64)(1000000.0 / rate + 0.5));
    slowestUs = p->paceIntervalUs + p->paceIntervalUs * SLEW_SLOW_PERCENT / 100u + 1000u;
    if (wantedUs > slowestUs) wantedUs = slowestUs;
    p->paceIntervalUs = wantedUs;

    paceMs = (p->paceIntervalUs + 500ull) / 1000ull;
    baseMs = (p->baseIntervalUs + 500ull) / 1000ull;

    trace_message(p->trace, "P\t%lu\t%lu\t%lu\t%lu\t%lu\t%d\t%lu\t%lu\t%lu\t%lu",
                  nowMs,
                  (u64)depthMs,
                  paceMs,
                  baseMs,
                  (u64)((1000000.0 / (double)p->baseIntervalUs) * 1000.0 + 0.5),
                  p->ringCount,
                  (u64)((1000000.0 / (double)p->baseIntervalUs) * 1000.0 + 0.5),
                  (u64)((p->trim + 1.0) * 1000.0 + 0.5),
                  (u64)(p->depthAvgMs + 0.5),
                  p->targetDelayMs);
}

static void report_telemetry(Playout *p, u64 nowMs)
{
    u64 paceMs = (p->paceIntervalUs + 500ull) / 1000ull;
    u64 baseMs = (p->baseIntervalUs + 500ull) / 1000ull;

    if (nowMs - p->latencyReportMs >= LATENCY_REPORT_INTERVAL_MS && p->latencyRing.count) {
        u64 p50, p95, maximum;
        ring_percentiles(&p->latencyRing, &p50, &p95, &maximum);
        p->latencyReportMs = nowMs;
        log_message("lat: ours p50=%ld p95=%ld max=%ld ms  depth=%ld ms  target=%ld ms  interval=%ld ms",
                    (long)p50, (long)p95, (long)p->latencyMaxMs,
                    (long)playout_buffered_ms(p),
                    (long)p->targetDelayMs,
                    (long)paceMs);
    }

    if (nowMs - p->cadenceReportMs >= CADENCE_REPORT_INTERVAL_MS) {
        u64 a50, a95, aMax, e50, e95, eMax;
        u64 lateDelta = p->lateFrames - p->prevLate;
        u64 skipDelta = p->idrSkips - p->prevSkips;
        u64 dropDelta = p->droppedFrames - p->prevDropped;
        u64 inDelta = p->sup ? (p->sup->accessUnitsIn - p->prevAuIn) : 0;
        u64 outDelta = p->sup ? (p->sup->accessUnitsOut - p->prevAuOut) : 0;

        ring_percentiles(&p->arrivalRing, &a50, &a95, &aMax);
        ring_percentiles(&p->emissionRing, &e50, &e95, &eMax);
        log_message("cad: arr p50=%ld p95=%ld max=%ld | emi p50=%ld p95=%ld max=%ld"
                    " | au=%ld out=%ld seqgap=%ld lost=%ld late=%ld skip=%ld drop=%ld"
                    " | depth=%ld ms  target=%ld ms  interval=%ld ms  base=%ld ms",
                    (long)a50, (long)a95, (long)aMax,
                    (long)e50, (long)e95, (long)eMax,
                    (long)inDelta, (long)outDelta,
                    (long)(p->reader ? p->reader->sequenceGaps : 0),
                    (long)(p->reader ? p->reader->lostFrames : 0),
                    (long)lateDelta, (long)skipDelta, (long)dropDelta,
                    (long)playout_buffered_ms(p),
                    (long)p->targetDelayMs,
                    (long)paceMs,
                    (long)baseMs);
        p->prevLate = p->lateFrames;
        p->prevSkips = p->idrSkips;
        p->prevDropped = p->droppedFrames;
        if (p->sup) {
            p->prevAuIn = p->sup->accessUnitsIn;
            p->prevAuOut = p->sup->accessUnitsOut;
        }
        p->cadenceReportMs = nowMs;
        ring_reset(&p->arrivalRing);
        ring_reset(&p->emissionRing);
    }
}

void playout_tick(Playout *p)
{
    u64 nowNs = current_time_ns();
    u64 nowMs = nowNs / 1000000ull;

    if (!p->outFd || *p->outFd < 0) return;

    if (p->streaming) {
        update_controller(p, nowMs);

        if (!p->preRollDone && p->ringCount > 0) {
            u64 heldMs = nowNs > p->firstIdrArrivalNs
                       ? (nowNs - p->firstIdrArrivalNs) / 1000000ull : 0;
            if (heldMs >= p->targetDelayMs || playout_buffered_ms(p) >= p->targetDelayMs) {
                p->preRollDone = 1;
            }
        }

        if (p->preRollDone && p->ringCount > 0 && !wire_pacer_busy(p->pacer)) {
            if (!p->nextFrameStartNs || nowNs >= p->nextFrameStartNs) {
                if (p->nextFrameStartNs &&
                    nowNs > p->nextFrameStartNs + p->paceIntervalUs * 1000ull) {
                    p->lateFrames++;
                }

                /* Emergency IDR-skip only if the ring itself approaches full. */
                if (p->jitterEnabled && p->ringCount >= IDR_SKIP_RING_HIGH) {
                    try_idr_skip(p, nowNs, 0);
                }

                {
                    QueuedAu *au = &p->ring[p->ringHead];
                    emit_queued_au(p, au, nowNs, p->jitterEnabled);
                    p->ringHead = (p->ringHead + 1) % AU_RING_CAPACITY;
                    p->ringCount--;
                }
            }
        }
    }

    wire_pacer_release_due(p->pacer, nowNs, playout_buffered_ms(p));
    report_telemetry(p, nowMs);
}

u64 playout_poll_timeout_ns(const Playout *p)
{
    u64 nowNs = current_time_ns();
    u64 dueNs = 0;

    if (wire_pacer_busy(p->pacer)) {
        dueNs = wire_pacer_next_deadline_ns(p->pacer);
    } else if (p->streaming && p->ringCount > 0) {
        if (!p->preRollDone) {
            dueNs = p->firstIdrArrivalNs + p->targetDelayMs * 1000000ull;
        } else {
            dueNs = p->nextFrameStartNs;
        }
    } else {
        return POLL_CAP_NS;
    }

    if (dueNs <= nowNs) return 0;
    return (dueNs - nowNs) < POLL_CAP_NS ? (dueNs - nowNs) : POLL_CAP_NS;
}

int playout_drain_all(Playout *p)
{
    int drained = wire_pacer_flush_all(p->pacer);
    while (p->ringCount > 0) {
        QueuedAu *au = &p->ring[p->ringHead];
        emit_queued_au(p, au, current_time_ns(), 0);
        p->ringHead = (p->ringHead + 1) % AU_RING_CAPACITY;
        p->ringCount--;
        drained++;
    }
    return drained;
}
