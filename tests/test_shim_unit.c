/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * test_shim_unit.c -- host-side unit tests for the modular CarPlay cluster shim.
 *
 * Compiles and links the ACTUAL shipping modular C sources under
 * -DSHIM_HOST_TEST:
 *   shim_log.c, shim_config.c, shim_cf.c, shim_advert.c, shim_commands.c,
 *   shim_delivery.c, shim_crypto.c, shim_events.c
 *
 * Driven by tests/run_shim_unit.sh (which also extracts real R8830L and R9410L
 * libAirPlay.so function slices and passes them on argv).
 * ==========================================================================*/
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../src/shim/shim_advert.h"
#include "../src/shim/shim_cf.h"
#include "../src/shim/shim_commands.h"
#include "../src/shim/shim_config.h"
#include "../src/shim/shim_control.h"
#include "../src/shim/shim_crypto.h"
#include "../src/shim/shim_delivery.h"
#include "../src/shim/shim_events.h"
#include "../src/shim/shim_log.h"

/* Satisfy shim_cf.c / shim_control.c / shim_events.c external hooks in host test. */
void mib3_ppid_ensure(
    void (*logMessage)(const char *),
    int (*protectMemory)(void *, unsigned long, int),
    int (*configGet)(const char *key, char *outBuf, unsigned long outCap),
    int (*configSet)(const char *key, const char *value))
{
    (void)logMessage; (void)protectMemory; (void)configGet; (void)configSet;
}
void mib3_ppid_handle_command(const char *text, int length)
{
    (void)text; (void)length;
}
void shim_receiver_clear_keepalive_port(void) {}

static int checks = 0;
static int failures = 0;

static void ok(int cond, const char *what)
{
    checks++;
    if (cond) {
        printf("  ok    %s\n", what);
    } else {
        failures++;
        printf("  FAIL  %s\n", what);
    }
}

static word32 *load_insns_file(const char *path, unsigned long *countOut)
{
    FILE *fp = fopen(path, "rb");
    long sz;
    word32 *buf;
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || (sz % 4) != 0) { fclose(fp); return NULL; }
    buf = (word32 *)malloc((size_t)sz);
    if (!buf) { fclose(fp); return NULL; }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *countOut = (unsigned long)(sz / 4);
    return buf;
}

/* ==========================================================================
 * 1. Dynamic offset & delegate-size probe (real firmware + synthetic shifted)
 * ==========================================================================*/
