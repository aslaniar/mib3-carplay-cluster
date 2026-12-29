/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * playout.h -- raw AU circular ring buffer, single adaptive jitter/rate
 * controller, IDR-skip congestion guard, monotonic 90 kHz playout clock,
 * and honest arrival/emission/latency telemetry.
 *
 * Replaces the old mux-on-arrival pipe and its five coupled feedback loops
 * with one raw frame ring and emit-time muxing:
 *   - Arrival jitter (sliding 12 s max hole) sets target playout delay
 *     adaptively between minDelayMs (default 140 ms for clean 30 fps PPID)
 *     and maxDelayMs (default 550 ms for holey wireless stretches).
 *   - Arrival rate (sliding 4 x 2 s buckets, fast 0.5 s startup) sets the
 *     nominal frame interval without a 24-second startup slowdown.
 *   - One asymmetric phase trim gently holds buffered depth near target.
 *   - Muxing happens when a frame leaves, so PCR (90 ms), PAT/PMT (500 ms),
 *     and PTS are exact on the wire and immune to arrival clumps.
 * ==========================================================================*/
#ifndef MIB3_PLAYOUT_H
#define MIB3_PLAYOUT_H

#include "unit_compat.h"
#include "sender_log.h"
#include "h264_au.h"
#include "ts_rtp.h"
#include "wire_pacer.h"
#include "supervisor_io.h"
#include "au_reader.h"

#define AU_RING_CAPACITY             128
#define DEFAULT_JITTER_MIN_MS        140
#define DEFAULT_JITTER_MAX_MS        550

#define MINIMUM_INTERVAL_MS          10
#define MAXIMUM_INTERVAL_MS          125
#define STARTUP_INTERVAL_MS          33   /* ~30 fps neutral opening pace */

#define RATE_BUCKET_COUNT            4
#define RATE_BUCKET_MS               2000
#define HOLE_BUCKET_COUNT            4
#define HOLE_BUCKET_MS               3000

#define CONTROL_TICK_MS              100
#define CADENCE_REPORT_INTERVAL_MS   2000
#define LATENCY_REPORT_INTERVAL_MS   2000
#define CADENCE_RING_CAPACITY        128
#define LATENCY_RING_CAPACITY        64

#define ARRIVAL_GAP_THRESHOLD_MS     250
#define ARRIVAL_INTERVAL_MAX_MS      1000
#define HOLE_PAUSE_CUTOFF_MS         800

typedef struct {
    u8     *bytes;
    usize_t length;
    usize_t capacity;
    u64     arrivalNs;
    int     hasIdr;
} QueuedAu;

typedef struct {
    u64 ptsTicks;
    u64 wallBaseMs;
    u64 ptsBaseTicks;
    u64 frames;
} PlayoutClock;

typedef struct {
    /* configuration */
    int  jitterEnabled;
    u64  minDelayMs;
    u64  maxDelayMs;
    u32  spreadPercent;
    int  noFold;
    int  noIdrGate;

    /* raw AU circular ring buffer */
    QueuedAu ring[AU_RING_CAPACITY];
    int      ringHead;
    int      ringCount;

    /* SPS/PPS holdover and IDR start gate */
    ParameterSet parameters;
    int          headerPending;
    int          streaming;
    u64          held;
    int          preRollDone;
    u64          firstIdrArrivalNs;

    /* sliding arrival-rate estimator (4 x 2 s buckets, microsecond precision) */
    u64 rateBucketCounts[RATE_BUCKET_COUNT];
    u64 rateBucketDursUs[RATE_BUCKET_COUNT];
    int rateBucketIdx;
    int rateBucketsFilled;
    u64 rateCurStartUs;
    u64 rateCurCount;
    u64 baseIntervalUs;

    /* sliding hole estimator (4 x 3 s max inter-arrival gap buckets) */
    u64 holeBuckets[HOLE_BUCKET_COUNT];
    int holeBucketIdx;
    u64 holeBucketStartMs;

    /* single adaptive playout controller */
    u64    targetDelayMs;
    double depthAvgMs;
    double trim;
    u64    paceIntervalUs;
    u64    lastControlMs;
    u64    lastDecayMs;
    u64    lowDepthTicks;
    u64    nextFrameStartNs;

    /* monotonic 90 kHz playout clock */
    PlayoutClock clock;

    /* honest diagnostics */
    Ring arrivalRing;
    Ring emissionRing;
    Ring latencyRing;
    u64  lastArrivalMs;
    u64  lastEmissionMs;
    u64  latencyMaxMs;
    u64  latencyReportMs;
    u64  cadenceReportMs;
    u64  arrivalGaps;
    u64  lateFrames;
    u64  idrSkips;
    u64  droppedFrames;
    u64  prevLate;
    u64  prevSkips;
    u64  prevDropped;
    u64  prevAuIn;
    u64  prevAuOut;

    /* external references (not owned) */
    TsRtpMux        *mux;
    WirePacer       *pacer;
    SupervisorState *sup;
    AuReader        *reader;
    int             *outFd;
    TraceLog        *trace;
} Playout;

void playout_init(Playout *p, int explicitJitterMs, u32 spreadPercent,
                  int noFold, int noIdrGate,
                  TsRtpMux *mux, WirePacer *pacer, SupervisorState *sup,
                  AuReader *reader, int *outFd, TraceLog *trace);

/* Reset all per-stream state cleanly (called on new connection AND on bind). */
void playout_reset_stream(Playout *p, int keepParameters);
void playout_free(Playout *p);

/* Handle one complete M3C1 record from the shim. */
void playout_ingest_record(Playout *p, const AuRecord *record);

/* Run periodic control, emit next due frame if wire pacer is free, and report. */
void playout_tick(Playout *p);

/* Next ppoll wakeup deadline in nanoseconds (capped at 2 ms). */
u64  playout_poll_timeout_ns(const Playout *p);

/* Current standing buffered depth in ms. */
u64  playout_buffered_ms(const Playout *p);

/* Flush in-flight datagrams and all queued AUs at connection close. */
int  playout_drain_all(Playout *p);

#endif /* MIB3_PLAYOUT_H */
