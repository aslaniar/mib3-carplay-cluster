/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * wire_pacer.h -- single-frame byte-proportional datagram transmitter.
 *
 * Holds ONLY the datagrams of the single access unit currently in flight on
 * the wire (typically 3-150 datagrams). Muxes at emission time via TsRtpMux,
 * assigns byte-proportional deadlines across the frame's slot, and enforces
 * the 2000 B/ms wire-rate ceiling (well below multi-screen-server's peak of
 * 61 datagrams / 25 ms).
 * ==========================================================================*/
#ifndef MIB3_WIRE_PACER_H
#define MIB3_WIRE_PACER_H

#include "unit_compat.h"
#include "sender_log.h"
#include "ts_rtp.h"

#define OUTPUT_RATE_CEILING_BYTES_PER_MS  2000u
#define WIRE_BURST_DATAGRAMS              8
#define DEFAULT_SPREAD_PERCENT            60u

typedef struct {
    u32 length;
    u64 deadlineNs;
    u64 arrivalNs;
} TxDatagram;

typedef struct {
    u8         *bytes;          /* single-frame datagram payloads, stride `stride` */
    TxDatagram *datagrams;
    int         capacity;
    int         count;
    int         cursor;
    int         stride;

    /* per-frame slot context used by the TsRtpSink callback */
    u64         unitStartNs;
    u64         unitSlotNs;
    u64         unitArrivalNs;
    u64         unitPayloadTotal;
    u64         unitPayloadFlushed;
    u64         unitIntervalMs;
    int         unitPaced;

    /* emission state */
    u64         lastEmissionNs;
    u64         writeFailures;
    u64         unpacedFrames;

    /* external references (not owned) */
    int        *outFd;
    TimingStats *timing;
    TraceLog   *trace;
} WirePacer;

void wire_pacer_init(WirePacer *pacer, int packetsPerDatagram,
                     int *outFd, TimingStats *timing, TraceLog *trace);
void wire_pacer_reset(WirePacer *pacer);
void wire_pacer_free(WirePacer *pacer);

int  wire_pacer_busy(const WirePacer *pacer);
int  wire_pacer_pending_datagrams(const WirePacer *pacer);

/* Mux ONE access unit into the single-frame transmit buffer (or write directly
 * when paced == 0). Returns the actual slot duration in nanoseconds (after the
 * 2000 B/ms rate ceiling). */
u64  wire_pacer_load_frame(WirePacer *pacer, TsRtpMux *mux,
                           const u8 *unit, usize_t bytes,
                           u64 presentationTicks,
                           u64 startNs, u64 intervalNs, u32 spreadPercent,
                           u64 arrivalNs, u64 nowMs, u64 paceIntervalMs,
                           int paced);

/* Release any due datagrams, respecting the 2000 B/ms release-time floor. */
int  wire_pacer_release_due(WirePacer *pacer, u64 nowNs, u64 depthMs);

/* Push all remaining datagrams of the active frame immediately (teardown). */
int  wire_pacer_flush_all(WirePacer *pacer);

/* Next wakeup deadline in ns (0 if idle or already due). */
u64  wire_pacer_next_deadline_ns(const WirePacer *pacer);

/* Write one raw datagram to *outFd with timing + failure accounting. */
void wire_write_datagram(WirePacer *pacer, const u8 *datagram, int bytes);

#endif /* MIB3_WIRE_PACER_H */
