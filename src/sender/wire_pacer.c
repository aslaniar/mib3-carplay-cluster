/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * wire_pacer.c -- single-frame byte-proportional datagram transmitter.
 * ==========================================================================*/
#include "wire_pacer.h"

void wire_pacer_init(WirePacer *pacer, int packetsPerDatagram,
                     int *outFd, TimingStats *timing, TraceLog *trace)
{
    memset(pacer, 0, sizeof *pacer);
    pacer->stride = RTP_HEADER_BYTES + packetsPerDatagram * TRANSPORT_PACKET_BYTES;
    pacer->outFd = outFd;
    pacer->timing = timing;
    pacer->trace = trace;
}

void wire_pacer_reset(WirePacer *pacer)
{
    pacer->count = 0;
    pacer->cursor = 0;
    pacer->lastEmissionNs = 0;
}

void wire_pacer_free(WirePacer *pacer)
{
    free(pacer->bytes);
    free(pacer->datagrams);
    pacer->bytes = 0;
    pacer->datagrams = 0;
    pacer->capacity = 0;
    pacer->count = 0;
    pacer->cursor = 0;
}

int wire_pacer_busy(const WirePacer *pacer)
{
    return pacer->cursor < pacer->count;
}

int wire_pacer_pending_datagrams(const WirePacer *pacer)
{
    return pacer->count > pacer->cursor ? pacer->count - pacer->cursor : 0;
}

void wire_write_datagram(WirePacer *pacer, const u8 *datagram, int bytes)
{
    int fd = pacer->outFd ? *pacer->outFd : -1;
    long written;

    if (fd < 0) return;
    written = write(fd, datagram, (usize_t)bytes);
    timing_note_write(pacer->timing);
    if (written != (long)bytes) {
        pacer->writeFailures++;
        if (pacer->writeFailures <= 3 || (pacer->writeFailures & 0xFF) == 0) {
            log_message("mux: WRITE FAILED (datagram lost) count=%ld",
                        (long)pacer->writeFailures);
        }
    }
}

static int ensure_capacity(WirePacer *pacer, int wanted)
{
    int newCap;
    u8 *newBytes;
    TxDatagram *newDgrams;

    if (wanted <= pacer->capacity) return 1;
    newCap = pacer->capacity ? pacer->capacity : 64;
    while (newCap < wanted) newCap *= 2;

    newBytes = (u8 *)realloc(pacer->bytes, (usize_t)newCap * (usize_t)pacer->stride);
    if (!newBytes) return 0;
    pacer->bytes = newBytes;

    newDgrams = (TxDatagram *)realloc(pacer->datagrams, (usize_t)newCap * sizeof(TxDatagram));
    if (!newDgrams) return 0;
    pacer->datagrams = newDgrams;

    pacer->capacity = newCap;
    return 1;
}

static void on_mux_datagram(void *ctx, const u8 *datagram, int bytes, u64 payloadDone)
{
    WirePacer *pacer = (WirePacer *)ctx;

    if (!pacer->unitPaced) {
        wire_write_datagram(pacer, datagram, bytes);
        return;
    }

    if (pacer->count >= pacer->capacity) {
        if (!ensure_capacity(pacer, pacer->count + 16)) return;
    }

    {
        u64 total = pacer->unitPayloadTotal ? pacer->unitPayloadTotal : 1;
        u64 low = pacer->unitPayloadFlushed;
        u64 high = payloadDone;
        u64 middle;
        int slot = pacer->count;

        if (high > total) high = total;
        if (low > high) low = high;
        middle = low + (high - low) / 2;
        pacer->unitPayloadFlushed = payloadDone;

        memcpy(pacer->bytes + (usize_t)slot * (usize_t)pacer->stride,
               datagram, (usize_t)bytes);
        pacer->datagrams[slot].length = (u32)bytes;
        pacer->datagrams[slot].deadlineNs =
            pacer->unitStartNs + (pacer->unitSlotNs * middle) / total;
        pacer->datagrams[slot].arrivalNs = pacer->unitArrivalNs;
        pacer->count++;
    }
}

