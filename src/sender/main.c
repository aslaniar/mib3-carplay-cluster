/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * main.c -- mib3clusterstream entry point, CLI parsing, and live session loop.
 *
 * Path B sender: receives decrypted Annex-B H.264 access units from the shim
 * over /dev/shm/mib3cluster.sock, adapts playout depth to the source's real
 * jitter, muxes at emission time into MPEG-2 TS / RTP (PT=33), and paces
 * datagrams byte-proportionally onto the cluster multicast group.
 *
 * Modules:
 *   unit_compat.h    freestanding aarch64 glibc 2.23 / host portability layer
 *   sender_log.{h,c} unbuffered logging, --trace TSV, clocks, timing stats
 *   ts_rtp.{h,c}     pure MPEG-2 TS + RTP container packetizer
 *   h264_au.{h,c}    NAL inspection, SPS/PPS folding, file AU splitter
 *   au_reader.{h,c}  non-blocking incremental M3C1 Unix-socket reader
 *   wire_pacer.{h,c} single-frame byte-proportional transmitter (<= 2000 B/ms)
 *   playout.{h,c}    raw AU ring, adaptive jitter/rate controller, 90 kHz clock
 *   supervisor_io.*  atomic state publisher, control channel, UDP/Unix sockets
 *   file_probe.{h,c} offline file player (--in <file>) and sniffer (--probe)
 * ==========================================================================*/
#include "unit_compat.h"
#include "sender_log.h"
#include "ts_rtp.h"
#include "h264_au.h"
#include "au_reader.h"
#include "wire_pacer.h"
#include "playout.h"
#include "supervisor_io.h"
#include "file_probe.h"

#define ACCEPT_POLL_TIMEOUT_MS 200
#define MAX_RECORDS_PER_TICK   4

typedef struct {
    const char *input;
    const char *inputFormat;
    const char *destination;
    const char *sourceAddress;
    const char *output;
    const char *statePath;
    const char *controlPath;
    const char *tracePath;
    int destinationPort;
    int sourcePort;
    int framesPerSecond;
    int loop;
    int realtime;
    int monitor;
    int noFold;
    int noIdrGate;
    int statisticsTiming;
    int probe;
    int probeCount;
    int probeSeconds;
    int probeVideoOnly;
    int jitterMs;          /* -1 = adaptive default (140..550 ms), 0 = unpaced */
    int gapMs;
    int gapEvery;
    int packetsPerDatagram;
    int ssrc;
    int transportStreamId;
    int pmtPid;
    int elementaryPid;
    u32 spreadPercent;
} Options;

static void options_set_defaults(Options *opt)
{
    memset(opt, 0, sizeof *opt);
    opt->input = "-";
    opt->inputFormat = "annexb";
    opt->destination = DEFAULT_DESTINATION;
    opt->destinationPort = DEFAULT_PORT;
    opt->framesPerSecond = DEFAULT_VIDEO_FPS;
    opt->jitterMs = -1;
    opt->spreadPercent = DEFAULT_SPREAD_PERCENT;
    opt->packetsPerDatagram = DEFAULT_PACKETS_PER_DATAGRAM;
    opt->ssrc = (int)DEFAULT_SSRC;
    opt->transportStreamId = DEFAULT_TRANSPORT_STREAM_ID;
    opt->pmtPid = DEFAULT_PMT_PID;
    opt->elementaryPid = DEFAULT_ELEMENTARY_PID;
    opt->statePath = DEFAULT_STATE_PATH;
    opt->controlPath = DEFAULT_CONTROL_PATH;
    opt->probeCount = -1;
}