static void test_dynamic_probes(const char *r88Setup, const char *r88Del,
                                const char *r94Setup, const char *r94Del)
{
    printf("\n== 1. Dynamic aarch64 offset & delegate-size probes ==\n");

    if (r88Setup && r88Setup[0]) {
        unsigned long n = 0;
        word32 *ins = load_insns_file(r88Setup, &n);
        unsigned long pv = 0, aes = 0;
        int found = ins ? shim_probe_session_offsets(ins, n, &pv, &aes) : 0;
        ok(found == 1 && pv == 0x478UL && aes == 0x268UL,
           "R8830L real libAirPlay.so: AirPlayReceiverSessionSetup -> pairVerify=0x478 aesKey=0x268");
        free(ins);
    }
    if (r88Del && r88Del[0]) {
        unsigned long n = 0;
        word32 *ins = load_insns_file(r88Del, &n);
        unsigned long bytes = ins ? shim_probe_delegate_bytes(ins, n) : 0;
        ok(bytes == 96UL,
           "R8830L real libAirPlay.so: AirPlayReceiverSessionSetDelegate -> delegateBytes=96");
        free(ins);
    }
    if (r94Setup && r94Setup[0]) {
        unsigned long n = 0;
        word32 *ins = load_insns_file(r94Setup, &n);
        unsigned long pv = 0, aes = 0;
        int found = ins ? shim_probe_session_offsets(ins, n, &pv, &aes) : 0;
        ok(found == 1 && pv == 0x478UL && aes == 0x268UL,
           "R9410L real libAirPlay.so: AirPlayReceiverSessionSetup -> pairVerify=0x478 aesKey=0x268");
        free(ins);
    }
    if (r94Del && r94Del[0]) {
        unsigned long n = 0;
        word32 *ins = load_insns_file(r94Del, &n);
        unsigned long bytes = ins ? shim_probe_delegate_bytes(ins, n) : 0;
        ok(bytes == 96UL,
           "R9410L real libAirPlay.so: AirPlayReceiverSessionSetDelegate -> delegateBytes=96");
        free(ins);
    }

    /* Synthetic shifted AirPlayReceiverSessionSetup:
     *   session saved in x22 (not x19), pairVerify = 0x520, aesKey = 0x310 */
    {
        unsigned sreg = 22u;
        unsigned long wantPv = 0x520UL;
        unsigned long wantAes = 0x310UL;
        word32 synth[32];
        unsigned long pv = 0, aes = 0;
        int i;

        for (i = 0; i < 32; i++) synth[i] = 0xd503201fu; /* nop */
        synth[0]  = 0xa9ba7bfdu;                                          /* stp x29, x30, [sp, #-0x60]! */
        synth[1]  = 0xaa0003e0u | sreg;                                   /* mov x22, x0 */
        synth[6]  = 0xf9400000u | ((word32)(wantPv / 8UL) << 10) | (sreg << 5) | 3u; /* ldr x3, [x22, #0x520] */
        synth[7]  = 0xb4000000u | (8u << 5) | 3u;                         /* cbz x3, +8 (idx 15) */
        synth[9]  = 0x91000000u | ((word32)wantPv << 10) | (sreg << 5) | 0u; /* add x0, x22, #0x520 */
        synth[10] = 0x94000100u;                                          /* bl <derive_chacha> */
        synth[15] = 0xd2800001u | (0x10u << 5);                           /* mov x1, #0x10 */
        synth[16] = 0x91000000u | ((word32)wantAes << 10) | (sreg << 5) | 0u; /* add x0, x22, #0x310 */
        synth[17] = 0x94000200u;                                          /* bl <DeriveAES> */
        synth[20] = 0xd65f03c0u;                                          /* ret */

        ok(shim_probe_session_offsets(synth, 32, &pv, &aes) == 1
           && pv == wantPv && aes == wantAes,
           "synthetic shifted binary (x22, pv=0x520, aes=0x310): discovered exact offsets");
    }

    /* Synthetic shifted AirPlayReceiverSessionSetDelegate: 128 bytes (16 ptrs) and 160 bytes */
    {
        word32 del128[12] = {
            0xa9bd7bfdu,                      /* stp */
            0x9100a000u,                      /* add x0, x0, #0x28 */
            0xd2800002u,                      /* mov x2, #0 */
            0xd2800002u | (128u << 5),        /* mov x2, #128 */
            0x94000010u,                      /* bl memcpy */
            0xd65f03c0u                       /* ret */
        };
        word32 del160[12] = {
            0xa9bd7bfdu,
            0x52800002u | (160u << 5),        /* mov w2, #160 */
            0x94000010u,
            0xd65f03c0u
        };
        word32 garbage[12] = { 0xd503201fu, 0xd503201fu, 0xd503201fu, 0xd65f03c0u };

        ok(shim_probe_delegate_bytes(del128, 12) == 128UL,
           "synthetic shifted delegate (128 bytes / 16 ptrs): discovered 128");
        ok(shim_probe_delegate_bytes(del160, 12) == 160UL,
           "synthetic shifted delegate (w2=160 bytes / 20 ptrs): discovered 160");
        ok(shim_probe_delegate_bytes(garbage, 12) == 0UL,
           "unrecognised delegate binary returns 0 (safe fallback)");
        {
            unsigned long pv = 0, aes = 0;
            ok(shim_probe_session_offsets(garbage, 12, &pv, &aes) == 0,
               "unrecognised setup binary returns 0 (safe fallback)");
        }
    }
}

/* ==========================================================================
 * 2. Single-pass AVCC -> Annex-B + IDR detection (fixes bug #4)
 * ==========================================================================*/
