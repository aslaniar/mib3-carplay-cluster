/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * ts_rtp.h -- pure MPEG-2 TS inside RTP (PT=33) packetizer.
 *
 * Implements the exact wire container accepted by the Arteon Digital Cockpit
 * Pro ECU (see docs/development/pathb-wire-format.md):
 *   - 12-byte RTP header (V=2, PT=33, monotone seq, 90 kHz timestamp, SSRC)
 *   - N x 188-byte TS packets per datagram (default N=6 -> 1140 bytes)
 *   - PAT (PID 0) + PMT (PID 1000, stream_type 0x1B) every 500 ms and at start
 *   - Video PES (PID 17) with RAI on every AU (0x50 with PCR, 0x40 without)
 *   - PCR every ~90 ms on the ES PID
 *   - 183-byte tail encoded as 182 + 1-byte adaptation field (lossless)
 *   - Every AU padded to a datagram boundary with null packets (PID 0x1FFF)
 *
 * Pure packetizer: no sockets, no timers, no pacing policy. The caller passes
 * `nowMs` (wire emission time in live mode) and a sink callback per datagram.
 * ==========================================================================*/
#ifndef MIB3_TS_RTP_H
#define MIB3_TS_RTP_H

#include "unit_compat.h"

#define DEFAULT_SSRC                  100000u
#define DEFAULT_TRANSPORT_STREAM_ID   100
#define DEFAULT_PMT_PID               1000
#define DEFAULT_ELEMENTARY_PID        17
#define DEFAULT_PACKETS_PER_DATAGRAM  6

#define TRANSPORT_PACKET_BYTES        188
#define RTP_HEADER_BYTES              12
#define MAX_PACKETS_PER_DATAGRAM      32
#define DATAGRAM_CAPACITY_BYTES       (RTP_HEADER_BYTES + MAX_PACKETS_PER_DATAGRAM * TRANSPORT_PACKET_BYTES)

#define PAYLOAD_BYTES_PLAIN           184   /* no adaptation field: must be full */
#define PAYLOAD_BYTES_WITH_RAI        182   /* one-byte adaptation field         */
#define PAYLOAD_BYTES_WITH_PCR        176   /* seven-byte adaptation field       */
#define PAYLOAD_BYTES_UNENCODABLE     183   /* neither form can carry this       */

#define ADAPTATION_FLAG_RANDOM_ACCESS 0x40
#define ADAPTATION_FLAG_PCR           0x10
#define TRANSPORT_PACKET_SYNC         0x47
#define NULL_PACKET_PID               0x1FFF

#define PSI_REPEAT_INTERVAL_MS        500
#define PCR_REPEAT_INTERVAL_MS        90

typedef void (*TsRtpSink)(void *ctx, const u8 *datagram, int bytes, u64 payloadDone);

typedef struct {
    u8  datagram[DATAGRAM_CAPACITY_BYTES];
    int packetsInDatagram;
    int packetsPerDatagram;
    int continuityPat;
    int continuityPmt;
    int continuityEs;
    u16 sequence;
    u32 ssrc;
    u32 rtpTimestamp;
    u64 psiLastMs;
    u64 pcrLastMs;
    u64 totalDatagrams;
    int transportStreamId;
    int pmtPid;
    int elementaryPid;
    int pcrPid;
} TsRtpMux;

void ts_rtp_init(TsRtpMux *mux, int packetsPerDatagram, u32 ssrc,
                 int transportStreamId, int pmtPid, int elementaryPid);
void ts_rtp_reset_psi(TsRtpMux *mux);

u32  mpeg_crc32(const u8 *data, usize_t length);
void pack_transport_packet(u8 *out, int pid, int unitStart, int continuityCounter,
                           const u8 *payload, int payloadBytes, int wantPcr,
                           u64 pcrTicks, int randomAccess);
void pack_program_association(u8 *out, int transportStreamId, int pmtPid, int continuityCounter);
void pack_program_map(u8 *out, int pmtPid, int pcrPid, int elementaryPid, int continuityCounter);
int  write_pes_header(u8 *out, u64 presentationTicks);

/* Mux one complete Annex-B access unit into N datagrams via `sink`.
 * `nowMs` is the clock used to schedule PSI (500 ms) and PCR (90 ms) repeats. */
void ts_rtp_mux_au(TsRtpMux *mux, const u8 *unit, int bytes,
                   u64 presentationTicks, u64 nowMs,
                   TsRtpSink sink, void *ctx);

/* Compute the exact number of datagrams an AU of `bytes` will occupy (upper bound). */
int ts_rtp_max_datagrams(const TsRtpMux *mux, usize_t bytes);

#endif /* MIB3_TS_RTP_H */