static int parse_options(int argc, char **argv, Options *opt)
{
    options_set_defaults(opt);

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *val = (i + 1 < argc) ? argv[i + 1] : 0;

        if (!strcmp(arg, "--in") && val)               { opt->input = val; i++; }
        else if (!strcmp(arg, "--in-fmt") && val)      { opt->inputFormat = val; i++; }
        else if (!strcmp(arg, "--dst") && val)         { opt->destination = val; i++; }
        else if (!strcmp(arg, "--src") && val)         { opt->sourceAddress = val; i++; }
        else if (!strcmp(arg, "--port") && val)        { opt->destinationPort = atoi(val); i++; }
        else if (!strcmp(arg, "--sport") && val) {
            if (!strcmp(val, "auto")) {
                log_raw("--sport auto: discovery is pathb/msport.py (it reads /proc/<pid>/fd\n"
                        "  and /proc/net/udp6 and prints the port); pass --sport <n>.  Refusing to guess.\n");
                return 2;
            }
            opt->sourcePort = atoi(val);
            i++;
        }
        else if (!strcmp(arg, "--out") && val)         { opt->output = val; i++; }
        else if (!strcmp(arg, "--conn-state") && val)  { opt->statePath = val; i++; }
        else if (!strcmp(arg, "--ctl") && val)         { opt->controlPath = val; i++; }
        else if (!strcmp(arg, "--trace") && val)       { opt->tracePath = val; i++; }
        else if (!strcmp(arg, "--monitor"))            { opt->monitor = 1; }
        else if (!strcmp(arg, "--pkts-per-dgram") && val) { opt->packetsPerDatagram = atoi(val); i++; }
        else if (!strcmp(arg, "--ssrc") && val)        { opt->ssrc = atoi(val); i++; }
        else if (!strcmp(arg, "--tsid") && val)        { opt->transportStreamId = atoi(val); i++; }
        else if (!strcmp(arg, "--pmt-pid") && val)     { opt->pmtPid = atoi(val); i++; }
        else if (!strcmp(arg, "--es-pid") && val)      { opt->elementaryPid = atoi(val); i++; }
        else if (!strcmp(arg, "--fps") && val)         { opt->framesPerSecond = atoi(val); i++; }
        else if (!strcmp(arg, "--loop"))               { opt->loop = 1; }
        else if (!strcmp(arg, "--realtime"))           { opt->realtime = 1; }
        else if (!strcmp(arg, "--probe"))              { opt->probe = 1; }
        else if (!strcmp(arg, "--no-fold"))            { opt->noFold = 1; }
        else if (!strcmp(arg, "--no-idr-gate"))        { opt->noIdrGate = 1; }
        else if (!strcmp(arg, "--probe-count") && val) { opt->probeCount = atoi(val); i++; }
        else if (!strcmp(arg, "--probe-secs") && val)  { opt->probeSeconds = atoi(val); i++; }
        else if (!strcmp(arg, "--probe-video-only"))   { opt->probeVideoOnly = 1; }
        else if (!strcmp(arg, "--stats-timing"))       { opt->statisticsTiming = 1; }
        else if (!strcmp(arg, "--jit-ms") && val)      { opt->jitterMs = atoi(val); i++; }
        else if (!strcmp(arg, "--no-jit"))             { opt->jitterMs = 0; }
        else if (!strcmp(arg, "--spread-pct") && val)  { opt->spreadPercent = (u32)atoi(val); i++; }
        else if (!strcmp(arg, "--gap-ms") && val)      { opt->gapMs = atoi(val); i++; }
        else if (!strcmp(arg, "--gap-every") && val)   { opt->gapEvery = atoi(val); i++; }
        else if (!strcmp(arg, "--pace-ms") || !strcmp(arg, "--no-pace") ||
                 !strcmp(arg, "--ka-ms") || !strcmp(arg, "--no-ka")) {
            log_raw("mib3clusterstream: --pace-ms, --no-pace, --ka-ms and --no-ka were removed.\n"
                    "  Output pacing is emit-time byte-proportional; idle fill was measured and refuted.\n"
                    "  Use --spread-pct or --jit-ms.  See docs/development/pathb-pacing-and-timing.md\n");
            return 2;
        }
        else {
            log_raw("unknown arg\n");
            return 2;
        }
    }

    if (opt->packetsPerDatagram < 1 || opt->packetsPerDatagram > MAX_PACKETS_PER_DATAGRAM) {
        log_raw("bad --pkts-per-dgram\n");
        return 2;
    }
    if (opt->spreadPercent < 20)  opt->spreadPercent = 20;
    if (opt->spreadPercent > 100) opt->spreadPercent = 100;
    return 0;
}

