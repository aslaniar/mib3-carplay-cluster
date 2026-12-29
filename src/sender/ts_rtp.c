/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * ts_rtp.c -- pure MPEG-2 TS inside RTP (PT=33) packetizer.
 * ==========================================================================*/
#include "ts_rtp.h"

void ts_rtp_init(TsRtpMux *mux, int packetsPerDatagram, u32 ssrc,
                 int transportStreamId, int pmtPid, int elementaryPid)
{
    memset(mux, 0, sizeof *mux);
    mux->packetsPerDatagram = packetsPerDatagram;
    mux->ssrc = ssrc;
    mux->transportStreamId = transportStreamId;
    mux->pmtPid = pmtPid;
    mux->elementaryPid = elementaryPid;
    mux->pcrPid = elementaryPid;
}

void ts_rtp_reset_psi(TsRtpMux *mux)
{
    mux->psiLastMs = 0;
    mux->pcrLastMs = 0;
}

u32 mpeg_crc32(const u8 *data, usize_t length)
{
    u32 crc = 0xFFFFFFFFu;
    for (usize_t i = 0; i < length; i++) {
        crc ^= (u32)data[i] << 24;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
        }
    }
    return crc;
}

void pack_transport_packet(u8 *out, int pid, int unitStart, int continuityCounter,
                           const u8 *payload, int payloadBytes, int wantPcr,
                           u64 pcrTicks, int randomAccess)
{
    int capacity = wantPcr ? PAYLOAD_BYTES_WITH_PCR : PAYLOAD_BYTES_PLAIN;
    int adaptationBytes;

    if (payloadBytes > capacity) payloadBytes = capacity;
    /* 183 has no legal encoding: plain needs 184, adaptation leaves 182. */
    if (!wantPcr && !randomAccess && payloadBytes == PAYLOAD_BYTES_UNENCODABLE)
        payloadBytes = PAYLOAD_BYTES_WITH_RAI;

    memset(out, 0xFF, TRANSPORT_PACKET_BYTES);
    out[0] = TRANSPORT_PACKET_SYNC;
    out[1] = (u8)((unitStart ? 0x40 : 0x00) | ((pid >> 8) & 0x1F));
    out[2] = (u8)(pid & 0xFF);

    adaptationBytes = wantPcr ? 7 : (randomAccess ? 1 : (PAYLOAD_BYTES_UNENCODABLE - payloadBytes));
    if (adaptationBytes < 0) adaptationBytes = 0;

    if (adaptationBytes == 0) {
        out[3] = (u8)(0x10 | (continuityCounter & 0x0F));
        if (payload && payloadBytes) memcpy(out + 4, payload, (usize_t)payloadBytes);
        return;
    }

    out[3] = (u8)(0x30 | (continuityCounter & 0x0F));
    out[4] = (u8)adaptationBytes;
    if (wantPcr) {
        u64 base = pcrTicks & 0x1FFFFFFFFull;
        u32 extension = 0;
        out[5] = (u8)((randomAccess ? ADAPTATION_FLAG_RANDOM_ACCESS : 0) | ADAPTATION_FLAG_PCR);
        out[6] = (u8)(base >> 25);
        out[7] = (u8)(base >> 17);
        out[8] = (u8)(base >> 9);
        out[9] = (u8)(base >> 1);
        out[10] = (u8)(((base & 1) << 7) | 0x7E | (extension >> 8));
        out[11] = (u8)(extension & 0xFF);
        if (payloadBytes > PAYLOAD_BYTES_WITH_PCR) payloadBytes = PAYLOAD_BYTES_WITH_PCR;
    } else if (randomAccess) {
        out[5] = ADAPTATION_FLAG_RANDOM_ACCESS;
        if (payloadBytes > PAYLOAD_BYTES_WITH_RAI) payloadBytes = PAYLOAD_BYTES_WITH_RAI;
    } else {
        out[5] = 0x00;
    }
    if (payload && payloadBytes)
        memcpy(out + 5 + adaptationBytes, payload, (usize_t)payloadBytes);
}

