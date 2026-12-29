/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_delivery.c -- Unix-socket AU forwarder (mib3cluster.sock).
 *
 * BUG #5 FIX: if write_all_bytes() writes any partial bytes of the 16-byte
 * frame header (written > 0) before failing/hitting EAGAIN, close the socket
 * immediately so orphaned header bytes can never desynchronize the Unix stream.
 * ==========================================================================*/
#include "shim_delivery.h"
#include "shim_config.h"
#include "shim_log.h"

static volatile int delivery_lock = 0;
static int delivery_mode = -1;
static int delivery_descriptor = -1;
static frameSequence delivery_sequence = 0;
static unsigned long delivery_sent = 0;
static unsigned long delivery_dropped = 0;
static word64 delivery_last_success_ms = 0;
static int delivery_consecutive_would_block = 0;
static int delivery_params_dirty = 1;
static long delivery_last_reconnect_sec = -1;
static long delivery_last_send_connect_sec = 0;

static void resolve_delivery_mode_locked(void)
{
    char configured[32];

    if (delivery_mode >= 0) return;
    delivery_mode = DELIVERY_MODE_CONSUMER;

    if (shim_config_get("MIB3_SHIM_SINK", configured, sizeof(configured)) && configured[0]) {
        if (configured[0] == 'o' || configured[0] == '0') {
            delivery_mode = DELIVERY_MODE_DISABLED;
        } else if (configured[0] == 'h') {
            delivery_mode = DELIVERY_MODE_CONSUMER;
        } else {
            log_message("delivery", "MIB3_SHIM_SINK names a mode that no longer exists "
                                    "(only off or helper) - staying off");
            delivery_mode = DELIVERY_MODE_DISABLED;
        }
    }
    log_number("delivery", "mode (0 = off, 1 = consumer)", (word64)(word32)delivery_mode, 0);
}

static int delivery_is_enabled_locked(void)
{
    resolve_delivery_mode_locked();
    return delivery_mode == DELIVERY_MODE_CONSUMER;
}

static long delivery_wait_milliseconds(void)
{
    long configured = (long)shim_config_number("MIB3_SHIM_HLP_WAIT", 60);
    return configured > 0 ? configured : 60;
}

static long delivery_stall_milliseconds(void)
{
    long configured = (long)shim_config_number("MIB3_SHIM_HLP_STALL_MS", 600);
    return configured > 0 ? configured : 600;
}

static void close_delivery_socket_locked(void)
{
    if (delivery_descriptor >= 0) close(delivery_descriptor);
    delivery_descriptor = -1;
    delivery_consecutive_would_block = 0;
    delivery_params_dirty = 1;
}

static int connect_delivery_socket_locked(void)
{
#if defined(SHIM_HOST_TEST)
    struct sockaddr_un address;
#else
    struct { unsigned short family; char path[108]; } address;
#endif
    char path[128];
    int descriptor;
    unsigned long index;

    if (!delivery_is_enabled_locked()) return -1;
    if (delivery_descriptor >= 0) return 0;
    if (!shim_config_get("MIB3_SHIM_HELPER", path, sizeof(path)) || !path[0]) {
        const char *def = MIB3_HELP_SOCK_DEFAULT;
        for (index = 0; def[index] && index < sizeof(path) - 1; index++) path[index] = def[index];
        path[index] = '\0';
    }

    memset(&address, 0, sizeof(address));
#if defined(SHIM_HOST_TEST)
    address.sun_family = ADDRESS_FAMILY_UNIX;
    for (index = 0; index < sizeof(address.sun_path) - 1 && path[index]; index++)
        address.sun_path[index] = path[index];
#else
    address.family = ADDRESS_FAMILY_UNIX;
    for (index = 0; index < 107 && path[index]; index++) address.path[index] = path[index];
#endif

    descriptor = socket(SOCKET_DOMAIN_UNIX, SOCKET_STREAM, 0);
    if (descriptor < 0) {
        log_number("delivery", "socket error", (word64)(word32)ERROR_NUMBER, 0);
        return -1;
    }
    if (connect(descriptor, (const void *)&address, (unsigned int)sizeof(address)) != 0) {
        log_number("delivery", "connect error", (word64)(word32)ERROR_NUMBER, 0);
        close(descriptor);
        return -1;
    }

#if !defined(SHIM_HOST_TEST)
    {
        int requested = (int)DELIVERY_SEND_BUFFER;
        int granted = 0;
        unsigned int grantedLength = (unsigned int)sizeof(granted);
        setsockopt(descriptor, SOCKET_LEVEL_BASE, SOCKET_OPTION_SEND_BUFFER,
                   &requested, sizeof(requested));
        if (getsockopt(descriptor, SOCKET_LEVEL_BASE, SOCKET_OPTION_SEND_BUFFER,
                       &granted, &grantedLength) == 0) {
            log_number("delivery", "send buffer granted", (word64)(word32)granted, 0);
            if (granted < 425984)
                log_message("delivery", "send buffer clamped - raise wmem_max or frames will drop");
        }
    }
#elif defined(SO_NOSIGPIPE)
    {
        int one = 1;
        int fl = fcntl(descriptor, F_GETFL, 0);
        setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        if (fl >= 0) fcntl(descriptor, F_SETFL, fl | O_NONBLOCK);
    }
#endif

    delivery_descriptor = descriptor;
    delivery_params_dirty = 1;
    log_message("delivery", "connected to the frame consumer");
    return 0;
}