static void handle_control(ControlChannel *ctl, OutputSettings *outCfg, int *outFd,
                           SupervisorState *sup, Playout *playout)
{
    int action = control_poll(ctl);
    if (action == CTL_ACTION_BIND) {
        if (output_bind(outCfg, outFd, sup, ctl->requestedPort)) {
            /* Clean reset of ALL playout/rate/jitter/gate state on bind so stale
             * parked/unbound values can never poison a fresh session. Keep cached
             * SPS/PPS so the first IDR can fold them immediately. */
            playout_reset_stream(playout, 1);
        }
    } else if (action == CTL_ACTION_UNBIND) {
        if (output_unbind(outFd, sup)) {
            playout_reset_stream(playout, 1);
        }
    }
}

static void session_run(int listener, OutputSettings *outCfg, int *outFd,
                        SupervisorState *sup, ControlChannel *ctl,
                        AuReader *reader, Playout *playout, TimingStats *timing)
{
    log_message("playout: adaptive=%d (%ld..%ld ms)  emit-time mux + byte-proportional pacer (spread=%lu%%)",
                playout->jitterEnabled,
                (long)playout->minDelayMs, (long)playout->maxDelayMs,
                (unsigned long)playout->spreadPercent);
    supervisor_publish(sup, 1);

    for (;;) {
        int conn = -1;

        /* Never block in accept(): monitor mode must honour unbind while idle. */
        {
            PollDescriptor pfd;
            UnitTime timeout;
            int ready;
            pfd.descriptor = listener;
            pfd.events = POLL_EVENT_READABLE;
            pfd.returnedEvents = 0;
            timespec_seconds(timeout) = 0;
            timespec_nanoseconds(timeout) = (long)ACCEPT_POLL_TIMEOUT_MS * 1000000L;
            ready = unit_ppoll(&pfd, 1, &timeout);
            if (ready > 0 && (pfd.returnedEvents & POLL_EVENT_READABLE))
                conn = accept(listener, 0, 0);
        }
        handle_control(ctl, outCfg, outFd, sup, playout);
        supervisor_publish(sup, 0);
        if (conn < 0) continue;

        au_reader_configure_socket(conn);
        au_reader_reset(reader);
        playout_reset_stream(playout, 0);
        supervisor_set_connection(sup, 1);
        log_message("conn open  frame=%ld", (long)playout->clock.frames);

        for (;;) {
            int readable = 0;
            int closed = 0;
            {
                PollDescriptor pfd;
                UnitTime timeout;
                u64 waitNs = playout_poll_timeout_ns(playout);
                int ready;
                timespec_seconds(timeout) = (long)(waitNs / 1000000000ull);
                timespec_nanoseconds(timeout) = (long)(waitNs % 1000000000ull);
                pfd.descriptor = conn;
                pfd.events = POLL_EVENT_READABLE;
                pfd.returnedEvents = 0;
                ready = unit_ppoll(&pfd, 1, &timeout);
                if (ready > 0) {
                    if (pfd.returnedEvents & POLL_EVENT_READABLE) readable = 1;
                    else if (pfd.returnedEvents & (POLL_EVENT_HUP | POLL_EVENT_ERR)) closed = 1;
                }
            }

            supervisor_publish(sup, 0);
            handle_control(ctl, outCfg, outFd, sup, playout);

            if (readable) {
                for (int n = 0; n < MAX_RECORDS_PER_TICK; n++) {
                    AuRecord rec;
                    int status = au_reader_step(reader, conn, &rec);
                    if (status == AU_READ_RECORD) {
                        playout_ingest_record(playout, &rec);
                        continue;
                    }
                    if (status == AU_READ_EOF) closed = 1;
                    break;
                }
            }

            playout_tick(playout);
            if (closed) break;
        }

        close(conn);
        supervisor_set_connection(sup, 0);

        timing->ignore = 1;
        {
            int drained = playout_drain_all(playout);
            log_message("conn close frame=%ld", (long)playout->clock.frames);
            log_message("  pacer: drained-at-close=%d", drained);
        }
        timing->ignore = 0;

        log_message("  arrival-gaps>250ms=%ld  late-frames=%ld  idr-skips=%ld  dropped-frames=%ld",
                    (long)playout->arrivalGaps, (long)playout->lateFrames,
                    (long)playout->idrSkips, (long)playout->droppedFrames);
        if (playout->pacer->unpacedFrames)
            log_message("  UNPACED frames=%ld", (long)playout->pacer->unpacedFrames);
        timing_report(timing);
        timing_reset(timing);
        if (playout->held)
            log_message("  gate: held=%ld  streaming=%d",
                        (long)playout->held, playout->streaming);
    }
}

