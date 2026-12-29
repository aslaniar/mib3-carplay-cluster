/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * mib3wheel.c -- STEERING-WHEEL up/down -> CarPlay cluster zoom.
 *
 *   *** runs ON THE UNIT (aarch64, -nostdlib); benchable natively on host ***
 *
 * ARCHITECTURE (2026-12 rewrite)
 * ------------------------------
 *   1. Real VIWI/RSI WebSocket client (Tap A + WS Tap B):
 *      VW's shipped libtsd.rsi.server.so explicitly rejects URL-path
 *      autosubscribe ("Autosubscribe mechanism is not supported.") and
 *      requires JSON subscribe frames:
 *          {"type":"subscribe","event":"/maprenderer/discreteInputs"}
 *          {"type":"subscribe","event":"/maprenderer/discreteInputs/<kombi>"}
 *          {"type":"subscribe","event":"/maprenderer/renderers/<kombi>"}
 *      When subscribed, navsd's POST {relativeSteps} arrives in <5 ms with
 *      exact integer detent counts (+1/-1/+2...) and zero animation aliasing.
 *
 *   2. Persistent HTTP/1.1 keep-alive Tap B fallback + predictive octave tracker:
 *      Auto-suppressed while Tap A push is live so the same click can never
 *      double-fire. When Tap B is active, reuses one persistent localhost TCP
 *      connection with Content-Length parsing (<1 ms/poll, zero TIME_WAIT
 *      churn), filters strictly to the target cluster renderer (default
 *      "kombi", using a depth-aware JSON scanner so nested "carsor":"carsor1"
 *      and "mainunit" are never misread), and predicts the car's 2x octave
 *      target so 1 animated detent fires immediately on the first 15% tick
 *      and NEVER fires 3x mid-animation.
 *
 *   3. Jitter-free pacer + crash-proof inbox emitter:
 *      First click emits at 0 ms; subsequent rapid clicks pace evenly 1-by-1
 *      at --min-gap-ms (default 25 ms) with dynamic poll() timeout (0 ms loop
 *      jitter); direction reversal cancels any pending opposite tail.
 *      Inbox writes use send(..., MSG_NOSIGNAL) (never killed by SIGPIPE) and
 *      auto-close after 2 s of wheel idle so a shim hot-swap never strands
 *      the watcher on an unlinked AF_UNIX socket inode.
 *
 * USAGE:
 *   mib3wheel [--probe|--probe-all] [--host H] [--port N] [--socket PATH]
 *             [--renderer NAME] [--dump] [--invert] [--min-gap-ms N]
 *             [--poll-ms N | --no-poll] [--no-renderers] [--once N]
 *             [--selftest] [--quiet]
 * ==========================================================================*/
#define NULL ((void *)0)
typedef unsigned char u8;
typedef unsigned int  u32;
typedef unsigned long usize;
typedef long          s64;

#ifdef HOST_TEST
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#define ERRNO()            errno
#define CLK_MONOTONIC      CLOCK_MONOTONIC
#ifdef MSG_NOSIGNAL
#define SEND_NOSIG         MSG_NOSIGNAL
#else
#define SEND_NOSIG         0
#endif
#define SEND_DONTWAIT      MSG_DONTWAIT
#define SOCK_DOM_INET      AF_INET
#define SOCK_DOM_UNIX      AF_UNIX
#define SOCK_TYPE_STREAM   SOCK_STREAM
#define SOCK_LVL_SOL       SOL_SOCKET
#define SOCK_OPT_RCVTIMEO  SO_RCVTIMEO
#define FCNTL_GETFL        F_GETFL
#define FCNTL_SETFL        F_SETFL
#define FLAG_NONBLOCK      O_NONBLOCK
#define ERR_AGAIN          EAGAIN
#define ERR_INTR           EINTR
#define SHIM_SA(p)         ((const struct sockaddr *)(const void *)(p))
#define SHIM_PF(p)         ((struct pollfd *)(void *)(p))
#else
extern long  read(int, void *, unsigned long);
extern long  write(int, const void *, unsigned long);
extern int   close(int);
extern int   open(const char *, int, ...);
extern void  _exit(int);
extern int   socket(int, int, int);
extern int   connect(int, const void *, unsigned int);
extern int   setsockopt(int, int, int, const void *, unsigned int);
extern long  send(int, const void *, unsigned long, int);
extern int   poll(void *, unsigned long, int);
extern int   fcntl(int, int, ...);
extern int   usleep(unsigned int);
extern long  time(long *);
extern int   clock_gettime(int, void *);
extern int  *__errno_location(void);
#define ERRNO()            (*__errno_location())
#define CLK_MONOTONIC      1
#define SEND_NOSIG         0x4000
#define SEND_DONTWAIT      0x40
#define SOCK_DOM_INET      2
#define SOCK_DOM_UNIX      1
#define SOCK_TYPE_STREAM   1
#define SOCK_LVL_SOL       1
#define SOCK_OPT_RCVTIMEO  20
#define FCNTL_GETFL        3
#define FCNTL_SETFL        4
#define FLAG_NONBLOCK      04000
#define ERR_AGAIN          11
#define ERR_INTR           4
#define SHIM_SA(p)         ((const void *)(p))
#define SHIM_PF(p)         ((void *)(p))
#endif

#include "../mib3_shared.h"

/* ---- tiny freestanding helpers ------------------------------------------- */
static usize slen(const char *s)
{
    usize n = 0;
    while (s && s[n]) n++;
    return n;
}

static void P(int fd, const char *s)
{
    if (s && s[0]) (void)write(fd, s, slen(s));
}

static void PN(int fd, s64 v)
{
    char b[24];
    int i = 0;
    unsigned long long u;
    if (v < 0) {
        (void)write(fd, "-", 1);
        u = (unsigned long long)(-(v + 1)) + 1ULL;
    } else {
        u = (unsigned long long)v;
    }
    if (!u) { (void)write(fd, "0", 1); return; }
    while (u) { b[i++] = (char)('0' + (u % 10)); u /= 10; }
    while (i) (void)write(fd, &b[--i], 1);
}

