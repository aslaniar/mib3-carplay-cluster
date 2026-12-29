/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * supervisor_io.c -- supervisor state publisher, control channel poller,
 * IPv6 multicast UDP socket management, and Unix AU listener.
 * ==========================================================================*/
#include "supervisor_io.h"
#include "sender_log.h"

void supervisor_init(SupervisorState *sup, const char *path)
{
    memset(sup, 0, sizeof *sup);
    if (path && *path && strcmp(path, "off") != 0) {
        usize_t length = strlen(path);
        if (length < sizeof sup->path) {
            memcpy(sup->path, path, length);
            sup->path[length] = 0;
        } else {
            log_message("--conn-state: path too long, publisher disabled");
        }
    }
}

void supervisor_publish(SupervisorState *sup, int force)
{
    char line[STATE_LINE_BYTES];
    char temporary[STATE_PATH_BYTES + 8];
    long written;
    usize_t length;
    int fd;
    u64 now;

    if (!sup->path[0]) return;
    now = current_time_ms();
    if (!force && now - sup->lastPublishMs < SUPERVISOR_PUBLISH_INTERVAL_MS) return;

    sup->sequence++;
    length = format_line(line, sizeof line,
                         "conn=%d ready=%d bound=%d au=%ld out=%ld ms=%ld seq=%lu\n",
                         sup->connection, sup->ready, sup->bound,
                         (long)sup->accessUnitsIn, (long)sup->accessUnitsOut,
                         (long)now, (unsigned long)sup->sequence);

    format_line(temporary, sizeof temporary, "%s.tmp", sup->path);
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        written = write(fd, line, length);
        close(fd);
        if (written == (long)length) rename(temporary, sup->path);
        else unlink(temporary);
    }
    sup->lastPublishMs = current_time_ms();
}

void supervisor_set_connection(SupervisorState *sup, int connected)
{
    sup->connection = connected ? 1 : 0;
    if (!connected) sup->ready = 0;
    supervisor_publish(sup, 1);
}

void supervisor_set_ready(SupervisorState *sup, int ready)
{
    sup->ready = ready ? 1 : 0;
}

void supervisor_set_bound(SupervisorState *sup, int port)
{
    sup->bound = port;
}

void control_init(ControlChannel *ctl, const char *path)
{
    memset(ctl, 0, sizeof *ctl);
    if (path && *path) {
        usize_t length = strlen(path);
        if (length < sizeof ctl->path) {
            memcpy(ctl->path, path, length);
            ctl->path[length] = 0;
        } else {
            log_message("--ctl: path too long, control channel disabled");
        }
    }
}

int control_poll(ControlChannel *ctl)
{
    char buffer[CONTROL_COMMAND_BYTES];
    int fd, action = CTL_ACTION_NONE;
    long received;
    u64 now;

    if (!ctl->path[0]) return CTL_ACTION_NONE;
    now = current_time_ms();
    if (now - ctl->lastPollMs < CONTROL_POLL_INTERVAL_MS) return CTL_ACTION_NONE;
    ctl->lastPollMs = now;

    fd = open(ctl->path, O_RDONLY);
    if (fd < 0) return CTL_ACTION_NONE;
    received = read(fd, buffer, sizeof buffer - 1);
    close(fd);
    if (received <= 0) return CTL_ACTION_NONE;

    buffer[received] = 0;
    for (int i = 0; i < (int)received; i++) {
        if (buffer[i] == '\n' || buffer[i] == '\r') buffer[i] = 0;
    }
    if (!strcmp(buffer, ctl->lastCommand)) return CTL_ACTION_NONE;

    {
        int copy = 0;
        while (copy < (int)sizeof ctl->lastCommand - 1 && buffer[copy]) {
            ctl->lastCommand[copy] = buffer[copy];
            copy++;
        }
        ctl->lastCommand[copy] = 0;
    }

    if (!strncmp(buffer, "bind", 4)) {
        int requested = atoi(buffer + 4);
        if (requested > 0 && requested < 65536) {
            ctl->requestedPort = requested;
            action = CTL_ACTION_BIND;
        } else {
            log_message("ctl: 'bind' without a valid port -- ignored");
            action = CTL_ACTION_INVALID;
        }
    } else if (!strncmp(buffer, "unbind", 6)) {
        action = CTL_ACTION_UNBIND;
    } else {
        log_message("ctl: unrecognised command -- ignored");
        action = CTL_ACTION_INVALID;
    }
    return action;
}

void split_destination(char *text, const char **interfaceName)
{
    *interfaceName = "eth0.5";
    for (char *cursor = text; *cursor; cursor++) {
        if (*cursor == '%') {
            *cursor = 0;
            *interfaceName = cursor + 1;
            break;
        }
    }
}