static long write_all_bytes(int descriptor, const void *data, unsigned long length,
                            int waitMilliseconds, unsigned long *writtenOut)
{
    const unsigned char *bytes = (const unsigned char *)data;
    unsigned long written = 0;
    word64 deadline = monotonic_milliseconds() + (word64)waitMilliseconds;
    int spinCount = 0;

    if (writtenOut) *writtenOut = 0;
    while (written < length) {
        long result = send(descriptor, bytes + written, length - written,
                           SEND_FLAG_NO_SIGNAL | SEND_FLAG_DO_NOT_WAIT);
        if (result > 0) {
            written += (unsigned long)result;
            if (writtenOut) *writtenOut = written;
            continue;
        }
        if (result < 0 && error_is_interrupted()) continue;
        if (result < 0 && error_would_block()) {
#if defined(SHIM_HOST_TEST)
            struct pollfd waiting;
            waiting.fd = descriptor;
            waiting.events = POLL_WRITABLE;
            waiting.revents = 0;
#else
            struct { int descriptor; short events; short returnedEvents; } waiting;
            waiting.descriptor = descriptor;
            waiting.events = POLL_WRITABLE;
            waiting.returnedEvents = 0;
#endif
            if (monotonic_milliseconds() >= deadline) return -1;
            if (++spinCount > 100) return -1;
            poll(&waiting, 1, 20);
            continue;
        }
        return -1;
    }
    return (long)length;
}

int shim_delivery_connect(void)
{
    int rc;
    shim_spin_lock(&delivery_lock);
    rc = connect_delivery_socket_locked();
    shim_spin_unlock(&delivery_lock);
    return rc;
}

void shim_delivery_close(void)
{
    shim_spin_lock(&delivery_lock);
    close_delivery_socket_locked();
    shim_spin_unlock(&delivery_lock);
}

void shim_delivery_reconnect_periodically(void)
{
    long now = time(0);
    shim_spin_lock(&delivery_lock);
    if (delivery_is_enabled_locked() && delivery_descriptor < 0
        && now != delivery_last_reconnect_sec) {
        delivery_last_reconnect_sec = now;
        (void)connect_delivery_socket_locked();
    }
    shim_spin_unlock(&delivery_lock);
}

int shim_delivery_is_connected(void)
{
    int connected;
    shim_spin_lock(&delivery_lock);
    connected = (delivery_descriptor >= 0);
    shim_spin_unlock(&delivery_lock);
    return connected;
}

int shim_delivery_parameter_sets_dirty(void)
{
    int dirty;
    shim_spin_lock(&delivery_lock);
    dirty = delivery_params_dirty;
    shim_spin_unlock(&delivery_lock);
    return dirty;
}

void shim_delivery_mark_parameter_sets_dirty(int dirty)
{
    shim_spin_lock(&delivery_lock);
    delivery_params_dirty = dirty ? 1 : 0;
    shim_spin_unlock(&delivery_lock);
}