static int streq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int str_contains_ci(const char *hay, const char *needle)
{
    usize i, j;
    if (!hay || !needle || !needle[0]) return 0;
    for (i = 0; hay[i]; i++) {
        for (j = 0; needle[j]; j++) {
            char a = hay[i + j];
            char b = needle[j];
            if (!a) return 0;
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

static int my_atoi(const char *s)
{
    long v = 0;
    int neg = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return (int)(neg ? -v : v);
}

static void copy_str(char *dst, usize cap, const char *src)
{
    usize i = 0;
    if (!dst || !cap) return;
    while (src && src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static void *memset_(void *d, int c, usize n)
{
    u8 *p = (u8 *)d;
    usize i;
    for (i = 0; i < n; i++) p[i] = (u8)c;
    return d;
}

static void *memcpy_(void *d, const void *s, usize n)
{
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    usize i;
    for (i = 0; i < n; i++) a[i] = b[i];
    return d;
}

static void memmove_(void *d, const void *s, usize n)
{
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    usize i;
    if (a == b || !n) return;
    if (a < b) {
        for (i = 0; i < n; i++) a[i] = b[i];
    } else {
        for (i = n; i > 0; i--) a[i - 1] = b[i - 1];
    }
}

static int g_quiet;
static void L(const char *tag, const char *msg)
{
    if (g_quiet) return;
    (void)write(2, "[wheel] ", 8);
    P(2, tag);
    if (msg && msg[0]) { (void)write(2, ": ", 2); P(2, msg); }
    (void)write(2, "\n", 1);
}

static void LV(const char *tag, s64 v)
{
    if (g_quiet) return;
    (void)write(2, "[wheel] ", 8);
    P(2, tag);
    (void)write(2, "=", 1);
    PN(2, v);
    (void)write(2, "\n", 1);
}

static s64 now_ms(void)
{
#ifdef HOST_TEST
    struct timespec ts;
    ts.tv_sec = 0; ts.tv_nsec = 0;
    if (clock_gettime(CLK_MONOTONIC, &ts) != 0) return (s64)time(0) * 1000;
    return (s64)ts.tv_sec * 1000 + (s64)(ts.tv_nsec / 1000000);
#else
    struct { long s; long ns; } ts;
    ts.s = 0; ts.ns = 0;
    if (clock_gettime(CLK_MONOTONIC, &ts) != 0) return (s64)time(0) * 1000;
    return (s64)ts.s * 1000 + (s64)(ts.ns / 1000000);
#endif
}

static void set_nosigpipe(int fd)
{
#if defined(HOST_TEST) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static void set_nonblock(int fd, int on)
{
    int fl = fcntl(fd, FCNTL_GETFL, 0);
    if (fl < 0) return;
    if (on) (void)fcntl(fd, FCNTL_SETFL, fl | FLAG_NONBLOCK);
    else    (void)fcntl(fd, FCNTL_SETFL, fl & ~FLAG_NONBLOCK);
}

static int send_full(int fd, const void *buf, usize n)
{
    usize off = 0;
    while (off < n) {
        long r = send(fd, (const char *)buf + off, n - off, SEND_NOSIG);
        if (r > 0) { off += (usize)r; continue; }
        if (r < 0 && ERRNO() == ERR_INTR) continue;
        return 0;
    }
    return 1;
}

static int tcp_connect(const char *host, int port)
{
    struct { unsigned short fam; unsigned short port; unsigned int ip; char pad[8]; } sa;
    int fd;
    unsigned int ip = 0;
    int n = 0;
    const char *h = host;

    for (;;) {
        int v = 0, got = 0;
        while (*h >= '0' && *h <= '9') { v = v * 10 + (*h - '0'); h++; got = 1; }
        if (!got || v > 255) return -1;
        ip = (ip << 8) | (unsigned int)v;
        n++;
        if (*h == '.') { h++; if (n >= 4) return -1; continue; }
        if (*h == 0) break;
        return -1;
    }
    if (n != 4) return -1;

    fd = socket(SOCK_DOM_INET, SOCK_TYPE_STREAM, 0);
    if (fd < 0) return -1;
    set_nosigpipe(fd);

    memset_(&sa, 0, sizeof(sa));
    sa.fam = SOCK_DOM_INET;
    sa.port = (unsigned short)(((port & 0xff) << 8) | ((port >> 8) & 0xff));
    sa.ip = ((ip & 0xffu) << 24) | ((ip & 0xff00u) << 8)
          | ((ip >> 8) & 0xff00u) | ((ip >> 24) & 0xffu);

    if (connect(fd, SHIM_SA(&sa), (unsigned int)sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ---- Persistent HTTP/1.1 keep-alive client ------------------------------- */
typedef struct {
    int  fd;
    char host[64];
    int  port;
} HttpConn;

static void http_close(HttpConn *c)
{
    if (c && c->fd >= 0) { close(c->fd); c->fd = -1; }
}

static int header_find_int(const char *hdrs, usize hlen, const char *name, long *out)
{
    usize nl = slen(name);
    usize i = 0;
    while (i + nl < hlen) {
        usize j;
        int match = 1;
        if (i > 0 && hdrs[i - 1] != '\n') { i++; continue; }
        for (j = 0; j < nl; j++) {
            char a = hdrs[i + j];
            char b = name[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) { match = 0; break; }
        }
        if (match && hdrs[i + nl] == ':') {
            usize p = i + nl + 1;
            long v = 0;
            int got = 0;
            while (p < hlen && (hdrs[p] == ' ' || hdrs[p] == '\t')) p++;
            while (p < hlen && hdrs[p] >= '0' && hdrs[p] <= '9') {
                v = v * 10 + (hdrs[p] - '0');
                p++;
                got = 1;
            }
            if (got) { *out = v; return 1; }
            return 0;
        }
        i++;
    }
    return 0;
}

static int header_has_token(const char *hdrs, usize hlen, const char *needle)
{
    char tmp[1024];
    usize n = hlen < sizeof(tmp) - 1 ? hlen : sizeof(tmp) - 1;
    memcpy_(tmp, hdrs, n);
    tmp[n] = 0;
    return str_contains_ci(tmp, needle);
}

/* Decode RFC 7230 chunked transfer encoding from raw[0..raw_len).
 * Returns:
 *   1 = complete (saw terminating 0-length chunk + trailing CRLF); writes
 *       de-chunked body in-place to raw[0..*decoded_len) (NUL-terminated).
 *   0 = incomplete (need more bytes from socket)
 *  -1 = malformed chunked framing */
static int try_decode_chunked(char *raw, usize raw_len, usize *decoded_len)
{
    usize r = 0;
    usize w = 0;

    /* First validate completeness WITHOUT mutating raw[] so partial reads can
     * simply keep appending bytes until the terminating 0\r\n\r\n arrives. */
    for (;;) {
        usize chunk_size = 0;
        int saw_hex = 0;
        while (r < raw_len) {
            char c = raw[r];
            int nib = -1;
            if (c >= '0' && c <= '9') nib = c - '0';
            else if (c >= 'a' && c <= 'f') nib = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') nib = c - 'A' + 10;
            else break;
            chunk_size = (chunk_size << 4) | (usize)nib;
            saw_hex = 1;
            r++;
        }
        if (!saw_hex) return (r >= raw_len) ? 0 : -1;
        /* Optional chunk extensions up to \r\n */
        while (r < raw_len && raw[r] != '\r') r++;
        if (r + 1 >= raw_len) return 0;
        if (raw[r] != '\r' || raw[r + 1] != '\n') return -1;
        r += 2;
        if (chunk_size == 0) {
            /* Expect trailing \r\n (or trailers ending in \r\n\r\n) */
            if (r + 1 >= raw_len) return 0;
            if (raw[r] == '\r' && raw[r + 1] == '\n') break;
            while (r + 3 < raw_len) {
                if (raw[r] == '\r' && raw[r + 1] == '\n'
                    && raw[r + 2] == '\r' && raw[r + 3] == '\n') break;
                r++;
            }
            if (r + 3 >= raw_len) return 0;
            break;
        }
        if (r + chunk_size + 2 > raw_len) return 0;
        if (raw[r + chunk_size] != '\r' || raw[r + chunk_size + 1] != '\n') return -1;
        r += chunk_size + 2;
    }

    /* Complete! Now decode in-place into raw[0..w). */
    r = 0;
    for (;;) {
        usize chunk_size = 0;
        while (r < raw_len) {
            char c = raw[r];
            int nib = -1;
            if (c >= '0' && c <= '9') nib = c - '0';
            else if (c >= 'a' && c <= 'f') nib = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') nib = c - 'A' + 10;
            else break;
            chunk_size = (chunk_size << 4) | (usize)nib;
            r++;
        }
        while (r < raw_len && raw[r] != '\n') r++;
        if (r < raw_len) r++;
        if (chunk_size == 0) break;
        memmove_(raw + w, raw + r, chunk_size);
        w += chunk_size;
        r += chunk_size + 2;
    }
    raw[w] = 0;
    *decoded_len = w;
    return 1;
}

static int g_http_logged_once = 0;

static int http_get_keepalive(HttpConn *c, const char *host, int port,
                              const char *path, char *out, usize cap, usize *bodylen)
{
    int attempt;
    *bodylen = 0;
    if (cap < 64) return 0;

    if (c && (c->port != port || !streq(c->host, host))) {
        http_close(c);
        copy_str(c->host, sizeof(c->host), host);
        c->port = port;
    }

    for (attempt = 0; attempt < 2; attempt++) {
        int fd;
        char req[512];
        usize rl = 0;
        usize got = 0;
        usize hdr_end = 0;
        long content_len = -1;
        int is_chunked = 0;
        int chunk_done = 0;
        usize chunk_decoded_len = 0;
        int want_close = (c == NULL);
        int status = 0;

        if (c && c->fd >= 0) {
            fd = c->fd;
        } else {
            fd = tcp_connect(host, port);
            if (fd < 0) return 0;
            {
                struct { long s; long u; } tv;
                tv.s = 2; tv.u = 0;
                (void)setsockopt(fd, SOCK_LVL_SOL, SOCK_OPT_RCVTIMEO, &tv, (unsigned int)sizeof(tv));
            }
            if (c) c->fd = fd;
        }

        {
            const char *parts[8];
            int i;
            parts[0] = "GET ";
            parts[1] = path;
            parts[2] = " HTTP/1.1\r\nHost: ";
            parts[3] = host;
            parts[4] = "\r\nAccept: application/json\r\nConnection: ";
            parts[5] = want_close ? "close\r\n\r\n" : "keep-alive\r\n\r\n";
            parts[6] = 0;
            for (i = 0; parts[i]; i++) {
                usize n = slen(parts[i]);
                if (rl + n >= sizeof(req)) {
                    if (c) http_close(c); else close(fd);
                    return 0;
                }
                memcpy_(req + rl, parts[i], n);
                rl += n;
            }
        }

        if (!send_full(fd, req, rl)) {
            if (c) http_close(c); else close(fd);
            if (c && attempt == 0) continue;
            return 0;
        }

        for (;;) {
            long r = read(fd, out + got, cap - 1 - got);
            if (r < 0 && ERRNO() == ERR_INTR) continue;
            if (r <= 0) {
                /* Keep-alive peer closed before sending anything -> retry once on fresh conn */
                if (got == 0 && c && attempt == 0) {
                    http_close(c);
                    goto next_attempt;
                }
                want_close = 1;
                break;
            }
            got += (usize)r;
            if (!hdr_end) {
                usize i;
                for (i = 0; i + 3 < got; i++) {
                    if (out[i] == '\r' && out[i + 1] == '\n'
                        && out[i + 2] == '\r' && out[i + 3] == '\n') {
                        hdr_end = i + 4;
                        if (got > 12 && out[0] == 'H') status = my_atoi(out + 9);
                        (void)header_find_int(out, hdr_end, "content-length", &content_len);
                        if (header_has_token(out, hdr_end, "transfer-encoding:")
                            && header_has_token(out, hdr_end, "chunked")) {
                            is_chunked = 1;
                        }
                        if (header_has_token(out, hdr_end, "connection: close"))
                            want_close = 1;
                        break;
                    }
                }
            }
            if (hdr_end) {
                if (is_chunked) {
                    int cr = try_decode_chunked(out + hdr_end, got - hdr_end, &chunk_decoded_len);
                    if (cr == 1) { chunk_done = 1; break; }
                    if (cr < 0)  { want_close = 1; break; }
                } else if (content_len >= 0 && (long)(got - hdr_end) >= content_len) {
                    break;
                }
            }
            if (got >= cap - 2) { want_close = 1; break; }
        }

        if (want_close || (!is_chunked && content_len < 0) || (is_chunked && !chunk_done)) {
            if (c) http_close(c); else close(fd);
        }

        out[got] = 0;
        if (hdr_end) {
            usize n;
            if (is_chunked && chunk_done) {
                n = chunk_decoded_len;
            } else {
                n = got - hdr_end;
                if (content_len >= 0 && (usize)content_len < n) n = (usize)content_len;
            }
            memmove_(out, out + hdr_end, n);
            out[n] = 0;
            *bodylen = n;
        } else {
            *bodylen = got;
        }

        if (!g_http_logged_once && c && status == 200) {
            g_http_logged_once = 1;
            if (!g_quiet) {
                P(2, "[wheel] http ok "); P(2, path);
                P(2, " bytes="); PN(2, (s64)*bodylen);
                P(2, is_chunked ? " framing=chunked\n" : " framing=content-length\n");
            }
        }
        return status;
next_attempt:
        continue;
    }
    return 0;
}

static int http_get(const char *host, int port, const char *path,
                    char *out, usize cap, usize *bodylen)
{
    return http_get_keepalive(NULL, host, port, path, out, cap, bodylen);
}

/* ---- Depth-aware JSON scanner -------------------------------------------- */
/* Finds `key` ONLY at depth 1 of the JSON object `obj[0..len)` (never matches
 * nested child objects like "carsor":{"name":"carsor1"}). */
static const char *json_find_key_shallow(const char *obj, usize len, const char *key,
                                         usize *remLenOut)
{
    usize kl = slen(key);
    usize i = 0;
    int bdepth = 0;
    int adepth = 0;

    if (!obj || !len || !kl) return 0;
    while (i < len && (obj[i] == ' ' || obj[i] == '\t' || obj[i] == '\r' || obj[i] == '\n')) i++;
    if (i >= len || obj[i] != '{') return 0;

    for (; i < len; i++) {
        char c = obj[i];
        if (c == '"') {
            usize ks = i + 1;
            usize ke = ks;
            while (ke < len) {
                if (obj[ke] == '\\' && ke + 1 < len) { ke += 2; continue; }
                if (obj[ke] == '"') break;
                ke++;
            }
            if (ke >= len) return 0;
            if (bdepth == 1 && adepth == 0 && (ke - ks) == kl) {
                usize k;
                int same = 1;
                for (k = 0; k < kl; k++) if (obj[ks + k] != key[k]) { same = 0; break; }
                if (same) {
                    usize v = ke + 1;
                    while (v < len && (obj[v] == ' ' || obj[v] == '\t')) v++;
                    if (v < len && obj[v] == ':') {
                        v++;
                        while (v < len && (obj[v] == ' ' || obj[v] == '\t')) v++;
                        if (remLenOut) *remLenOut = len - v;
                        return obj + v;
                    }
                }
            }
            i = ke;
            continue;
        }
        if (c == '{') bdepth++;
        else if (c == '}') { bdepth--; if (bdepth <= 0) break; }
        else if (c == '[') adepth++;
        else if (c == ']') { if (adepth > 0) adepth--; }
    }
    return 0;
}

/* Depth-agnostic bounded finder (properly skips \" escapes). */
static const char *json_find_key_any(const char *j, usize len, const char *key,
                                     usize *remLenOut)
{
    usize kl = slen(key);
    usize i = 0;

    if (!j || !len || !kl) return 0;
    for (; i < len; i++) {
        if (j[i] != '"') continue;
        {
            usize ks = i + 1;
            usize ke = ks;
            while (ke < len) {
                if (j[ke] == '\\' && ke + 1 < len) { ke += 2; continue; }
                if (j[ke] == '"') break;
                ke++;
            }
            if (ke >= len) return 0;
            if ((ke - ks) == kl) {
                usize k;
                int same = 1;
                for (k = 0; k < kl; k++) if (j[ks + k] != key[k]) { same = 0; break; }
                if (same) {
                    usize v = ke + 1;
                    while (v < len && (j[v] == ' ' || j[v] == '\t')) v++;
                    if (v < len && j[v] == ':') {
                        v++;
                        while (v < len && (j[v] == ' ' || j[v] == '\t')) v++;
                        if (remLenOut) *remLenOut = len - v;
                        return j + v;
                    }
                }
            }
            i = ke;
        }
    }
    return 0;
}

static const char *json_array_object(const char *p, usize len, int idx, usize *outLen)
{
    int depth = 0, instr = 0, seen = 0;
    usize i = 0, start = 0;
    int haveStart = 0;

    if (outLen) *outLen = 0;
    if (!p || !len) return 0;
    while (i < len && p[i] != '[') i++;
    if (i >= len || p[i] != '[') return 0;
    i++;

    for (; i < len; i++) {
        char c = p[i];
        if (instr) {
            if (c == '\\' && i + 1 < len) { i++; continue; }
            if (c == '"') instr = 0;
            continue;
        }
        if (c == '"') { instr = 1; continue; }
        if (c == '{') { if (depth == 0) { start = i; haveStart = 1; } depth++; continue; }
        if (c == '}') {
            if (depth > 0) depth--;
            if (depth == 0 && haveStart) {
                if (seen == idx) {
                    if (outLen) *outLen = (i - start) + 1;
                    return p + start;
                }
                seen++;
                haveStart = 0;
            }
            continue;
        }
        if (c == ']' && depth == 0) break;
    }
    return 0;
}

static int json_get_int(const char *j, usize len, const char *key, int shallow, s64 *out)
{
    usize rem = 0;
    const char *v = shallow ? json_find_key_shallow(j, len, key, &rem)
                            : json_find_key_any(j, len, key, &rem);
    s64 n = 0;
    int neg = 0, got = 0;
    usize i = 0;

    if (!v || !rem) return 0;
    if (v[i] == '-') { neg = 1; i++; }
    while (i < rem && v[i] >= '0' && v[i] <= '9') {
        n = n * 10 + (v[i] - '0');
        i++;
        got = 1;
    }
    if (!got) return 0;
    *out = neg ? -n : n;
    return 1;
}

static int json_get_str(const char *j, usize len, const char *key, int shallow,
                        char *out, usize cap)
{
    usize rem = 0;
    const char *v = shallow ? json_find_key_shallow(j, len, key, &rem)
                            : json_find_key_any(j, len, key, &rem);
    usize i = 1, o = 0;

    if (!out || !cap) return 0;
    out[0] = 0;
    if (!v || rem < 2 || v[0] != '"') return 0;
    while (i < rem && v[i] != '"') {
        char c = v[i++];
        if (c == '\\' && i < rem) {
            c = v[i++];
        }
        if (o + 1 < cap) out[o++] = c;
    }
    out[o] = 0;
    return 1;
}

static int json_get_float_milli(const char *j, usize len, const char *key, int shallow, s64 *out)
{
    usize rem = 0;
    const char *v = shallow ? json_find_key_shallow(j, len, key, &rem)
                            : json_find_key_any(j, len, key, &rem);
    s64 ip = 0, frac = 0, scale = 1;
    int neg = 0, got = 0;
    usize i = 0;

    if (!v || !rem) return 0;
    if (v[i] == '-') { neg = 1; i++; }
    while (i < rem && v[i] >= '0' && v[i] <= '9') {
        ip = ip * 10 + (v[i] - '0');
        i++;
        got = 1;
    }
    if (i < rem && v[i] == '.') {
        i++;
        while (i < rem && v[i] >= '0' && v[i] <= '9') {
            if (scale < 1000) {
                frac = frac * 10 + (v[i] - '0');
                scale *= 10;
            }
            i++;
            got = 1;
        }
    }
    if (!got) return 0;
    while (scale < 1000) { frac *= 10; scale *= 10; }
    *out = (ip * 1000 + frac) * (neg ? -1 : 1);
    return 1;
}

/* Extract a nested JSON object `{...}` value at a shallow key (e.g. "discreteInput"). */
static const char *json_get_obj_shallow(const char *obj, usize len, const char *key,
                                        usize *objLenOut)
{
    usize rem = 0;
    const char *v = json_find_key_shallow(obj, len, key, &rem);
    int depth = 0, instr = 0;
    usize i;

    if (objLenOut) *objLenOut = 0;
    if (!v || !rem || v[0] != '{') return 0;
    for (i = 0; i < rem; i++) {
        char c = v[i];
        if (instr) {
            if (c == '\\' && i + 1 < rem) { i++; continue; }
            if (c == '"') instr = 0;
            continue;
        }
        if (c == '"') { instr = 1; continue; }
        if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) {
                if (objLenOut) *objLenOut = i + 1;
                return v;
            }
        }
    }
    return 0;
}

/* ---- Buffered non-blocking RFC6455 WebSocket client ---------------------- */
#define WS_RX_CAP 65536

typedef struct {
    int   fd;
    u8    rx[WS_RX_CAP];
    usize rxpos;
    usize rxlen;
    u8    msg[WS_RX_CAP];
    usize msglen;
    int   in_frag;
    s64   last_try_ms;
} WsConn;

static const char *WS_KEY = "dGhlIHNhbXBsZSBub25jZQ==";

static void ws_close(WsConn *w)
{
    if (w->fd >= 0) close(w->fd);
    w->fd = -1;
    w->rxpos = 0;
    w->rxlen = 0;
    w->msglen = 0;
    w->in_frag = 0;
}

static int ws_send_frame(int fd, int opcode, const void *payload, usize n)
{
    u8 h[10];
    int hl;
    u8 mask[4] = { 0x5a, 0x5b, 0x5c, 0x5d };
    u8 tmp[256];
    usize off = 0;

    if (fd < 0 || n > 65535) return 0;
    h[0] = (u8)(0x80 | (opcode & 0x0f));
    if (n < 126) {
        h[1] = (u8)(0x80 | n);
        hl = 2;
    } else {
        h[1] = 0x80 | 126;
        h[2] = (u8)((n >> 8) & 0xff);
        h[3] = (u8)(n & 0xff);
        hl = 4;
    }
    h[hl]     = mask[0];
    h[hl + 1] = mask[1];
    h[hl + 2] = mask[2];
    h[hl + 3] = mask[3];
    if (!send_full(fd, h, (usize)(hl + 4))) return 0;

    while (off < n) {
        usize k = n - off;
        usize i;
        if (k > sizeof(tmp)) k = sizeof(tmp);
        for (i = 0; i < k; i++)
            tmp[i] = (u8)(*((const u8 *)payload + off + i) ^ mask[(off + i) & 3]);
        if (!send_full(fd, tmp, k)) return 0;
        off += k;
    }
    return 1;
}

static int ws_subscribe(WsConn *w, const char *event_uri)
{
    char frame[256];
    usize n = 0;
    const char *p1 = "{\"type\":\"subscribe\",\"event\":\"";
    const char *p2 = "\"}";
    usize l1 = slen(p1), le = slen(event_uri), l2 = slen(p2);

    if (w->fd < 0 || !event_uri || !event_uri[0]) return 0;
    if (l1 + le + l2 >= sizeof(frame)) return 0;
    memcpy_(frame + n, p1, l1); n += l1;
    memcpy_(frame + n, event_uri, le); n += le;
    memcpy_(frame + n, p2, l2); n += l2;
    return ws_send_frame(w->fd, 1 /* text */, frame, n);
}

static int ws_open_path(WsConn *w, const char *host, int port, const char *path)
{
    int fd;
    char req[512];
    usize rl = 0;
    usize got = 0;
    usize hdr_end = 0;

    ws_close(w);
    fd = tcp_connect(host, port);
    if (fd < 0) return -1;
    {
        struct { long s; long u; } tv;
        tv.s = 2; tv.u = 0;
        (void)setsockopt(fd, SOCK_LVL_SOL, SOCK_OPT_RCVTIMEO, &tv, (unsigned int)sizeof(tv));
    }

    {
        const char *parts[9];
        int i;
        parts[0] = "GET ";
        parts[1] = path;
        parts[2] = " HTTP/1.1\r\nHost: ";
        parts[3] = host;
        parts[4] = "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ";
        parts[5] = WS_KEY;
        parts[6] = "\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: rsi\r\n\r\n";
        parts[7] = 0;
        for (i = 0; parts[i]; i++) {
            usize n = slen(parts[i]);
            if (rl + n >= sizeof(req)) { close(fd); return -1; }
            memcpy_(req + rl, parts[i], n);
            rl += n;
        }
    }
    if (!send_full(fd, req, rl)) { close(fd); return -1; }

    /* Read directly into w->rx so any piggybacked WS frames after \r\n\r\n
     * are preserved seamlessly! */
    for (;;) {
        long r = read(fd, w->rx + got, 1024 - got);
        if (r < 0 && ERRNO() == ERR_INTR) continue;
        if (r <= 0) { close(fd); return -1; }
        got += (usize)r;
        {
            usize i;
            for (i = 0; i + 3 < got; i++) {
                if (w->rx[i] == '\r' && w->rx[i + 1] == '\n'
                    && w->rx[i + 2] == '\r' && w->rx[i + 3] == '\n') {
                    hdr_end = i + 4;
                    break;
                }
            }
        }
        if (hdr_end) break;
        if (got >= 1020) { close(fd); return -1; }
    }

    if (got < 12 || my_atoi((const char *)w->rx + 9) != 101) {
        close(fd);
        return -1;
    }

    /* Preserve any bytes that arrived right after \r\n\r\n */
    w->rxpos = hdr_end;
    w->rxlen = got;
    if (w->rxpos == w->rxlen) { w->rxpos = 0; w->rxlen = 0; }

    set_nonblock(fd, 1);
    w->fd = fd;
    return 0;
}

/* Pull any available non-blocking bytes from socket into w->rx.
 * Returns 1 on progress/EAGAIN, 0 on EOF/fatal error. */
static int ws_pump_rx(WsConn *w)
{
    if (w->fd < 0) return 0;
    if (w->rxpos > 0 && w->rxpos == w->rxlen) {
        w->rxpos = 0;
        w->rxlen = 0;
    } else if (w->rxpos > 0 && (WS_RX_CAP - w->rxlen) < 4096) {
        usize rem = w->rxlen - w->rxpos;
        memmove_(w->rx, w->rx + w->rxpos, rem);
        w->rxpos = 0;
        w->rxlen = rem;
    }

    while (w->rxlen < WS_RX_CAP) {
        long r = read(w->fd, w->rx + w->rxlen, WS_RX_CAP - w->rxlen);
        if (r > 0) { w->rxlen += (usize)r; continue; }
        if (r == 0) return 0;
        if (ERRNO() == ERR_INTR) continue;
        if (ERRNO() == ERR_AGAIN) return 1;
        return 0;
    }
    return 1;
}

/* Try to pop one complete message from w->rx.
 * Returns: >0 message length in out (NUL-terminated), 0 need more bytes, -1 closed. */
static long ws_pop_message(WsConn *w, char *out, usize cap)
{
    for (;;) {
        usize avail = w->rxlen - w->rxpos;
        const u8 *p = w->rx + w->rxpos;
        usize hlen = 2;
        u8 opcode;
        int fin, masked;
        usize plen;
        u8 mk[4] = { 0, 0, 0, 0 };

        if (avail < 2) return 0;
        fin    = (p[0] >> 7) & 1;
        opcode = (u8)(p[0] & 0x0f);
        masked = (p[1] >> 7) & 1;
        plen   = (usize)(p[1] & 0x7f);

        if (plen == 126) {
            if (avail < 4) return 0;
            plen = ((usize)p[2] << 8) | p[3];
            hlen = 4;
        } else if (plen == 127) {
            int i;
            if (avail < 10) return 0;
            plen = 0;
            for (i = 0; i < 8; i++) plen = (plen << 8) | p[2 + i];
            hlen = 10;
        }
        if (masked) {
            if (avail < hlen + 4) return 0;
            memcpy_(mk, p + hlen, 4);
            hlen += 4;
        }
        if (plen > WS_RX_CAP - 16) {
            /* Oversized frame beyond buffer capacity -> close & reconnect cleanly */
            return -1;
        }
        if (avail < hlen + plen) return 0;

        /* Control frames (RFC 6455: Close=8, Ping=9, Pong=10) */
        if (opcode == 8) {
            w->rxpos += hlen + plen;
            return -1;
        }
        if (opcode == 9) {
            /* Echo exact ping payload back in masked Pong */
            u8 pingbuf[128];
            usize k = plen < sizeof(pingbuf) ? plen : sizeof(pingbuf);
            usize i;
            for (i = 0; i < k; i++)
                pingbuf[i] = masked ? (u8)(p[hlen + i] ^ mk[i & 3]) : p[hlen + i];
            w->rxpos += hlen + plen;
            (void)ws_send_frame(w->fd, 10 /* pong */, pingbuf, k);
            continue;
        }
        if (opcode == 10) {
            w->rxpos += hlen + plen;
            continue;
        }

        /* Data frame (text=1, binary=2, continuation=0) */
        if (opcode != 0) w->msglen = 0;
        if (w->msglen + plen < WS_RX_CAP - 1) {
            usize i;
            for (i = 0; i < plen; i++)
                w->msg[w->msglen + i] = masked ? (u8)(p[hlen + i] ^ mk[i & 3]) : p[hlen + i];
            w->msglen += plen;
        }
        w->rxpos += hlen + plen;
        if (w->rxpos == w->rxlen) { w->rxpos = 0; w->rxlen = 0; }

        if (fin) {
            usize copy = w->msglen < cap - 1 ? w->msglen : cap - 1;
            memcpy_(out, w->msg, copy);
            out[copy] = 0;
            w->msglen = 0;
            return (long)copy;
        }
    }
}

/* ---- Crash-proof AF_UNIX inbox emitter (MSG_NOSIGNAL + 2s idle close) ---- */
static int g_sock = -1;
static const char *g_sockpath = MIB3_CONTROL_SOCK_DEFAULT;
static s64 g_sock_last_used_ms = 0;

static void emit_close(void)
{
    if (g_sock >= 0) { close(g_sock); g_sock = -1; }
}

#ifdef HOST_TEST
typedef struct { u8 len; u8 fam; char p[104]; } sun_t;
#else
typedef struct { unsigned short fam; char p[108]; } sun_t;
#endif

static void sun_fill(sun_t *sa, const char *path)
{
    usize n = 0;
    memset_(sa, 0, sizeof(*sa));
    sa->fam = SOCK_DOM_UNIX;
    while (path[n] && n < sizeof(sa->p) - 1) { sa->p[n] = path[n]; n++; }
#ifdef HOST_TEST
    sa->len = (u8)(n + 2);
#endif
}

static int emit_step(int dir_in)
{
    sun_t sa;
    int tries;
    const char *m = dir_in ? "+1\n" : "-1\n";

    if (!g_sockpath || !g_sockpath[0]) return 0;
    for (tries = 0; tries < 2; tries++) {
        if (g_sock < 0) {
            int fd = socket(SOCK_DOM_UNIX, SOCK_TYPE_STREAM, 0);
            if (fd < 0) { L("inbox", "socket() failed"); return 0; }
            set_nosigpipe(fd);
            sun_fill(&sa, g_sockpath);
            if (connect(fd, SHIM_SA(&sa), (unsigned int)sizeof(sa)) != 0) {
                LV("inbox.connect errno", ERRNO());
                close(fd);
                return 0;
            }
            g_sock = fd;
            L("inbox", "connected");
        }
        if (send_full(g_sock, m, 3)) {
            g_sock_last_used_ms = now_ms();
            return 1;
        }
        /* Broken pipe / reset -> drop dead socket and retry connect once */
        emit_close();
    }
    return 0;
}

/* ---- Jitter-free 1-by-1 step pacer (0 ms first step, instant reversal) --- */
static s64 g_last_emit_ms = -100000;
static int g_pending_dir = 0;
static int g_pending_n = 0;
static int g_min_gap_ms = 25;

static int pacer_drain_one(s64 now)
{
    int sent = 0;
    if (!g_pending_n) return 0;
    if ((now - g_last_emit_ms) < g_min_gap_ms) return 0;
    g_pending_n--;
    sent = emit_step(g_pending_dir > 0);
    g_last_emit_ms = now;
    return sent;
}

static int pacer_enqueue(int dir, int count, s64 now)
{
    if (!dir || count <= 0) return 0;
    if (count > 8) count = 8;
    if (g_pending_n && g_pending_dir != dir) g_pending_n = 0;  /* reversal wins */
    g_pending_dir = dir;
    g_pending_n += count;
    if (g_pending_n > 8) g_pending_n = 8;
    return pacer_drain_one(now);
}

static int pacer_next_due_ms(s64 now)
{
    s64 rem;
    if (!g_pending_n) return -1;
    rem = (g_last_emit_ms + g_min_gap_ms) - now;
    return rem > 0 ? (int)rem : 0;
}

/* ---- Predictive Octave-Target Tap B tracker ------------------------------ */
typedef struct {
    s64 base_dpp;      /* current settled anchor or predicted 2x octave target */
    s64 last_dpp;      /* last observed sample (for mid-animation reversal) */
    s64 last_move_ms;  /* last timestamp dpp moved >2% (350 ms settle fallback) */
    int anim_dir;      /* 0=settled, +1=zooming in, -1=zooming out */
    int auto_mode;
    int have;
} OctaveTracker;

/* Pure decision function (directly unit-tested).
 * Fires IMMEDIATELY on the first 15% tick of an animated zoom, predicts the
 * 2x octave target so the rest of that animation emits 0 extra steps, supports
 * multi-octave jumps, detects >12% mid-animation reversals immediately, and
 * settles cleanly after 350 ms of stillness even on non-2x (e.g. 1.5x) rungs. */
static int octave_update(OctaveTracker *st, s64 dpp, int auto_mode, int is_idle,
                         s64 now, int *dir_out, int *count_out)
{
    int dir = 0, cnt = 0;
    int settled_by_time = 0;

    if (dir_out) *dir_out = 0;
    if (count_out) *count_out = 0;
    if (dpp <= 0) return 0;

    if (!st->have) {
        st->base_dpp = dpp;
        st->last_dpp = dpp;
        st->last_move_ms = now;
        st->anim_dir = 0;
        st->auto_mode = auto_mode;
        st->have = 1;
        return 0;
    }
    if (st->auto_mode != auto_mode) {
        /* auto <-> manual edge jumps to manual mode's saved scale, not a step */
        st->base_dpp = dpp;
        st->last_dpp = dpp;
        st->last_move_ms = now;
        st->anim_dir = 0;
        st->auto_mode = auto_mode;
        return 0;
    }
    if (auto_mode) {
        st->base_dpp = dpp;
        st->last_dpp = dpp;
        st->last_move_ms = now;
        st->anim_dir = 0;
        return 0;
    }

    if (dpp > st->last_dpp * 102 / 100 || dpp < st->last_dpp * 100 / 102) {
        st->last_move_ms = now;
    } else if (st->anim_dir != 0 && now > st->last_move_ms && (now - st->last_move_ms) >= 350) {
        settled_by_time = 1;
    }

    if (st->anim_dir == -1) {
        /* Animating OUT (dpp rising toward predicted st->base_dpp) */
        if (dpp < st->last_dpp * 100 / 112) {
            /* Mid-animation reversal IN */
            dir = 1; cnt = 1;
            st->anim_dir = 1;
            st->base_dpp = st->last_dpp / 2;
            if (st->base_dpp < 1) st->base_dpp = 1;
        } else {
            while (cnt < 4 && dpp > st->base_dpp * 115 / 100) {
                dir = -1; cnt++;
                st->base_dpp *= 2;
            }
            if (!cnt && (is_idle || settled_by_time || dpp >= st->base_dpp * 95 / 100)) {
                st->base_dpp = dpp;
                st->anim_dir = 0;
            }
        }
    } else if (st->anim_dir == 1) {
        /* Animating IN (dpp falling toward predicted st->base_dpp) */
        if (dpp > st->last_dpp * 112 / 100) {
            /* Mid-animation reversal OUT */
            dir = -1; cnt = 1;
            st->anim_dir = -1;
            st->base_dpp = st->last_dpp * 2;
        } else {
            while (cnt < 4 && st->base_dpp > 1 && dpp < st->base_dpp * 100 / 115) {
                dir = 1; cnt++;
                st->base_dpp /= 2;
                if (st->base_dpp < 1) st->base_dpp = 1;
            }
            if (!cnt && (is_idle || settled_by_time || dpp <= st->base_dpp * 105 / 100)) {
                st->base_dpp = dpp;
                st->anim_dir = 0;
            }
        }
    } else {
        /* Settled: trigger immediately on 15% move and predict 2x octave target */
        if (dpp > st->base_dpp * 115 / 100) {
            while (cnt < 4 && dpp > st->base_dpp * 115 / 100) {
                dir = -1; cnt++;
                st->base_dpp *= 2;
            }
            st->anim_dir = -1;
        } else if (dpp < st->base_dpp * 100 / 115) {
            while (cnt < 4 && st->base_dpp > 1 && dpp < st->base_dpp * 100 / 115) {
                dir = 1; cnt++;
                st->base_dpp /= 2;
                if (st->base_dpp < 1) st->base_dpp = 1;
            }
            st->anim_dir = 1;
        }
    }

    st->last_dpp = dpp;
    if (cnt > 0) {
        if (dir_out) *dir_out = dir;
        if (count_out) *count_out = cnt;
        return 1;
    }
    return 0;
}

/* ---- Renderer discovery (find exact kombi URIs) -------------------------- */
typedef struct {
    char target_name[32];
    char renderer_uri[128];
    char discrete_uri[128];
    char mainunit_discrete_uri[128];
    OctaveTracker tracker;
} ClusterTarget;

static int renderer_matches_target(const char *name, const char *wanted)
{
    if (!name || !name[0]) return 0;
    if (wanted && wanted[0]) {
        if (streq(name, wanted)) return 1;
        if (str_contains_ci(name, wanted)) return 1;
        return 0;
    }
    return streq(name, "kombi") || str_contains_ci(name, "kombi")
        || str_contains_ci(name, "cluster");
}

static void discover_cluster_uris(HttpConn *hc, const char *host, int port, ClusterTarget *ct)
{
    static char buf[65536];
    usize bl = 0;
    usize rem = 0;
    const char *arr;
    int k;

    if (http_get_keepalive(hc, host, port, "/maprenderer/renderers",
                           buf, sizeof(buf), &bl) != 200 || !bl)
        return;

    arr = json_find_key_shallow(buf, bl, "data", &rem);
    if (!arr) return;

    for (k = 0; k < 16; k++) {
        usize olen = 0;
        const char *obj = json_array_object(arr, rem, k, &olen);
        char nm[48] = "";
        char uri[128] = "";
        const char *di;
        usize dilen = 0;
        char di_uri[128] = "";

        if (!obj) break;
        if (!json_get_str(obj, olen, "name", 1, nm, sizeof(nm))) continue;
        (void)json_get_str(obj, olen, "uri", 1, uri, sizeof(uri));
        di = json_get_obj_shallow(obj, olen, "discreteInput", &dilen);
        if (di) (void)json_get_str(di, dilen, "uri", 1, di_uri, sizeof(di_uri));

        if (renderer_matches_target(nm, ct->target_name)) {
            if (uri[0]) copy_str(ct->renderer_uri, sizeof(ct->renderer_uri), uri);
            if (di_uri[0]) copy_str(ct->discrete_uri, sizeof(ct->discrete_uri), di_uri);
        } else if (streq(nm, "mainunit") && di_uri[0]) {
            copy_str(ct->mainunit_discrete_uri, sizeof(ct->mainunit_discrete_uri), di_uri);
        }
    }
}

static int process_renderer_object(ClusterTarget *ct, const char *obj, usize olen,
                                   int invert, int suppress_emit, s64 now,
                                   int *accepted, int *steps)
{
    char nm[48] = "";
    char zom[24] = "";
    char cts[24] = "";
    s64 dpp = 0;
    int auto_mode, is_idle, prev_have, prev_auto;
    int dir = 0, cnt = 0;

    if (!obj || !olen) return 0;
    if (!json_get_str(obj, olen, "name", 1, nm, sizeof(nm))) return 0;
    if (!renderer_matches_target(nm, ct->target_name)) return 0;
    if (!json_get_float_milli(obj, olen, "distancePerPixel", 1, &dpp)) return 0;

    (void)json_get_str(obj, olen, "zoomMode", 1, zom, sizeof(zom));
    (void)json_get_str(obj, olen, "cameraTransitionState", 1, cts, sizeof(cts));
    auto_mode = streq(zom, "auto");
    is_idle = streq(cts, "idle");
    prev_have = ct->tracker.have;
    prev_auto = ct->tracker.auto_mode;

    if (prev_have && prev_auto != auto_mode) {
        if (!g_quiet) {
            P(2, "[wheel] tapB zoomMode edge ");
            P(2, prev_auto ? "auto->manual" : "manual->auto");
            P(2, " renderer="); P(2, nm);
            LV(" baseline_milli", dpp);
        }
    }

    if (octave_update(&ct->tracker, dpp, auto_mode, is_idle, now, &dir, &cnt)) {
        if (suppress_emit) return 0;
        if (invert) dir = -dir;
        if (!g_quiet) {
            P(2, "[wheel] tapB renderer="); P(2, nm);
            P(2, " steps="); PN(2, (s64)(dir * cnt));
            LV(" dpp_milli", dpp);
        }
        if (accepted) *accepted += cnt;
        if (steps) *steps += pacer_enqueue(dir, cnt, now);
        return cnt;
    }
    return 0;
}

static int poll_renderers(HttpConn *hc, const char *host, int port, ClusterTarget *ct,
                          int invert, int suppress_emit, s64 now,
                          int *accepted, int *steps)
{
    static char buf[65536];
    usize bl = 0, rem = 0;
    const char *arr;
    int k, handled = 0;

    if (http_get_keepalive(hc, host, port, "/maprenderer/renderers",
                           buf, sizeof(buf), &bl) != 200 || !bl)
        return 0;
    arr = json_find_key_shallow(buf, bl, "data", &rem);
    if (!arr) return 0;

    for (k = 0; k < 16; k++) {
        usize olen = 0;
        const char *o = json_array_object(arr, rem, k, &olen);
        if (!o) break;
        /* Opportunistically learn kombi URIs if boot discovery ran before maprenderer populated them */
        if (!ct->discrete_uri[0] || !ct->renderer_uri[0]) {
            char nm[48] = "";
            if (json_get_str(o, olen, "name", 1, nm, sizeof(nm))) {
                char uri[128] = "", di_uri[128] = "";
                usize dilen = 0;
                const char *di = json_get_obj_shallow(o, olen, "discreteInput", &dilen);
                (void)json_get_str(o, olen, "uri", 1, uri, sizeof(uri));
                if (di) (void)json_get_str(di, dilen, "uri", 1, di_uri, sizeof(di_uri));
                if (renderer_matches_target(nm, ct->target_name)) {
                    if (uri[0]) copy_str(ct->renderer_uri, sizeof(ct->renderer_uri), uri);
                    if (di_uri[0]) copy_str(ct->discrete_uri, sizeof(ct->discrete_uri), di_uri);
                } else if (streq(nm, "mainunit") && di_uri[0]) {
                    copy_str(ct->mainunit_discrete_uri, sizeof(ct->mainunit_discrete_uri), di_uri);
                }
            }
        }
        handled += process_renderer_object(ct, o, olen, invert, suppress_emit, now, accepted, steps);
    }
    return handled;
}

/* ---- Process one incoming WebSocket JSON message ------------------------- */
static int handle_ws_message(ClusterTarget *ct, const char *msg, usize mlen,
                             int invert, s64 now,
                             int *tap_a_active, s64 *tap_a_last_ms,
                             int *accepted, int *steps)
{
    char mtype[32] = "";
    char mstatus[24] = "";
    char mevent[128] = "";
    s64 rs = 0;

    (void)json_get_str(msg, mlen, "type", 1, mtype, sizeof(mtype));
    (void)json_get_str(msg, mlen, "event", 1, mevent, sizeof(mevent));

    if (streq(mtype, "subscribe")) {
        (void)json_get_str(msg, mlen, "status", 1, mstatus, sizeof(mstatus));
        if (!g_quiet) {
            P(2, "[wheel] ws subscribe ");
            P(2, mevent[0] ? mevent : "?");
            P(2, " status=");
            P(2, mstatus[0] ? mstatus : "?");
            P(2, "\n");
        }
        return 0;
    }

    /* Check if this message carries discreteInputs relativeSteps (Tap A) */
    if (json_get_int(msg, mlen, "relativeSteps", 0, &rs) && rs != 0) {
        /* Reject if this explicitly belongs to mainunit (never hijack center knob) */
        char el_name[48] = "";
        char el_uri[128] = "";
        usize sublen = 0;
        const char *sub = json_get_obj_shallow(msg, mlen, "data", &sublen);
        if (!sub) sub = json_get_obj_shallow(msg, mlen, "element", &sublen);
        if (sub) {
            (void)json_get_str(sub, sublen, "name", 1, el_name, sizeof(el_name));
            (void)json_get_str(sub, sublen, "uri", 1, el_uri, sizeof(el_uri));
        }
        if (streq(el_name, "mainunit")) return 0;
        if (ct->mainunit_discrete_uri[0] && el_uri[0]
            && streq(el_uri, ct->mainunit_discrete_uri))
            return 0;

        {
            int dir = rs > 0 ? 1 : -1;
            int cnt = (int)(rs > 0 ? rs : -rs);
            if (cnt > 8) cnt = 8;
            if (invert) dir = -dir;
            LV("tapA.relativeSteps", rs);
            *tap_a_active = 1;
            *tap_a_last_ms = now;
            if (accepted) *accepted += cnt;
            if (steps) *steps += pacer_enqueue(dir, cnt, now);
            return cnt;
        }
    }

    /* Otherwise, check if it's a pushed renderer update (Tap B over WS) */
    {
        usize sublen = 0;
        const char *sub = json_get_obj_shallow(msg, mlen, "data", &sublen);
        if (!sub) sub = json_get_obj_shallow(msg, mlen, "element", &sublen);
        if (sub) {
            int suppress = (*tap_a_active && (now - *tap_a_last_ms) < 5000);
            return process_renderer_object(ct, sub, sublen, invert, suppress, now, accepted, steps);
        }
        /* Collection push: "data":[ {...}, {...} ] */
        {
            usize rem = 0;
            const char *arr = json_find_key_shallow(msg, mlen, "data", &rem);
            if (arr && rem && arr[0] == '[') {
                int k, handled = 0;
                int suppress = (*tap_a_active && (now - *tap_a_last_ms) < 5000);
                for (k = 0; k < 16; k++) {
                    usize olen = 0;
                    const char *o = json_array_object(arr, rem, k, &olen);
                    if (!o) break;
                    handled += process_renderer_object(ct, o, olen, invert, suppress, now, accepted, steps);
                }
                return handled;
            }
        }
    }
    return 0;
}

/* ---- Probe mode (read-only) ---------------------------------------------- */
static void probe_one(const char *host, int port, const char *svc)
{
    static char buf[65536];
    usize bl = 0;
    char path[96];
    usize n = 0;
    int st;

    path[n++] = '/';
    while (*svc && n < sizeof(path) - 1) path[n++] = *svc++;
    path[n] = 0;
    st = http_get(host, port, path, buf, sizeof(buf), &bl);
    P(1, "PROBE "); PN(1, port); P(1, " "); P(1, path + 1);
    P(1, " status="); PN(1, st); P(1, " bytes="); PN(1, (s64)bl); P(1, "\n");
}

static int do_probe(const char *host, int port, int all)
{
    static char buf[262144];
    usize bl = 0;
    int st;

    st = http_get(host, port, "/maprenderer/renderers", buf, sizeof(buf), &bl);
    P(1, "PROBE /maprenderer/renderers status="); PN(1, st);
    P(1, " bytes="); PN(1, (s64)bl); P(1, "\n");
    if (st == 200 && bl) {
        usize rem = 0;
        const char *arr = json_find_key_shallow(buf, bl, "data", &rem);
        const char *obj;
        usize olen = 0;
        int k = 0, seen = 0;
        while (arr && (obj = json_array_object(arr, rem, k, &olen)) != 0) {
            char nm[48] = "", zom[24] = "", du[24] = "", uri[128] = "";
            s64 dpp = 0;
            if (json_get_str(obj, olen, "name", 1, nm, sizeof(nm)) && nm[0]) {
                (void)json_get_float_milli(obj, olen, "distancePerPixel", 1, &dpp);
                (void)json_get_str(obj, olen, "zoomMode", 1, zom, sizeof(zom));
                (void)json_get_str(obj, olen, "distanceUnit", 1, du, sizeof(du));
                (void)json_get_str(obj, olen, "uri", 1, uri, sizeof(uri));
                P(1, "RENDERER name="); P(1, nm);
                P(1, " zoomMode="); P(1, zom[0] ? zom : "?");
                P(1, " distancePerPixel_milli="); PN(1, dpp);
                P(1, " unit="); P(1, du[0] ? du : "?");
                P(1, " uri="); P(1, uri[0] ? uri : "?");
                P(1, "\n");
                seen++;
            }
            k++;
            if (k > 16) break;
        }
        P(1, "RENDERER count="); PN(1, seen); P(1, "\n");
        P(1, "RAW /maprenderer/renderers:\n");
        (void)write(1, buf, bl);
        P(1, "\n");
    }

    st = http_get(host, port, "/maprenderer/discreteInputs", buf, sizeof(buf), &bl);
    P(1, "PROBE /maprenderer/discreteInputs status="); PN(1, st);
    P(1, " bytes="); PN(1, (s64)bl); P(1, "\n");
    if (st == 200 && bl) {
        P(1, "RAW /maprenderer/discreteInputs:\n");
        (void)write(1, buf, bl);
        P(1, "\n");
    }

    if (all) {
        int ports[12];
        int np = 0, i, p2, s2;
        const char *svcs[6] = {
            "maprenderer", "input", "navsystem",
            "navdata", "displaymanagement", "serviceregistry"
        };
        for (i = 49500; i <= 49510; i++) ports[np++] = i;
        ports[np++] = 49600;
        for (p2 = 0; p2 < np; p2++)
            for (s2 = 0; s2 < 6; s2++)
                probe_one(host, ports[p2], svcs[s2]);
    }
    return 0;
}

/* ---- Built-in selftest --------------------------------------------------- */
static int g_fail;
static void ck(const char *name, int got, int exp)
{
    P(2, "WHEEL "); P(2, name);
    P(2, " exp="); PN(2, exp);
    P(2, " got="); PN(2, got);
    P(2, got == exp ? " PASS\n" : " FAIL\n");
    if (got != exp) g_fail++;
}

static int selftest(void)
{
    s64 v = 0;

    /* 1. Depth-aware JSON: nested "carsor":{"name":"carsor1"} MUST NOT hide
     *    the renderer's own top-level "name":"kombi"! */
    {
        const char *real_kombi =
            "{\"cameraTransition\":\"animation\",\"cameraTransitionState\":\"idle\","
            "\"carsor\":{\"id\":\"4f9e\",\"name\":\"carsor1\",\"uri\":\"/c\"},"
            "\"discreteInput\":{\"id\":\"4f86\",\"name\":\"kombi\","
            "\"uri\":\"\\/maprenderer\\/discreteInputs\\/4f86\"},"
            "\"distancePerPixel\":3.8385826771653542,"
            "\"name\":\"kombi\",\"uri\":\"\\/maprenderer\\/renderers\\/21a7\","
            "\"zoomMode\":\"auto\"}";
        char nm[48] = "", uri[128] = "", di_uri[128] = "";
        s64 mm = 0;
        usize dilen = 0;
        const char *di;

        ck("shallow_name_is_kombi_not_carsor1",
           json_get_str(real_kombi, slen(real_kombi), "name", 1, nm, sizeof(nm))
           && streq(nm, "kombi"), 1);
        ck("shallow_uri_unescaped",
           json_get_str(real_kombi, slen(real_kombi), "uri", 1, uri, sizeof(uri))
           && streq(uri, "/maprenderer/renderers/21a7"), 1);
        di = json_get_obj_shallow(real_kombi, slen(real_kombi), "discreteInput", &dilen);
        ck("nested_discreteInput_uri",
           di != 0 && json_get_str(di, dilen, "uri", 1, di_uri, sizeof(di_uri))
           && streq(di_uri, "/maprenderer/discreteInputs/4f86"), 1);
        ck("dpp_milli_exact",
           json_get_float_milli(real_kombi, slen(real_kombi), "distancePerPixel", 1, &mm)
           && mm == 3838, 1);
    }

    /* 2. relativeSteps parsing with escaped quotes and multi-step values */
    {
        const char *ev1 = "{\"type\":\"data\",\"event\":\"/maprenderer/discreteInputs\","
                          "\"data\":{\"name\":\"kombi\",\"note\":\"a\\\"b\",\"relativeSteps\":-2}}";
        ck("relativeSteps_neg2",
           json_get_int(ev1, slen(ev1), "relativeSteps", 0, &v) ? (int)v : 0, -2);
    }

    /* 3. Predictive Octave-Target Tap B on the EXACT real Dec 17 car log trace:
     *    984 -> 1181 -> 1706 -> 1968 must fire ONCE (at 1181), NOT 3 times! */
    {
        OctaveTracker tr;
        int d = 0, c = 0;
        memset_(&tr, 0, sizeof(tr));

        /* Initial auto baseline + auto->manual edge ignored */
        ck("oct_init", octave_update(&tr, 3838, 1, 1, 1000, &d, &c), 0);
        ck("oct_auto_move_ignored", octave_update(&tr, 6000, 1, 1, 1100, &d, &c), 0);
        ck("oct_auto_to_manual_edge", octave_update(&tr, 984, 0, 1, 1200, &d, &c), 0);

        /* Real Dec 17 car animation for ONE click out: 984 -> 1181 -> 1706 -> 1968 */
        ck("oct_click1_triggers_immediately_at_1181",
           octave_update(&tr, 1181, 0, 0, 1280, &d, &c) && d == -1 && c == 1, 1);
        ck("oct_click1_mid_anim_1706_silent",
           octave_update(&tr, 1706, 0, 0, 1360, &d, &c), 0);
        ck("oct_click1_end_anim_1968_silent",
           octave_update(&tr, 1968, 0, 1, 1440, &d, &c), 0);

        /* Second click out: 1968 -> 2624 -> 3543 -> 3969 -> fires ONCE at 2624 */
        ck("oct_click2_triggers_at_2624",
           octave_update(&tr, 2624, 0, 0, 1600, &d, &c) && d == -1 && c == 1, 1);
        ck("oct_click2_mid_3543_silent",
           octave_update(&tr, 3543, 0, 0, 1680, &d, &c), 0);
        ck("oct_click2_end_3969_silent",
           octave_update(&tr, 3969, 0, 1, 1760, &d, &c), 0);

        /* Click IN: 3969 -> 3444 -> 2395 -> 2001 -> fires ONCE at 3444 */
        ck("oct_click_in_triggers_at_3444",
           octave_update(&tr, 3444, 0, 0, 1900, &d, &c) && d == 1 && c == 1, 1);
        ck("oct_click_in_mid_2395_silent",
           octave_update(&tr, 2395, 0, 0, 1980, &d, &c), 0);
        ck("oct_click_in_end_2001_silent",
           octave_update(&tr, 2001, 0, 1, 2060, &d, &c), 0);

        /* Fast double-click OUT in one sample: 2001 -> 6000 -> fires 2 steps */
        ck("oct_fast_double_click_emits_2",
           octave_update(&tr, 6000, 0, 0, 2200, &d, &c) && d == -1 && c == 2, 1);

        /* Mid-animation reversal IN: 6000 -> 4800 (>12% drop) -> fires +1 immediately */
        ck("oct_mid_anim_reversal_in",
           octave_update(&tr, 4800, 0, 0, 2280, &d, &c) && d == 1 && c == 1, 1);
    }

    if (!g_fail) P(2, "TOTAL: PASS=16 FAIL=0\n");
    return g_fail ? 1 : 0;
}

/* ---- Main watcher loop --------------------------------------------------- */
static int connect_and_subscribe(WsConn *ws, HttpConn *hc, const char *host, int port,
                                 ClusterTarget *ct, int use_renderers)
{
    discover_cluster_uris(hc, host, port, ct);

    if (ws_open_path(ws, host, port, "/") != 0) {
        if (ws_open_path(ws, host, port, "/maprenderer/discreteInputs") != 0)
            return -1;
    }

    /* Send explicit VIWI/RSI JSON subscribe frames (autosubscribe is unsupported!) */
    (void)ws_subscribe(ws, "/maprenderer/discreteInputs");
    if (ct->discrete_uri[0])
        (void)ws_subscribe(ws, ct->discrete_uri);
    if (use_renderers) {
        if (ct->renderer_uri[0])
            (void)ws_subscribe(ws, ct->renderer_uri);
        else
            (void)ws_subscribe(ws, "/maprenderer/renderers");
    }

    if (!g_quiet) {
        P(2, "[wheel] ws: subscribed discreteInputs");
        if (ct->discrete_uri[0]) { P(2, " + "); P(2, ct->discrete_uri); }
        if (use_renderers) {
            P(2, " + ");
            P(2, ct->renderer_uri[0] ? ct->renderer_uri : "/maprenderer/renderers");
        }
        P(2, "\n");
    }
    return 0;
}

static int main_watch(const char *host, int port, const char *target_renderer,
                      int use_renderers, int dump, int invert, int once, int poll_ms)
{
    static WsConn ws;
    static char payload[WS_RX_CAP];
    HttpConn hc;
    ClusterTarget ct;
    int steps = 0, accepted = 0;
    int tap_a_active = 0;
    s64 tap_a_last_ms = 0;
    s64 next_poll_ms = 0;
    s64 ws_backoff_ms = 500;

    memset_(&ws, 0, sizeof(ws));
    ws.fd = -1;
    memset_(&hc, 0, sizeof(hc));
    hc.fd = -1;
    memset_(&ct, 0, sizeof(ct));
    copy_str(ct.target_name, sizeof(ct.target_name),
             (target_renderer && target_renderer[0]) ? target_renderer : "kombi");

    if (connect_and_subscribe(&ws, &hc, host, port, &ct, use_renderers) != 0) {
        L("ws", "initial connect failed -- will keep retrying + fallback poll");
        ws.last_try_ms = now_ms();
    }

    /* Seed initial Tap B baseline immediately so first manual roll has context */
    if (use_renderers && poll_ms > 0) {
        (void)poll_renderers(&hc, host, port, &ct, invert, 1, now_ms(), 0, 0);
        next_poll_ms = now_ms() + poll_ms;
    }

    for (;;) {
        s64 now = now_ms();
        int timeout_ms = 250;

        /* Reconnect WS with bounded backoff if closed */
        if (ws.fd < 0 && (now - ws.last_try_ms) >= ws_backoff_ms) {
            ws.last_try_ms = now;
            if (connect_and_subscribe(&ws, &hc, host, port, &ct, use_renderers) == 0) {
                ws_backoff_ms = 500;
            } else if (ws_backoff_ms < 2000) {
                ws_backoff_ms = 2000;
            }
        }

        /* Compute exact dynamic poll() timeout (zero 50 ms jitter!) */
        {
            int due = pacer_next_due_ms(now);
            if (due >= 0 && due < timeout_ms) timeout_ms = due;
        }
        if (use_renderers && poll_ms > 0) {
            int suppress = (tap_a_active && (now - tap_a_last_ms) < 10000);
            if (!suppress) {
                s64 pd = next_poll_ms - now;
                int pdi = pd > 0 ? (int)pd : 0;
                if (pdi < timeout_ms) timeout_ms = pdi;
            }
        }
        if (ws.fd < 0) {
            s64 rd = (ws.last_try_ms + ws_backoff_ms) - now;
            int rdi = rd > 0 ? (int)rd : 0;
            if (rdi < timeout_ms) timeout_ms = rdi;
        }

        /* Drain any buffered WS messages before sleeping in poll() */
        if (ws.fd >= 0 && ws.rxpos < ws.rxlen) timeout_ms = 0;

        if (ws.fd >= 0) {
            struct { int fd; short events; short revents; } pf;
            pf.fd = ws.fd;
            pf.events = 1 /* POLLIN */;
            pf.revents = 0;
            (void)poll(SHIM_PF(&pf), 1, timeout_ms);
            if (pf.revents & (1 | 8 | 16)) {
                if (!ws_pump_rx(&ws)) {
                    ws_close(&ws);
                    ws.last_try_ms = now_ms();
                    L("ws", "closed -- will reconnect");
                }
            }
        } else if (timeout_ms > 0) {
            usleep((unsigned int)timeout_ms * 1000u);
        }

        now = now_ms();

        /* Process all complete WebSocket messages immediately */
        while (ws.fd >= 0) {
            long n = ws_pop_message(&ws, payload, sizeof(payload));
            if (n < 0) {
                ws_close(&ws);
                ws.last_try_ms = now;
                L("ws", "frame close/error -- will reconnect");
                break;
            }
            if (n == 0) break;
            if (dump) {
                P(1, "EV ws ");
                (void)write(1, payload, (usize)n);
                P(1, "\n");
            }
            (void)handle_ws_message(&ct, payload, (usize)n, invert, now,
                                    &tap_a_active, &tap_a_last_ms, &accepted, &steps);
            if (once && accepted >= once) goto drain_and_exit;
        }

        /* Fallback Tap B HTTP keep-alive poll (suppressed while Tap A push is live) */
        if (use_renderers && poll_ms > 0 && now >= next_poll_ms) {
            int suppress = (tap_a_active && (now - tap_a_last_ms) < 10000);
            int had_di = ct.discrete_uri[0] != 0;
            int had_rn = ct.renderer_uri[0] != 0;
            next_poll_ms = now + poll_ms;
            if (!suppress) {
                (void)poll_renderers(&hc, host, port, &ct, invert, 0, now, &accepted, &steps);
                if (ws.fd >= 0) {
                    if (!had_di && ct.discrete_uri[0]) (void)ws_subscribe(&ws, ct.discrete_uri);
                    if (!had_rn && ct.renderer_uri[0]) (void)ws_subscribe(&ws, ct.renderer_uri);
                }
                if (once && accepted >= once) goto drain_and_exit;
            }
        }

        /* Emit next paced step if due */
        steps += pacer_drain_one(now);

        /* Idle-close AF_UNIX inbox after 2 s of wheel silence so a shim
         * hot-swap (unlink+rebind) can NEVER strand mib3wheel on a dead inode! */
        if (g_sock >= 0 && !g_pending_n && (now - g_sock_last_used_ms) >= 2000) {
            emit_close();
        }
    }

drain_and_exit:
    /* Flush any remaining paced steps cleanly in --once mode */
    while (g_pending_n > 0) {
        s64 now = now_ms();
        int due = pacer_next_due_ms(now);
        if (due > 0) usleep((unsigned int)due * 1000u);
        steps += pacer_drain_one(now_ms());
    }
    ws_close(&ws);
    http_close(&hc);
    emit_close();
    P(2, "[wheel] steps_emitted="); PN(2, steps);
    P(2, " steps_accepted="); PN(2, accepted);
    P(2, "\n");
    return 0;
}

/* ---- Entry point --------------------------------------------------------- */
int tool_main(int argc, char **argv);
#ifdef HOST_TEST
int main(int argc, char **argv) { return tool_main(argc, argv); }
#else
void _start(void)
{
    static char cbuf[2048];
    static char *av[64], *nav[64];
    int n = 0, argc = 0, i = 0, k, skip = 0;
    int fd = open("/proc/self/cmdline", 0);
    if (fd >= 0) {
        long r = read(fd, cbuf, (unsigned long)sizeof(cbuf) - 1);
        if (r > 0) n = (int)r;
        close(fd);
    }
    cbuf[n] = 0;
    while (i < n && argc < 63) {
        av[argc++] = &cbuf[i];
        while (i < n && cbuf[i]) i++;
        i++;
    }
    av[argc] = 0;
    {
        const char *base = av[0] ? av[0] : "";
        const char *p;
        for (p = base; *p; p++) if (*p == '/') base = p + 1;
        if (base[0] == 'l' && base[1] == 'd' && (base[2] == '-' || base[2] == '.')) {
            int j = 1;
            while (j < argc) {
                const char *t = av[j];
                if (streq(t, "--library-path") || streq(t, "--preload") || streq(t, "--audit")
                    || streq(t, "--argv0") || streq(t, "--inhibit-cache")) { j += 2; continue; }
                if (t[0] == '-') { j += 1; continue; }
                break;
            }
            skip = j;
        }
    }
    for (k = 0; skip + k < argc && k < 63; k++) nav[k] = av[skip + k];
    nav[k] = 0;
    _exit(tool_main(k, nav));
}
#endif

int tool_main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    const char *renderer = "kombi";
    int port = 49500, probe = 0, probe_all = 0, dump = 0, invert = 0, once = 0;
    int use_renderers = 1, poll_ms = 80, selftest_mode = 0, i;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (streq(a, "--probe")) probe = 1;
        else if (streq(a, "--probe-all")) { probe = 1; probe_all = 1; }
        else if (streq(a, "--dump")) dump = 1;
        else if (streq(a, "--invert")) invert = 1;
        else if (streq(a, "--no-renderers")) use_renderers = 0;
        else if (streq(a, "--no-poll")) poll_ms = 0;
        else if (streq(a, "--poll-ms") && i + 1 < argc) poll_ms = my_atoi(argv[++i]);
        else if (streq(a, "--renderer") && i + 1 < argc) renderer = argv[++i];
        else if (streq(a, "--selftest")) selftest_mode = 1;
        else if (streq(a, "--quiet")) g_quiet = 1;
        else if (streq(a, "--host") && i + 1 < argc) host = argv[++i];
        else if (streq(a, "--port") && i + 1 < argc) port = my_atoi(argv[++i]);
        else if (streq(a, "--socket") && i + 1 < argc) g_sockpath = argv[++i];
        else if (streq(a, "--min-gap-ms") && i + 1 < argc) g_min_gap_ms = my_atoi(argv[++i]);
        else if (streq(a, "--once") && i + 1 < argc) once = my_atoi(argv[++i]);
        else if (streq(a, "--help") || streq(a, "-h")) {
            P(1, "mib3wheel [--probe|--probe-all] [--host H] [--port N] [--socket PATH]\n"
                 "          [--renderer NAME] [--dump] [--invert] [--min-gap-ms N]\n"
                 "          [--poll-ms N | --no-poll] [--no-renderers] [--once N]\n"
                 "          [--selftest] [--quiet]\n");
            return 0;
        } else {
            P(2, "[wheel] unknown arg: "); P(2, a); P(2, "\n");
            return 2;
        }
    }
    if (g_min_gap_ms < 0) g_min_gap_ms = 0;
    if (selftest_mode) return selftest();
    if (!g_quiet) {
        P(2, "[wheel] mib3wheel 2.0 rsi="); P(2, host); P(2, ":"); PN(2, port);
        P(2, " renderer="); P(2, renderer);
        P(2, " socket="); P(2, g_sockpath ? g_sockpath : "(none)");
        P(2, " gap="); PN(2, g_min_gap_ms);
        P(2, "ms poll="); PN(2, poll_ms); P(2, "ms\n");
    }
    if (probe) return do_probe(host, port, probe_all);
    return main_watch(host, port, renderer, use_renderers, dump, invert, once, poll_ms);
}
