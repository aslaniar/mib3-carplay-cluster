/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * file_probe.c -- offline file player (--in <file>) and multicast sniffer
 * (--probe).
 * ==========================================================================*/
#include "file_probe.h"
#include "h264_au.h"
#include "sender_log.h"
#include "supervisor_io.h"

#define TICKS_PER_SECOND      90000ull
#define TICKS_PER_MILLISECOND 90ull

static const u8 *g_fileUnits[FILE_ACCESS_UNIT_LIMIT];
static int       g_fileUnitLengths[FILE_ACCESS_UNIT_LIMIT];

static void file_sink_write(void *ctx, const u8 *datagram, int bytes, u64 payloadDone)
{
    WirePacer *pacer = (WirePacer *)ctx;
    (void)payloadDone;
    wire_write_datagram(pacer, datagram, bytes);
}

int play_file_input(TsRtpMux *mux, WirePacer *pacer,
                    const char *inputPath, const char *inputFormat,
                    int framesPerSecond, int loop, int realtime,
                    int gapMs, int gapEvery, u64 startMs)
{
    u8 *blob = 0;
    usize_t blobLength = 0;
    int fd, unitCount;
    u64 ptsTicks = 0;
    u64 fps = (u64)(framesPerSecond > 0 ? framesPerSecond : DEFAULT_VIDEO_FPS);

    fd = (!strcmp(inputPath, "-")) ? 0 : open(inputPath, O_RDONLY);
    if (fd < 0) { log_message("cannot open in"); return 1; }
    if (read_all_fd(fd, &blob, &blobLength) < 0) {
        if (fd) close(fd);
        log_message("read failed");
        return 1;
    }
    if (fd) close(fd);

    if (!strcmp(inputFormat, "avcc")) {
        usize_t converted = 0;
        u8 *annexb = avcc_to_annexb(blob, blobLength, &converted);
        if (!annexb) { free(blob); log_message("avcc convert failed"); return 1; }
        free(blob);
        blob = annexb;
        blobLength = converted;
    }

    unitCount = split_access_units(blob, blobLength, g_fileUnits, g_fileUnitLengths,
                                   FILE_ACCESS_UNIT_LIMIT);
    log_message("access units: %d", unitCount);
    if (unitCount == 0) { free(blob); return 1; }

    for (u64 frame = 0;; frame++) {
        const u8 *unit = g_fileUnits[frame % (u64)unitCount];
        int bytes = g_fileUnitLengths[frame % (u64)unitCount];
        u64 nowMs = current_time_ms();

        if (gapMs > 0) {
            ptsTicks = ptsTicks ? ptsTicks + (TICKS_PER_SECOND / fps) : TICKS_PER_SECOND;
        } else {
            u64 candidate = (nowMs - startMs) * TICKS_PER_MILLISECOND;
            if (candidate <= ptsTicks) candidate = ptsTicks + 1;
            ptsTicks = candidate;
        }

        ts_rtp_mux_au(mux, unit, bytes, ptsTicks, nowMs, file_sink_write, pacer);

        if (realtime) {
            u64 wanted = startMs + (frame + 1) * (1000000ull / fps) / 1000ull;
            u64 after = current_time_ms();
            if (wanted > after) usleep((unsigned)((wanted - after) * 1000ull));
        }

        if (gapMs > 0 && gapEvery > 0 && ((frame + 1) % (u64)gapEvery) == 0) {
            if (((frame + 1) / (u64)gapEvery & 0x07) == 1) {
                log_message("gap after frame %ld (%d ms of silence)",
                            (long)(frame + 1), gapMs);
            }
            usleep((unsigned)gapMs * 1000u);
        }

        if (!loop && frame + 1 >= (u64)unitCount) break;
    }

    free(blob);
    return 0;
}