unsigned long shim_delivery_sent_count(void)
{
    unsigned long n;
    shim_spin_lock(&delivery_lock);
    n = delivery_sent;
    shim_spin_unlock(&delivery_lock);
    return n;
}

unsigned long shim_delivery_dropped_count(void)
{
    unsigned long n;
    shim_spin_lock(&delivery_lock);
    n = delivery_dropped;
    shim_spin_unlock(&delivery_lock);
    return n;
}

int shim_delivery_send_record(const void *data, unsigned long length)
{
    unsigned char header[MIB3_HELP_HDRLEN];
    word32 headerPart;
    word64 sequencePart;
    unsigned long headerWritten = 0;
    unsigned long bodyWritten = 0;
    int waitMs;
    int index;

    shim_spin_lock(&delivery_lock);
    if (!delivery_is_enabled_locked()) {
        shim_spin_unlock(&delivery_lock);
        return 0;
    }
    if (!data || !length || length > MIB3_HELP_MAXLEN) {
        shim_spin_unlock(&delivery_lock);
        return -1;
    }

    if (delivery_descriptor < 0) {
        long now = time(0);
        if (now != delivery_last_send_connect_sec) {
            delivery_last_send_connect_sec = now;
            if (connect_delivery_socket_locked() != 0) {
                delivery_dropped++;
                shim_spin_unlock(&delivery_lock);
                return -1;
            }
        } else {
            delivery_dropped++;
            shim_spin_unlock(&delivery_lock);
            return -1;
        }
    }

    headerPart = MIB3_HELP_MAGIC;
    for (index = 0; index < 4; index++)
        header[index] = (unsigned char)((headerPart >> (index * 8)) & 0xff);
    headerPart = (word32)length;
    for (index = 0; index < 4; index++)
        header[4 + index] = (unsigned char)((headerPart >> (index * 8)) & 0xff);
    sequencePart = ++delivery_sequence;
    for (index = 0; index < 8; index++)
        header[8 + index] = (unsigned char)((sequencePart >> (index * 8)) & 0xff);

    waitMs = (int)delivery_wait_milliseconds();
    if (write_all_bytes(delivery_descriptor, header, MIB3_HELP_HDRLEN,
                        waitMs, &headerWritten) != (long)MIB3_HELP_HDRLEN) {
        /* BUG #5 FIX: if ANY bytes of the 16-byte header already landed in the
         * Unix stream, keeping the socket open would permanently desync framing. */
        if (headerWritten > 0) {
            close_delivery_socket_locked();
        } else if (error_would_block()) {
            delivery_consecutive_would_block++;
            if (delivery_consecutive_would_block >= 32
                || (delivery_last_success_ms
                    && monotonic_milliseconds() - delivery_last_success_ms
                       > (word64)delivery_stall_milliseconds())) {
                close_delivery_socket_locked();
            }
        } else {
            close_delivery_socket_locked();
        }
        delivery_dropped++;
        shim_spin_unlock(&delivery_lock);
        return -1;
    }

    if (write_all_bytes(delivery_descriptor, data, length,
                        waitMs, &bodyWritten) != (long)length) {
        close_delivery_socket_locked();
        delivery_dropped++;
        shim_spin_unlock(&delivery_lock);
        return -1;
    }

    delivery_consecutive_would_block = 0;
    delivery_last_success_ms = monotonic_milliseconds();
    delivery_sent++;
    shim_spin_unlock(&delivery_lock);
    return 0;
}

#if defined(SHIM_HOST_TEST)
void shim_delivery_reset_for_test(void)
{
    shim_spin_lock(&delivery_lock);
    close_delivery_socket_locked();
    delivery_mode = -1;
    delivery_sequence = 0;
    delivery_sent = 0;
    delivery_dropped = 0;
    delivery_last_success_ms = 0;
    delivery_consecutive_would_block = 0;
    delivery_params_dirty = 1;
    delivery_last_reconnect_sec = -1;
    delivery_last_send_connect_sec = 0;
    shim_spin_unlock(&delivery_lock);
}

int shim_delivery_fd_for_test(void)
{
    int fd;
    shim_spin_lock(&delivery_lock);
    fd = delivery_descriptor;
    shim_spin_unlock(&delivery_lock);
    return fd;
}
#endif
