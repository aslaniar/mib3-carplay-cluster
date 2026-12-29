/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * au_reader.c -- non-blocking incremental M3C1 Unix-socket AU reader.
 * ==========================================================================*/
#include "au_reader.h"
#include "sender_log.h"

void au_reader_init(AuReader *reader)
{
    memset(reader, 0, sizeof *reader);
}

void au_reader_reset(AuReader *reader)
{
    reader->headerGot = 0;
    reader->readingPayload = 0;
    reader->payloadLen = 0;
    reader->payloadGot = 0;
    reader->currentSeq = 0;
    reader->lastSequence = 0;
    reader->sequenceGaps = 0;
    reader->lostFrames = 0;
}

void au_reader_free(AuReader *reader)
{
    free(reader->payload);
    memset(reader, 0, sizeof *reader);
}

void au_reader_configure_socket(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    /* Generous receive buffer so a large burst from the shim never drops. */
    {
        int rcvbuf = 2 * 1024 * 1024;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, (unsigned)sizeof rcvbuf);
    }
}

int au_reader_step(AuReader *reader, int fd, AuRecord *out)
{
    for (;;) {
        if (!reader->readingPayload) {
            while (reader->headerGot < MIB3_HELP_HDRLEN) {
                long n = read(fd, reader->header + reader->headerGot,
                              MIB3_HELP_HDRLEN - reader->headerGot);
                if (n > 0) {
                    reader->headerGot += (usize_t)n;
                    continue;
                }
                if (n == 0) {
                    if (reader->headerGot > 0) log_message("short header -- connection lost");
                    return AU_READ_EOF;
                }
                {
                    int err = unit_errno();
                    if (unit_is_interrupted(err)) continue;
                    if (unit_is_would_block(err)) return AU_READ_AGAIN;
                }
                if (reader->headerGot > 0) log_message("short header -- connection lost");
                return AU_READ_EOF;
            }

            u32 magic = 0, length = 0;
            u64 sequence = 0;
            memcpy(&magic, reader->header, 4);
            memcpy(&length, reader->header + 4, 4);
            memcpy(&sequence, reader->header + 8, 8);

            if (sequence) {
                if (reader->lastSequence && sequence > reader->lastSequence + 1) {
                    reader->sequenceGaps++;
                    reader->lostFrames += sequence - reader->lastSequence - 1;
                }
                reader->lastSequence = sequence;
            }

            if (magic != MIB3_HELP_MAGIC || length > MIB3_HELP_MAXLEN) {
                log_message("bad helper frame");
                return AU_READ_EOF;
            }

            if ((usize_t)length > reader->payloadCap) {
                usize_t newCap = reader->payloadCap ? reader->payloadCap : 65536u;
                while (newCap < (usize_t)length) newCap *= 2u;
                if (newCap > MIB3_HELP_MAXLEN) newCap = MIB3_HELP_MAXLEN;
                u8 *grown = (u8 *)realloc(reader->payload, newCap);
                if (!grown) {
                    log_message("oom");
                    return AU_READ_EOF;
                }
                reader->payload = grown;
                reader->payloadCap = newCap;
            }

            reader->payloadLen = (usize_t)length;
            reader->payloadGot = 0;
            reader->currentSeq = sequence;
            reader->readingPayload = 1;
        }

        while (reader->payloadGot < reader->payloadLen) {
            long n = read(fd, reader->payload + reader->payloadGot,
                          reader->payloadLen - reader->payloadGot);
            if (n > 0) {
                reader->payloadGot += (usize_t)n;
                continue;
            }
            if (n == 0) {
                log_message("short payload -- connection lost");
                return AU_READ_EOF;
            }
            {
                int err = unit_errno();
                if (unit_is_interrupted(err)) continue;
                if (unit_is_would_block(err)) return AU_READ_AGAIN;
            }
            log_message("short payload -- connection lost");
            return AU_READ_EOF;
        }

        out->data = reader->payload;
        out->length = reader->payloadLen;
        out->sequence = reader->currentSeq;

        reader->headerGot = 0;
        reader->readingPayload = 0;
        reader->payloadGot = 0;
        return AU_READ_RECORD;
    }
}