u64 wire_pacer_load_frame(WirePacer *pacer, TsRtpMux *mux,
                          const u8 *unit, usize_t bytes,
                          u64 presentationTicks,
                          u64 startNs, u64 intervalNs, u32 spreadPercent,
                          u64 arrivalNs, u64 nowMs, u64 paceIntervalMs,
                          int paced)
{
    u64 slotNs = 0;

    pacer->count = 0;
    pacer->cursor = 0;
    pacer->unitStartNs = startNs;
    pacer->unitArrivalNs = arrivalNs;
    pacer->unitPayloadTotal = (u64)bytes;
    pacer->unitPayloadFlushed = 0;
    pacer->unitIntervalMs = paceIntervalMs;
    pacer->unitPaced = paced ? 1 : 0;

    if (!paced) {
        pacer->unpacedFrames++;
        ts_rtp_mux_au(mux, unit, (int)bytes, presentationTicks, nowMs, on_mux_datagram, pacer);
        return 0;
    }

    slotNs = intervalNs * (u64)spreadPercent / 100ull;
    {
        /* Rate ceiling: a frame never leaves faster than 2000 B/ms. */
        u64 ceilingNs = (u64)bytes * 1000000ull / OUTPUT_RATE_CEILING_BYTES_PER_MS;
        if (ceilingNs > slotNs) slotNs = ceilingNs;
    }
    if (!slotNs) slotNs = intervalNs;
    pacer->unitSlotNs = slotNs;

    if (!ensure_capacity(pacer, ts_rtp_max_datagrams(mux, bytes))) return slotNs;

    ts_rtp_mux_au(mux, unit, (int)bytes, presentationTicks, nowMs, on_mux_datagram, pacer);
    return slotNs;
}

int wire_pacer_release_due(WirePacer *pacer, u64 nowNs, u64 depthMs)
{
    int released = 0;

    while (pacer->cursor < pacer->count && released < WIRE_BURST_DATAGRAMS) {
        TxDatagram *dg = &pacer->datagrams[pacer->cursor];
        nowNs = current_time_ns();
        if (nowNs < dg->deadlineNs) break;

        /* Release-time wire-rate floor: never clump overdue datagrams. */
        if (pacer->lastEmissionNs) {
            u64 minimal = (u64)dg->length * 1000000ull / OUTPUT_RATE_CEILING_BYTES_PER_MS;
            if (nowNs < pacer->lastEmissionNs + minimal) break;
        }

        wire_write_datagram(pacer,
                            pacer->bytes + (usize_t)pacer->cursor * (usize_t)pacer->stride,
                            (int)dg->length);
        pacer->lastEmissionNs = nowNs;

        trace_message(pacer->trace, "E\t%lu\t%u\t%lu\t%lu\t%lu\t%lu\t%lu",
                      nowNs, (unsigned)dg->length, dg->deadlineNs, dg->arrivalNs,
                      nowNs > dg->arrivalNs ? (nowNs - dg->arrivalNs) / 1000000ull : 0,
                      depthMs, pacer->unitIntervalMs);

        pacer->cursor++;
        released++;
    }

    if (pacer->cursor >= pacer->count) {
        pacer->count = 0;
        pacer->cursor = 0;
    }
    return released;
}

int wire_pacer_flush_all(WirePacer *pacer)
{
    int flushed = 0;
    while (pacer->cursor < pacer->count) {
        TxDatagram *dg = &pacer->datagrams[pacer->cursor];
        wire_write_datagram(pacer,
                            pacer->bytes + (usize_t)pacer->cursor * (usize_t)pacer->stride,
                            (int)dg->length);
        pacer->cursor++;
        flushed++;
    }
    pacer->count = 0;
    pacer->cursor = 0;
    return flushed;
}

u64 wire_pacer_next_deadline_ns(const WirePacer *pacer)
{
    u64 due;
    if (pacer->cursor >= pacer->count) return 0;
    due = pacer->datagrams[pacer->cursor].deadlineNs;
    if (pacer->lastEmissionNs) {
        u64 minimal = (u64)pacer->datagrams[pacer->cursor].length
                    * 1000000ull / OUTPUT_RATE_CEILING_BYTES_PER_MS;
        if (pacer->lastEmissionNs + minimal > due) due = pacer->lastEmissionNs + minimal;
    }
    return due;
}