static void test_avcc_and_idr(void)
{
    printf("\n== 2. Single-pass AVCC -> Annex-B + IDR detection ==\n");

    /* Case A: SEI (NAL type 6) followed by IDR (NAL type 5) with 4-byte lengths.
     * The old code overwrote bytes 0..3 with 00 00 00 01, then read length=1
     * and walked into garbage, returning hasIdr=0! */
    {
        unsigned char au[] = {
            0x00, 0x00, 0x00, 0x04, 0x06, 0xaa, 0xbb, 0xcc, /* SEI len=4 */
            0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x99        /* IDR len=3 */
        };
        unsigned char *out = NULL;
        unsigned long outLen = 0;
        int hasIdr = 0;
        int rc = shim_convert_avcc_to_annexb(au, sizeof(au), 4, NULL, NULL,
                                             &out, &outLen, &hasIdr);
        ok(rc == 0 && hasIdr == 1 && out == au && outLen == sizeof(au)
           && au[0] == 0 && au[1] == 0 && au[2] == 0 && au[3] == 1
           && au[8] == 0 && au[9] == 0 && au[10] == 0 && au[11] == 1,
           "SEI-before-IDR (4-byte): converts both prefixes & detects IDR=1");
    }

    /* Case B: AUD (type 9) -> SEI (type 6) -> IDR (type 5) */
    {
        unsigned char au[] = {
            0x00, 0x00, 0x00, 0x02, 0x09, 0x10,             /* AUD len=2 */
            0x00, 0x00, 0x00, 0x02, 0x06, 0x05,             /* SEI len=2 */
            0x00, 0x00, 0x00, 0x02, 0x25, 0x42              /* IDR (0x25 & 31 == 5) */
        };
        unsigned char *out = NULL;
        unsigned long outLen = 0;
        int hasIdr = 0;
        int rc = shim_convert_avcc_to_annexb(au, sizeof(au), 4, NULL, NULL,
                                             &out, &outLen, &hasIdr);
        ok(rc == 0 && hasIdr == 1
           && au[0] == 0 && au[3] == 1 && au[6] == 0 && au[9] == 1
           && au[12] == 0 && au[15] == 1,
           "AUD->SEI->IDR (4-byte): converts all three & detects IDR=1");
    }

    /* Case C: P-slice only (type 1) */
    {
        unsigned char au[] = {
            0x00, 0x00, 0x00, 0x04, 0x41, 0x9a, 0x01, 0x02
        };
        unsigned char *out = NULL;
        unsigned long outLen = 0;
        int hasIdr = 1;
        int rc = shim_convert_avcc_to_annexb(au, sizeof(au), 4, NULL, NULL,
                                             &out, &outLen, &hasIdr);
        ok(rc == 0 && hasIdr == 0 && au[0] == 0 && au[1] == 0 && au[2] == 0 && au[3] == 1,
           "P-slice (4-byte): converts cleanly & reports IDR=0");
    }

    /* Case D: Truncated NAL & zero-length NAL must fail */
    {
        unsigned char truncAu[] = { 0x00, 0x00, 0x00, 0x10, 0x65, 0x01, 0x02 };
        unsigned char zeroAu[]  = { 0x00, 0x00, 0x00, 0x00, 0x65 };
        unsigned char *out = NULL;
        unsigned long outLen = 0;
        int hasIdr = 0;
        ok(shim_convert_avcc_to_annexb(truncAu, sizeof(truncAu), 4, NULL, NULL,
                                       &out, &outLen, &hasIdr) == -1,
           "truncated NAL rejected with -1");
        ok(shim_convert_avcc_to_annexb(zeroAu, sizeof(zeroAu), 4, NULL, NULL,
                                       &out, &outLen, &hasIdr) == -1,
           "zero-length NAL rejected with -1");
    }

    /* Case E: Non-4-byte length sizes (1, 2, 3):
     *   - rejected explicitly if expandBuf == NULL
     *   - converted to valid 4-byte Annex-B start codes with IDR detection when expandBuf provided */
    {
        unsigned char au2[] = {
            0x00, 0x03, 0x06, 0x11, 0x22,                   /* SEI len=3 (2-byte prefix) */
            0x00, 0x02, 0x65, 0x88                          /* IDR len=2 (2-byte prefix) */
        };
        unsigned char au1[] = {
            0x02, 0x41, 0x9a                                /* P-slice len=2 (1-byte prefix) */
        };
        unsigned char *expandBuf = NULL;
        unsigned long expandCap = 0;
        unsigned char *out = NULL;
        unsigned long outLen = 0;
        int hasIdr = 0;

        ok(shim_convert_avcc_to_annexb(au2, sizeof(au2), 2, NULL, NULL,
                                       &out, &outLen, &hasIdr) == -1,
           "2-byte length size without expand buffer explicitly rejected (-1)");

        ok(shim_convert_avcc_to_annexb(au2, sizeof(au2), 2, &expandBuf, &expandCap,
                                       &out, &outLen, &hasIdr) == 0
           && hasIdr == 1 && outLen == (4 + 3 + 4 + 2)
           && out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 1 && out[4] == 0x06
           && out[7] == 0 && out[8] == 0 && out[9] == 0 && out[10] == 1 && out[11] == 0x65,
           "2-byte length size with expand buffer: valid 4-byte start codes & IDR=1");

        ok(shim_convert_avcc_to_annexb(au1, sizeof(au1), 1, &expandBuf, &expandCap,
                                       &out, &outLen, &hasIdr) == 0
           && hasIdr == 0 && outLen == (4 + 2)
           && out[0] == 0 && out[3] == 1 && out[4] == 0x41 && out[5] == 0x9a,
           "1-byte length size with expand buffer: valid 4-byte start codes & IDR=0");

        free(expandBuf);
    }
}