int mib3_run(int argc, char **argv) __attribute__((used));

int mib3_run(int argc, char **argv)
{
    static TsRtpMux        mux;
    static WirePacer       pacer;
    static Playout         playout;
    static AuReader        reader;
    static SupervisorState sup;
    static ControlChannel  ctl;
    static OutputSettings  outCfg;
    static TimingStats     timing;
    static TraceLog        trace;

    Options opt;
    int outFd = -1;
    int listener = -1;
    int rc;
    u64 startMs;

    rc = parse_options(argc, argv, &opt);
    if (rc) return rc;

    timing_init(&timing, opt.statisticsTiming);
    trace_open(&trace, opt.tracePath);
    supervisor_init(&sup, opt.statePath);
    control_init(&ctl, opt.controlPath);
    ts_rtp_init(&mux, opt.packetsPerDatagram, (u32)opt.ssrc,
                opt.transportStreamId, opt.pmtPid, opt.elementaryPid);
    wire_pacer_init(&pacer, opt.packetsPerDatagram, &outFd, &timing, &trace);
    au_reader_init(&reader);
    playout_init(&playout, opt.jitterMs, opt.spreadPercent,
                 opt.noFold, opt.noIdrGate,
                 &mux, &pacer, &sup, &reader, &outFd, &trace);

    if (opt.probe) {
        trace_close(&trace);
        return probe_multicast_group(opt.destination, opt.destinationPort, opt.output,
                                     opt.probeCount, opt.probeSeconds, opt.probeVideoOnly);
    }

    if (opt.output && !strncmp(opt.output, "file:", 5)) {
        outFd = open(opt.output + 5, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (outFd < 0) { log_message("cannot open out"); return 1; }
    } else {
        output_settings_init(&outCfg, opt.destination, opt.destinationPort,
                             opt.sourcePort, opt.sourceAddress);
        if (opt.monitor) {
            outFd = -1;
            log_message("monitor: AU socket only -- the port is taken on 'bind <port>'");
        } else {
            outFd = output_socket_open(&outCfg);
            if (outFd < 0) return outFd == -2 ? 3 : 1;
        }
    }

    startMs = current_time_ms();

    if (!strncmp(opt.input, "unix:", 5)) {
        listener = open_unix_listener(opt.input + 5);
        if (listener < 0) { rc = 1; goto cleanup; }
        session_run(listener, &outCfg, &outFd, &sup, &ctl, &reader, &playout, &timing);
    } else {
        rc = play_file_input(&mux, &pacer, opt.input, opt.inputFormat,
                             opt.framesPerSecond, opt.loop, opt.realtime,
                             opt.gapMs, opt.gapEvery, startMs);
        if (rc) goto cleanup;
    }

    (void)wire_pacer_flush_all(&pacer);
    log_message("datagrams: %ld", (long)mux.totalDatagrams);
    {
        u64 elapsed = current_time_ms() - startMs;
        log_message("elapsed_ms: %ld", (long)elapsed);
        log_message("write-failures: %ld", (long)pacer.writeFailures);
        if (elapsed > 0) {
            log_message("datagrams/sec: %ld",
                        (long)((mux.totalDatagrams * 1000ull) / elapsed));
        }
    }
    timing_report(&timing);
    rc = 0;

cleanup:
    if (listener >= 0) close(listener);
    trace_close(&trace);
    if (outFd >= 0) close(outFd);
    wire_pacer_free(&pacer);
    au_reader_free(&reader);
    playout_free(&playout);
    return rc;
}

#if defined(MIB3_UNIT_AARCH64)
/* Freestanding entry: the unit's loader has no crt for us. MUST be naked -- a
 * compiled prologue would move sp before we could read the kernel's argv. */
__attribute__((naked, noreturn)) void _start(void)
{
    __asm__ volatile(
        "mov x9, sp        \n\t"   /* x9 = &argc (kernel stack) */
        "ldr w0, [x9]      \n\t"   /* argc */
        "add x1, x9, #8    \n\t"   /* argv */
        "bl  mib3_run      \n\t"
        "bl  _exit         \n\t"   /* w0 = return */
        "b   .             \n\t");
}
#else
int main(int argc, char **argv) { return mib3_run(argc, argv); }
#endif