void output_settings_init(OutputSettings *out, const char *destination,
                          int destinationPort, int sourcePort,
                          const char *sourceAddress)
{
    usize_t length = strlen(destination);
    memset(out, 0, sizeof *out);
    if (length >= sizeof out->host) length = sizeof out->host - 1;
    memcpy(out->host, destination, length);
    out->host[length] = 0;
    split_destination(out->host, &out->interfaceName);
    out->destinationPort = destinationPort;
    out->sourcePort = sourcePort;
    out->sourceAddress = sourceAddress;
}

int output_socket_open(const OutputSettings *out)
{
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    Ipv6Address source;
    Ipv6Address destination;

    if (fd < 0) { log_message("socket() failed"); return -1; }

    {
        unsigned index = if_nametoindex(out->interfaceName);
        if (index) setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, sizeof index);
    }
    { int hop = 1;  setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hop, sizeof hop); }
    { int loop = 1; setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof loop); }
#if defined(UNIT_HAS_BINDTODEVICE)
    if (out->interfaceName && *out->interfaceName) {
        setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, out->interfaceName,
                   (unsigned)strlen(out->interfaceName));
    }
#endif

    if (out->sourcePort > 0 || (out->sourceAddress && *out->sourceAddress)) {
        /* Deliberately NO SO_REUSEADDR: if multi-screen-server still holds the
         * port we must fail loudly rather than share the group. */
        memset(&source, 0, sizeof source);
        ipv6_family(source) = AF_INET6;
        ipv6_port(source) = htons((u16)out->sourcePort);
        set_socket_length_ipv6(source);
        if (out->sourceAddress && *out->sourceAddress &&
            inet_pton(AF_INET6, out->sourceAddress, &ipv6_address(source)) != 1) {
            log_message("bad --src");
            close(fd);
            return -1;
        }
        if (bind(fd, (const void *)&source, sizeof source) < 0) {
            log_message("SPORT_BUSY: cannot bind source port %d"
                        "  (multi-screen-server still holds it -- park it first)",
                        out->sourcePort);
            close(fd);
            return -2;
        }
        if (out->sourcePort > 0) log_message("bound source port %d", out->sourcePort);
    }

    memset(&destination, 0, sizeof destination);
    ipv6_family(destination) = AF_INET6;
    ipv6_port(destination) = htons((u16)out->destinationPort);
    set_socket_length_ipv6(destination);
    if (inet_pton(AF_INET6, out->host, &ipv6_address(destination)) != 1) {
        log_message("bad --dst");
        close(fd);
        return -1;
    }
    if (connect(fd, (const void *)&destination, sizeof destination) < 0) {
        log_message("connect failed");
        close(fd);
        return -1;
    }
    log_message("-> %s port %d", out->host, out->destinationPort);
    return fd;
}

int output_bind(OutputSettings *out, int *outFd, SupervisorState *sup, int port)
{
    int fd;
    if (*outFd >= 0) return 0;
    if (port > 0) out->sourcePort = port;
    fd = output_socket_open(out);
    if (fd < 0) {
        log_message("ctl: bind did not happen");
        return 0;
    }
    *outFd = fd;
    supervisor_set_bound(sup, out->sourcePort);
    supervisor_set_ready(sup, 0);
    log_message("ctl: PORT OURS");
    supervisor_publish(sup, 1);
    return 1;
}

int output_unbind(int *outFd, SupervisorState *sup)
{
    if (*outFd < 0) return 0;
    close(*outFd);
    *outFd = -1;
    supervisor_set_bound(sup, 0);
    supervisor_set_ready(sup, 0);
    log_message("ctl: port released");
    supervisor_publish(sup, 1);
    return 1;
}

int open_unix_listener(const char *path)
{
    UnixAddress address;
    int listener;
    usize_t length = strlen(path);
    usize_t limit = sizeof(unix_path(address));

    memset(&address, 0, sizeof address);
    unix_family(address) = AF_UNIX;
    if (length > limit - 1) length = limit - 1;
    memcpy(unix_path(address), path, length);
    unix_path(address)[length] = 0;

    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) { log_message("socket(unix) failed"); return -1; }
    unlink(unix_path(address));
    if (bind(listener, (const void *)&address, sizeof address) < 0) {
        log_message("bind(unix) failed");
        close(listener);
        return -1;
    }
    /* carplay runs as uid 986; default umask 0755 fails connect() with EACCES. */
    chmod(unix_path(address), 0777);
    listen(listener, 4);
    log_message("listening %s (0777, re-accepting)", unix_path(address));
    return listener;
}