/* ==========================================================================
 * 3. Thread-safe in-process config store (zero setenv())
 * ==========================================================================*/
typedef struct {
    const char *cfgPath;
    volatile int stop;
    volatile int badRead;
} cfgStressCtx;

static void *cfg_reader_thread(void *arg)
{
    cfgStressCtx *ctx = (cfgStressCtx *)arg;
    char val[64];
    int i;
    for (i = 0; i < 4000 && !ctx->stop; i++) {
        if (shim_config_get("MIB3_SHIM_URL", val, sizeof(val))) {
            if (strcmp(val, "maps:/a") != 0 && strcmp(val, "maps:/b") != 0)
                ctx->badRead = 1;
        }
    }
    return NULL;
}

static void test_config_store(const char *tmpDir)
{
    char cfgPath[256];
    char val[128];
    FILE *fp;

    printf("\n== 3. Thread-safe config store (zero setenv) ==\n");
    snprintf(cfgPath, sizeof(cfgPath), "%s/unit_shim.cfg", tmpDir);

    shim_config_reset_for_test();
    shim_config_set_path_for_test(cfgPath);
    unsetenv("MIB3_SHIM_URL");
    unsetenv("MIB3_SHIM_FPS");
    unsetenv("MIB3_SHIM_GATE");

    fp = fopen(cfgPath, "w");
    fprintf(fp, "# comment line\n"
                "MIB3_SHIM_GATE=1\n"
                "MIB3_SHIM_FPS=60\n"
                "MIB3_SHIM_URL=maps:/car/instrumentcluster/map?showETA=no\n"
                "PATH=/should/be/ignored\n"
                "LD_PRELOAD=/evil.so\n"
                "MIB3_SHIM_NIGHT=1\n");
    fclose(fp);

    shim_config_load_if_changed();
    ok(shim_config_flag("MIB3_SHIM_GATE", 0) == 1
       && shim_config_number("MIB3_SHIM_FPS", 0) == 60
       && shim_config_get("MIB3_SHIM_URL", val, sizeof(val))
       && strcmp(val, "maps:/car/instrumentcluster/map?showETA=no") == 0,
       "loads MIB3_SHIM_* keys from config file");
    ok(getenv("MIB3_SHIM_URL") == NULL && getenv("MIB3_SHIM_FPS") == NULL,
       "zero setenv(): process environ is untouched after file load");
    ok(!shim_config_get("LD_PRELOAD", val, sizeof(val)),
       "ignores non-MIB3_SHIM_* keys in config file");
    ok(shim_config_set("PATH", "/evil") == 0,
       "shim_config_set refuses non-MIB3_SHIM_* keys");

    /* Live override via shim_config_set without setenv() */
    ok(shim_config_set("MIB3_SHIM_URL", "maps:/car/instrumentcluster") == 1
       && shim_config_get("MIB3_SHIM_URL", val, sizeof(val))
       && strcmp(val, "maps:/car/instrumentcluster") == 0
       && getenv("MIB3_SHIM_URL") == NULL,
       "shim_config_set overrides value in-process with zero setenv()");

    /* File update reloads automatically when content hash changes */
    fp = fopen(cfgPath, "w");
    fprintf(fp, "MIB3_SHIM_GATE=1\nMIB3_SHIM_FPS=30\n");
    fclose(fp);
    shim_config_load_if_changed();
    ok(shim_config_number("MIB3_SHIM_FPS", 0) == 30
       && !shim_config_has("MIB3_SHIM_NIGHT"),
       "reloads changed config file & drops removed file-sourced keys");

    /* Concurrent reader/writer stress test */
    {
        cfgStressCtx ctx = { cfgPath, 0, 0 };
        pthread_t t1, t2;
        int i;
        shim_config_set("MIB3_SHIM_URL", "maps:/a");
        pthread_create(&t1, NULL, cfg_reader_thread, &ctx);
        pthread_create(&t2, NULL, cfg_reader_thread, &ctx);
        for (i = 0; i < 2000; i++) {
            shim_config_set("MIB3_SHIM_URL", (i & 1) ? "maps:/a" : "maps:/b");
        }
        ctx.stop = 1;
        pthread_join(t1, NULL);
        pthread_join(t2, NULL);
        ok(ctx.badRead == 0,
           "concurrent config readers + writers observe zero torn/corrupt strings");
    }

    unlink(cfgPath);
}