void pack_program_association(u8 *out, int transportStreamId, int pmtPid, int continuityCounter)
{
    u8 section[16];
    u8 payload[PAYLOAD_BYTES_PLAIN];
    int count = 0;
    u32 crc;

    section[count++] = 0x00;
    section[count++] = 0xB0; section[count++] = 0x0D;
    section[count++] = (u8)(transportStreamId >> 8);
    section[count++] = (u8)transportStreamId;
    section[count++] = 0xDB;
    section[count++] = 0x00; section[count++] = 0x00;
    section[count++] = 0x00; section[count++] = 0x01;
    section[count++] = (u8)(0xE0 | ((pmtPid >> 8) & 0x1F));
    section[count++] = (u8)(pmtPid & 0xFF);
    crc = mpeg_crc32(section, (usize_t)count);
    section[count++] = (u8)(crc >> 24);
    section[count++] = (u8)(crc >> 16);
    section[count++] = (u8)(crc >> 8);
    section[count++] = (u8)crc;

    memset(payload, 0xFF, sizeof payload);
    payload[0] = 0x00; /* pointer_field */
    memcpy(payload + 1, section, (usize_t)count);
    pack_transport_packet(out, 0, 1, continuityCounter, payload, PAYLOAD_BYTES_PLAIN, 0, 0, 0);
}

void pack_program_map(u8 *out, int pmtPid, int pcrPid, int elementaryPid, int continuityCounter)
{
    u8 section[32];
    u8 payload[PAYLOAD_BYTES_PLAIN];
    int count = 0;
    u32 crc;

    section[count++] = 0x02;
    section[count++] = 0xB0; section[count++] = 0x12;
    section[count++] = 0x00; section[count++] = 0x01;
    section[count++] = 0xC3;
    section[count++] = 0x00; section[count++] = 0x00;
    section[count++] = (u8)(0xE0 | ((pcrPid >> 8) & 0x1F));
    section[count++] = (u8)(pcrPid & 0xFF);
    section[count++] = 0xF0; section[count++] = 0x00;
    section[count++] = 0x1B; /* H.264/AVC */
    section[count++] = (u8)(0xE0 | ((elementaryPid >> 8) & 0x1F));
    section[count++] = (u8)(elementaryPid & 0xFF);
    section[count++] = 0xF0; section[count++] = 0x00;
    crc = mpeg_crc32(section, (usize_t)count);
    section[count++] = (u8)(crc >> 24);
    section[count++] = (u8)(crc >> 16);
    section[count++] = (u8)(crc >> 8);
    section[count++] = (u8)crc;

    memset(payload, 0xFF, sizeof payload);
    payload[0] = 0x00;
    memcpy(payload + 1, section, (usize_t)count);
    pack_transport_packet(out, pmtPid, 1, continuityCounter, payload, PAYLOAD_BYTES_PLAIN, 0, 0, 0);
}

int write_pes_header(u8 *out, u64 presentationTicks)
{
    out[0] = 0x00; out[1] = 0x00; out[2] = 0x01; out[3] = 0xE0;
    out[4] = 0x00; out[5] = 0x00;
    out[6] = 0x80; out[7] = 0x80; out[8] = 0x05;
    out[9]  = (u8)(0x21 | (((presentationTicks >> 30) & 0x07) << 1));
    out[10] = (u8)((presentationTicks >> 22) & 0xFF);
    out[11] = (u8)(((presentationTicks >> 14) & 0xFE) | 0x01);
    out[12] = (u8)((presentationTicks >> 7) & 0xFF);
    out[13] = (u8)(((presentationTicks << 1) & 0xFE) | 0x01);
    return 14;
}

static void flush_datagram(TsRtpMux *mux, u64 payloadDone, TsRtpSink sink, void *ctx)
{
    int total;
    u32 ts;

    if (mux->packetsInDatagram == 0) return;
    total = RTP_HEADER_BYTES + mux->packetsInDatagram * TRANSPORT_PACKET_BYTES;
    ts = mux->rtpTimestamp;

    mux->datagram[0]  = 0x80; /* RTP v2 */
    mux->datagram[1]  = 0x21; /* M=0, PT=33 (MPEG-2 TS) */
    mux->datagram[2]  = (u8)(mux->sequence >> 8);
    mux->datagram[3]  = (u8)(mux->sequence & 0xFF);
    mux->datagram[4]  = (u8)(ts >> 24);
    mux->datagram[5]  = (u8)(ts >> 16);
    mux->datagram[6]  = (u8)(ts >> 8);
    mux->datagram[7]  = (u8)ts;
    mux->datagram[8]  = (u8)(mux->ssrc >> 24);
    mux->datagram[9]  = (u8)(mux->ssrc >> 16);
    mux->datagram[10] = (u8)(mux->ssrc >> 8);
    mux->datagram[11] = (u8)mux->ssrc;
    mux->sequence++;
    mux->totalDatagrams++;
    mux->packetsInDatagram = 0;

    if (sink) sink(ctx, mux->datagram, total, payloadDone);
}

