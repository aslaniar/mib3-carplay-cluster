/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * au_reader.h -- non-blocking incremental reader for the shim's M3C1 Unix
 * socket framing protocol (16-byte header + Annex-B payload).
 *
 * Never blocks the event loop while reading a large IDR frame: partial headers
 * and payloads are retained across ppoll() iterations so outgoing wire
 * deadlines are never stalled by an incoming read.
 * ==========================================================================*/
#ifndef MIB3_AU_READER_H
#define MIB3_AU_READER_H

#include "unit_compat.h"
#include "../mib3_shared.h"

#define AU_READ_AGAIN   0
#define AU_READ_RECORD  1
#define AU_READ_EOF    -1

typedef struct {
    const u8 *data;
    usize_t   length;
    u64       sequence;
} AuRecord;

typedef struct {
    u8      header[MIB3_HELP_HDRLEN];
    usize_t headerGot;
    int     readingPayload;

    u8     *payload;
    usize_t payloadCap;
    usize_t payloadLen;
    usize_t payloadGot;
    u64     currentSeq;

    u64     lastSequence;
    u64     sequenceGaps;
    u64     lostFrames;
} AuReader;

void au_reader_init(AuReader *reader);
void au_reader_reset(AuReader *reader);
void au_reader_free(AuReader *reader);

/* Put an accepted Unix-socket client into O_NONBLOCK and request a large RCVBUF. */
void au_reader_configure_socket(int fd);

/* Advance the incremental read state machine.
 * Returns AU_READ_RECORD when a complete record is ready in *out,
 * AU_READ_AGAIN when more bytes are needed (would block), or
 * AU_READ_EOF on disconnect / protocol error. */
int  au_reader_step(AuReader *reader, int fd, AuRecord *out);

#endif /* MIB3_AU_READER_H */