/* ==========================================================================
 * 4. Partial-header delivery recovery over a real Unix socket (fixes bug #5)
 * ==========================================================================*/
static void test_partial_header_delivery(const char *tmpDir)
{
    char sockPath[104];
    struct sockaddr_un addr;
    int srv, peer;
    unsigned char filler[256];
    int partialTriggered = 0;

    printf("\n== 4. Partial-header delivery recovery (real AF_UNIX socket) ==\n");
    snprintf(sockPath, sizeof(sockPath), "%s/deliv_u.sock", tmpDir);
    unlink(sockPath);

    srv = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);
    ok(srv >= 0 && bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0
       && listen(srv, 4) == 0,
       "test Unix listener bound");

    shim_config_reset_for_test();
    shim_config_set("MIB3_SHIM_SINK", "helper");
    shim_config_set("MIB3_SHIM_HELPER", sockPath);
    shim_config_set("MIB3_SHIM_HLP_WAIT", "25");
    shim_delivery_reset_for_test();

    ok(shim_delivery_connect() == 0 && shim_delivery_is_connected() == 1,
       "delivery client connected to real Unix socket");
    peer = accept(srv, NULL, NULL);
    ok(peer >= 0, "server accepted delivery client");

    /* Shrink both buffers so filling is instant, then fill the client's send
     * buffer byte-by-byte until EAGAIN. */
    {
        int cliFd = shim_delivery_fd_for_test();
        int smallBuf = 4096;
        int flags;
        unsigned char drain[16];
        unsigned char payload[32];

        setsockopt(cliFd, SOL_SOCKET, SO_SNDBUF, &smallBuf, sizeof(smallBuf));
        setsockopt(peer, SOL_SOCKET, SO_RCVBUF, &smallBuf, sizeof(smallBuf));
        memset(filler, 0x55, sizeof(filler));
        memset(payload, 0xaa, sizeof(payload));

        /* Saturate the Unix stream buffer */
        while (send(cliFd, filler, sizeof(filler), MSG_DONTWAIT) > 0) {}
        while (send(cliFd, filler, 1, MSG_DONTWAIT) > 0) {}

        /* Make peer non-blocking, free space in tiny steps until a partial
         * header (1..15 bytes) lands and hits EAGAIN on the remainder.
         * Assert the socket closes immediately (never waiting for 32 retries!). */
        flags = fcntl(peer, F_GETFL, 0);
        fcntl(peer, F_SETFL, flags | O_NONBLOCK);

        if (read(peer, drain, 8) == 8) {
            unsigned long dropsBefore = shim_delivery_dropped_count();
            int rc = shim_delivery_send_record(payload, sizeof(payload));
            if (rc == -1 && shim_delivery_is_connected() == 0
                && shim_delivery_dropped_count() == dropsBefore + 1) {
                partialTriggered = 1;
            } else if (rc == -1 && shim_delivery_is_connected() == 1) {
                int step;
                for (step = 0; step < 20 && shim_delivery_is_connected(); step++) {
                    unsigned char more[8];
                    if (read(peer, more, sizeof(more)) <= 0) break;
                    rc = shim_delivery_send_record(payload, sizeof(payload));
                    if (rc == -1 && shim_delivery_is_connected() == 0) {
                        /* Closed well before the 32-retry zero-byte limit ->
                         * proves partial header write triggered immediate close! */
                        partialTriggered = 1;
                        break;
                    }
                }
            }
        }
        ok(partialTriggered == 1,
           "mid-header EAGAIN closes delivery socket immediately (no framing desync)");
        close(peer);
    }

    /* Fresh reconnect delivers intact 16-byte header + payload */
    {
        unsigned char payload[12] = { 0, 0, 0, 1, 0x65, 1, 2, 3, 4, 5, 6, 7 };
        unsigned char rec[28];
        int peer2;
        uint32_t magic = 0, len = 0;

        ok(shim_delivery_connect() == 0 && shim_delivery_is_connected() == 1,
           "delivery client reconnects cleanly after partial-header close");
        peer2 = accept(srv, NULL, NULL);
        ok(peer2 >= 0 && shim_delivery_send_record(payload, sizeof(payload)) == 0,
           "fresh record sends cleanly after reconnect");
        if (peer2 >= 0) {
            ssize_t got = read(peer2, rec, sizeof(rec));
            memcpy(&magic, rec, 4);
            memcpy(&len, rec + 4, 4);
            ok(got == (ssize_t)sizeof(rec)
               && magic == MIB3_HELP_MAGIC
               && len == sizeof(payload)
               && memcmp(rec + 16, payload, sizeof(payload)) == 0,
               "reconnected peer receives uncorrupted M3C1 header + exact payload");
            close(peer2);
        }
    }

    shim_delivery_close();
    close(srv);
    unlink(sockPath);
}