int probe_multicast_group(const char *destination, int port, const char *output,
                          int count, int seconds, int videoOnly)
{
    char host[HOST_NAME_BYTES];
    const char *interfaceName = "eth0.5";
    usize_t destLen = strlen(destination);
    Ipv6Address address;
    Ipv6Address group;
    int fd, outFd = -1;
    u8 buffer[4096];
    long datagrams = 0;
    u64 firstSeq = 0, lastSeq = 0, ssrc = 0;
    int have = 0;
    u64 startedMs, skipped = 0;

    if (destLen >= sizeof host) destLen = sizeof host - 1;
    memcpy(host, destination, destLen);
    host[destLen] = 0;
    split_destination(host, &interfaceName);

    fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) { log_message("probe: socket failed"); return 1; }
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    }

    memset(&address, 0, sizeof address);
    ipv6_family(address) = AF_INET6;
    ipv6_port(address) = htons((u16)port);
    set_socket_length_ipv6(address);
    if (bind(fd, (const void *)&address, sizeof address) < 0) {
        log_message("probe: bind failed");
        close(fd);
        return 1;
    }

    memset(&group, 0, sizeof group);
    if (inet_pton(AF_INET6, host, &ipv6_address(group)) != 1) {
        log_message("probe: bad group");
        close(fd);
        return 1;
    }
    {
        u8 request[24];
        unsigned index = if_nametoindex(interfaceName);
        memset(request, 0, sizeof request);
        memcpy(request, &ipv6_address(group), 16);
        memcpy(request + 16, &index, sizeof index);
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, request, (unsigned)sizeof request) < 0) {
            log_message("probe: join failed");
            close(fd);
            return 1;
        }
    }
    log_message("probe: joined %s port %d", host, port);

    if (output && !strncmp(output, "file:", 5))
        outFd = open(output + 5, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    startedMs = current_time_ms();
    while (count < 0 || datagrams < count) {
        PollDescriptor pfd;
        long received;
        int ready;

        pfd.descriptor = fd;
        pfd.events = POLL_EVENT_READABLE;
        pfd.returnedEvents = 0;
        ready = poll((void *)&pfd, 1, 200);

        /* Wall-clock bound checked every iteration (idle beacon prevents timeout). */
        if (seconds > 0 && current_time_ms() - startedMs >= (u64)seconds * 1000ull) {
            log_message("probe: window elapsed (%d s)", seconds);
            break;
        }
        if (ready == 0) continue;
        if (ready < 0) break;

        received = read(fd, buffer, sizeof buffer);
        if (received <= 0) break;
        if (received < RTP_HEADER_BYTES + TRANSPORT_PACKET_BYTES) continue;
        if (videoOnly && (buffer[1] & 0x7F) != 33) { skipped++; continue; }

        {
            u64 seq = ((u64)buffer[2] << 8) | buffer[3];
            u64 rxSsrc = ((u64)buffer[8] << 24) | ((u64)buffer[9] << 16) |
                         ((u64)buffer[10] << 8) | buffer[11];
            if (!have) { firstSeq = seq; ssrc = rxSsrc; have = 1; }
            lastSeq = seq;
            datagrams++;
        }
        if (outFd >= 0) (void)write(outFd, buffer, (usize_t)received);
        if (datagrams == 1) {
            static const char digits[] = "0123456789abcdef";
            char hex[RTP_HEADER_BYTES * 2 + 1];
            int used = 0;
            for (int i = 0; i < RTP_HEADER_BYTES; i++) {
                hex[used++] = digits[buffer[i] >> 4];
                hex[used++] = digits[buffer[i] & 0x0F];
            }
            hex[used] = 0;
            log_message("probe: first datagram rtp=%s", hex);
        }
    }

    {
        u64 elapsed = current_time_ms() - startedMs;
        log_message("probe: datagrams=%ld", datagrams);
        log_message("probe: elapsed_ms=%ld", (long)elapsed);
        if (elapsed > 0) {
            log_message("probe: datagrams per second=%ld",
                        (long)(((u64)datagrams * 1000ull) / elapsed));
        }
        if (seconds > 0 && elapsed + 50 < (u64)seconds * 1000ull) {
            log_message("probe: COUNT CAP HIT before the window elapsed -- TRUNCATED;"
                        " do not read the count as a rate");
        }
    }
    if (videoOnly) log_message("probe: skipped non-video=%ld", (long)skipped);
    log_message("probe: seq first=%ld", (long)firstSeq);
    log_message("probe: seq last=%ld", (long)lastSeq);
    log_message("probe: ssrc=%ld", (long)ssrc);
    if (outFd >= 0) close(outFd);
    close(fd);
    return 0;
}