static void push_ts_packet(TsRtpMux *mux, const u8 *packet, u64 payloadDone,
                           TsRtpSink sink, void *ctx)
{
    memcpy(mux->datagram + RTP_HEADER_BYTES + mux->packetsInDatagram * TRANSPORT_PACKET_BYTES,
           packet, TRANSPORT_PACKET_BYTES);
    if (++mux->packetsInDatagram >= mux->packetsPerDatagram)
        flush_datagram(mux, payloadDone, sink, ctx);
}

static void push_null_packet(TsRtpMux *mux, u64 payloadDone, TsRtpSink sink, void *ctx)
{
    u8 packet[TRANSPORT_PACKET_BYTES];
    packet[0] = TRANSPORT_PACKET_SYNC;
    packet[1] = 0x1F; /* PID 0x1FFF */
    packet[2] = 0xFF;
    packet[3] = 0x10; /* payload only */
    memset(packet + 4, 0xFF, TRANSPORT_PACKET_BYTES - 4);
    push_ts_packet(mux, packet, payloadDone, sink, ctx);
}

void ts_rtp_mux_au(TsRtpMux *mux, const u8 *unit, int bytes,
                   u64 presentationTicks, u64 nowMs,
                   TsRtpSink sink, void *ctx)
{
    u8 packet[TRANSPORT_PACKET_BYTES];
    u8 pes[PAYLOAD_BYTES_PLAIN + 32];
    int wantPcr, headerBytes, room, first, offset;
    u64 payloadDone = 0;

    mux->rtpTimestamp = (u32)presentationTicks;

    if (mux->psiLastMs == 0 || nowMs - mux->psiLastMs >= PSI_REPEAT_INTERVAL_MS) {
        pack_program_association(packet, mux->transportStreamId, mux->pmtPid,
                                 mux->continuityPat++ & 0x0F);
        push_ts_packet(mux, packet, 0, sink, ctx);
        pack_program_map(packet, mux->pmtPid, mux->pcrPid, mux->elementaryPid,
                         mux->continuityPmt++ & 0x0F);
        push_ts_packet(mux, packet, 0, sink, ctx);
        mux->psiLastMs = nowMs;
    }

    headerBytes = write_pes_header(pes, presentationTicks);
    wantPcr = (mux->pcrLastMs == 0 || nowMs - mux->pcrLastMs >= PCR_REPEAT_INTERVAL_MS);
    room = (wantPcr ? PAYLOAD_BYTES_WITH_PCR : PAYLOAD_BYTES_WITH_RAI) - headerBytes;
    first = bytes < room ? bytes : room;
    memcpy(pes + headerBytes, unit, (usize_t)first);
    pack_transport_packet(packet, mux->elementaryPid, 1, mux->continuityEs++ & 0x0F,
                          pes, headerBytes + first, wantPcr, presentationTicks, 1);
    if (wantPcr) mux->pcrLastMs = nowMs;

    payloadDone += (u64)(unsigned)first;
    push_ts_packet(mux, packet, payloadDone, sink, ctx);

    offset = first;
    while (offset < bytes) {
        int chunk = bytes - offset;
        if (chunk > PAYLOAD_BYTES_PLAIN) chunk = PAYLOAD_BYTES_PLAIN;
        if (chunk == PAYLOAD_BYTES_UNENCODABLE) chunk = PAYLOAD_BYTES_WITH_RAI;
        pack_transport_packet(packet, mux->elementaryPid, 0, mux->continuityEs++ & 0x0F,
                              unit + offset, chunk, 0, 0, 0);
        payloadDone += (u64)(unsigned)chunk;
        push_ts_packet(mux, packet, payloadDone, sink, ctx);
        offset += chunk;
    }

    /* End every access unit on a datagram boundary (padded with null packets). */
    while (mux->packetsInDatagram != 0)
        push_null_packet(mux, payloadDone, sink, ctx);
}

int ts_rtp_max_datagrams(const TsRtpMux *mux, usize_t bytes)
{
    /* +2 TS packets for PAT/PMT, +2 for PES header / 183-tail split */
    usize_t tsPackets = (bytes / PAYLOAD_BYTES_WITH_RAI) + 5u;
    int perDgram = mux->packetsPerDatagram > 0 ? mux->packetsPerDatagram : DEFAULT_PACKETS_PER_DATAGRAM;
    return (int)((tsPackets + (usize_t)perDgram - 1u) / (usize_t)perDgram) + 1;
}
