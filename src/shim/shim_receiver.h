/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_receiver.h -- cluster TCP data listener (comma-separated port chain),
 *                    detached per-session receiver_thread (all per-session
 *                    state in receiverContext, zero leaks/fd races), idle
 *                    keepalive forwarder, and Seam 2
 *                    (AirPlayReceiverSessionSetup).
 * ==========================================================================*/
#ifndef MIB3_SHIM_RECEIVER_H
#define MIB3_SHIM_RECEIVER_H

#include "shim_platform.h"

/* Called by shim_events.c on session_finalized / session_failed. */
void shim_receiver_clear_keepalive_port(void);

#endif /* MIB3_SHIM_RECEIVER_H */
