/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * supervisor_io.h -- supervisor state publisher, control channel poller,
 * IPv6 multicast UDP socket management, and Unix AU listener.
 *
 * State publication is atomic (write temp + rename) so the supervisor never
 * reads a truncated/blank file. UDP source-port binding deliberately omits
 * SO_REUSEADDR so a busy multi-screen-server port fails loudly (exit 3).
 * ==========================================================================*/
#ifndef MIB3_SUPERVISOR_IO_H
#define MIB3_SUPERVISOR_IO_H

#include "unit_compat.h"

#define DEFAULT_DESTINATION            "ff14::2:4%eth0.5"
#define DEFAULT_PORT                   42800
#define DEFAULT_STATE_PATH             "/dev/shm/pathb_conn.state"
#define DEFAULT_CONTROL_PATH           "/dev/shm/pathb_sender.ctl"

#define SUPERVISOR_PUBLISH_INTERVAL_MS 200
#define CONTROL_POLL_INTERVAL_MS       100

#define STATE_LINE_BYTES               160
#define STATE_PATH_BYTES               112
#define CONTROL_PATH_BYTES             112
#define CONTROL_COMMAND_BYTES          48
#define HOST_NAME_BYTES                128

#define CTL_ACTION_NONE                0
#define CTL_ACTION_BIND                1
#define CTL_ACTION_UNBIND              2
#define CTL_ACTION_INVALID            -1

typedef struct {
    char path[STATE_PATH_BYTES];
    u64  lastPublishMs;
    u64  sequence;
    int  connection;
    int  ready;
    int  bound;
    u64  accessUnitsIn;
    u64  accessUnitsOut;
} SupervisorState;

typedef struct {
    char path[CONTROL_PATH_BYTES];
    char lastCommand[CONTROL_COMMAND_BYTES];
    u64  lastPollMs;
    int  requestedPort;
} ControlChannel;

typedef struct {
    char        host[HOST_NAME_BYTES];
    const char *interfaceName;
    int         destinationPort;
    int         sourcePort;
    const char *sourceAddress;
} OutputSettings;

void supervisor_init(SupervisorState *sup, const char *path);
void supervisor_publish(SupervisorState *sup, int force);
void supervisor_set_connection(SupervisorState *sup, int connected);
void supervisor_set_ready(SupervisorState *sup, int ready);
void supervisor_set_bound(SupervisorState *sup, int port);

void control_init(ControlChannel *ctl, const char *path);
int  control_poll(ControlChannel *ctl);

void split_destination(char *text, const char **interfaceName);
void output_settings_init(OutputSettings *out, const char *destination,
                          int destinationPort, int sourcePort,
                          const char *sourceAddress);

/* Returns fd >= 0, -2 on SPORT_BUSY (port held), or -1 on other error. */
int  output_socket_open(const OutputSettings *out);

/* Bind/unbind the cluster UDP socket in monitor mode. Returns 1 on state change. */
int  output_bind(OutputSettings *out, int *outFd, SupervisorState *sup, int port);
int  output_unbind(int *outFd, SupervisorState *sup);

/* Open the 0777 AF_UNIX listening socket for the shim. */
int  open_unix_listener(const char *path);

#endif /* MIB3_SUPERVISOR_IO_H */
