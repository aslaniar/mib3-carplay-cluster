/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_control.h -- ARM64 acquire/release SPSC control queues, detached
 *                   control_socket_thread (mib3zoom.sock), and drain_queues.
 * ==========================================================================*/
#ifndef MIB3_SHIM_CONTROL_H
#define MIB3_SHIM_CONTROL_H

#include "shim_platform.h"

#define QUEUE_CAPACITY             16
#define VIEW_AREA_REQUEST_NEXT     (-2)
#define VIEW_AREA_REQUEST_PREVIOUS (-3)
#define SCENE_QUEUE_CAPACITY       4
#define SCENE_ADDRESS_MAX          160

void start_control_socket(void);
void drain_queues(void *session);

/* Non-blocking wakeup pipe signaled whenever any control command is enqueued,
 * so receiver_thread wakes from poll() in <1 ms even on a static map. */
int  shim_control_wake_fd(void);
void shim_control_wake_drain(void);

#endif /* MIB3_SHIM_CONTROL_H */