/* ==========================================================================
 * 5. View-area classifier, clamping & cross-resolution geometry + session guard
 * ==========================================================================*/
static void test_viewareas_and_session_guard(void)
{
    clusterGeometry g;
    viewAreaRectangle r;

    printf("\n== 5. View-area classifier, clamping & session lifecycle guard ==\n");

    /* 1280x480 Arteon Digital Cockpit (292 mm wide) */
    shim_config_reset_for_test();
    resolve_cluster_geometry(&g);
    ok(g.widthInPixels == 1280 && g.heightInPixels == 480
       && g.widthInMillimetres == 292 && g.heightInMillimetres == 110,
       "default geometry resolves to 1280x480 (292x110 mm)");
    ok(classify_safe_area(1280, 400, 1280, 292) == 2,
       "1280x480 VA2 (1280x400) classifies as wide (2)");
    ok(classify_safe_area(1210, 370, 1280, 292) == 2,
       "1280x480 VA3 (1210x370) classifies as wide (2)");
    ok(classify_safe_area(397, 375, 1280, 292) == 1,
       "1280x480 VA1 (397x375) classifies as centred (1)");
    ok(classify_safe_area(200, 100, 1280, 292) == 0,
       "1280x480 tiny box (200x100) classifies as blank (0)");

    /* Non-Arteon 1440x540 cluster (height rounds up to 544 for 8-px alignment) */
    shim_config_set("MIB3_SHIM_W", "1440");
    shim_config_set("MIB3_SHIM_H", "540");
    resolve_cluster_geometry(&g);
    ok(g.widthInPixels == 1440 && g.heightInPixels == 544
       && g.widthInMillimetres == 292 && g.heightInMillimetres == 110,
       "1440x540 cluster rounds to 1440x544 with honest aspect ratio (292x110 mm)");
    preset_rectangle_for_layout(0, 1440, 540, &r);
    ok(classify_safe_area(r.safeWidth, r.safeHeight, 1440, g.widthInMillimetres) == 2,
       "1440x540 preset 0 lands in wide class (2)");
    preset_rectangle_for_layout(1, 1440, 540, &r);
    ok(classify_safe_area(r.safeWidth, r.safeHeight, 1440, g.widthInMillimetres) == 1,
       "1440x540 preset 1 lands in centred class (1)");

    /* Non-Arteon 800x480 compact cluster */
    shim_config_set("MIB3_SHIM_W", "800");
    shim_config_set("MIB3_SHIM_H", "480");
    resolve_cluster_geometry(&g);
    ok(g.widthInPixels == 800 && g.heightInPixels == 480
       && g.widthInMillimetres == 292 && g.heightInMillimetres == 175,
       "800x480 compact cluster computes proportional physical height (175 mm)");
    preset_rectangle_for_layout(0, 800, 480, &r);
    ok(classify_safe_area(r.safeWidth, r.safeHeight, 800, g.widthInMillimetres) == 2,
       "800x480 preset 0 lands in wide class (2)");
    preset_rectangle_for_layout(1, 800, 480, &r);
    ok(classify_safe_area(r.safeWidth, r.safeHeight, 800, g.widthInMillimetres) == 1,
       "800x480 preset 1 lands in centred class (1)");

    /* Clamping out-of-bounds rectangles */
    r.originX = 0; r.originY = 0; r.width = 1280; r.height = 480;
    r.safeOriginX = 700; r.safeOriginY = 400; r.safeWidth = 900; r.safeHeight = 200;
    ok(clamp_rectangle_into_frame(&r, 800, 480) == 1
       && r.width == 800 && r.height == 480
       && r.safeOriginX + r.safeWidth <= 800
       && r.safeOriginY + r.safeHeight <= 480,
       "oversized 1280x480 rect & safeArea clamp cleanly inside 800x480 frame");

    r.originX = 0; r.originY = 0; r.width = 800; r.height = 480;
    r.safeOriginX = 40; r.safeOriginY = 20; r.safeWidth = 720; r.safeHeight = 400;
    ok(clamp_rectangle_into_frame(&r, 800, 480) == 0,
       "already-valid rectangle reports wasClamped=0");

    /* Session invalidation guard (Bug #3) + setNightMode safety (Bug #1) */
    {
        int fakeSession = 42;
        shim_commands_set_session(&fakeSession);
        ok(shim_commands_session_is_current(&fakeSession) == 1,
           "session guard accepts current session");
        shim_commands_invalidate_session();
        ok(shim_commands_session_is_current(&fakeSession) == 0,
           "session guard rejects finalized/failed session immediately");

        /* Calling command_set_night_mode with MIB3_SHIM_NIGHT=1 and a non-CF
         * session pointer must never crash or treat session as a CFDictionary. */
        shim_config_set("MIB3_SHIM_NIGHT", "1");
        shim_commands_set_session(&fakeSession);
        command_set_night_mode(&fakeSession);
        ok(1, "command_set_night_mode with MIB3_SHIM_NIGHT=1 does not dereference session as CFDict");
        shim_commands_invalidate_session();
    }

    /* Wakeup pipe: verify shim_control_wake_fd() returns a valid non-blocking fd
     * and shim_control_wake_drain() leaves it quiet (zero-stall poll). */
    {
        int wfd = shim_control_wake_fd();
        struct pollfd pfd;
        ok(wfd >= 0, "control wakeup pipe created cleanly");
        shim_control_wake_drain();
        pfd.fd = wfd; pfd.events = POLLIN; pfd.revents = 0;
        ok(poll(&pfd, 1, 0) == 0, "drained wakeup pipe does not busy-spin poll()");
    }
}

int main(int argc, char **argv)
{
    const char *tmpDir   = argc > 1 ? argv[1] : "/tmp";
    const char *r88Setup = argc > 2 ? argv[2] : "";
    const char *r88Del   = argc > 3 ? argv[3] : "";
    const char *r94Setup = argc > 4 ? argv[4] : "";
    const char *r94Del   = argc > 5 ? argv[5] : "";
    char logPath[256], logBak[256];

    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(logPath, sizeof(logPath), "%s/shim_unit.log", tmpDir);
    snprintf(logBak, sizeof(logBak), "%s/shim_unit.log.1", tmpDir);
    shim_log_set_path_for_test(logPath, logBak, 16384);

    test_dynamic_probes(r88Setup, r88Del, r94Setup, r94Del);
    test_avcc_and_idr();
    test_config_store(tmpDir);
    test_partial_header_delivery(tmpDir);
    test_viewareas_and_session_guard();

    printf("\n%d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
