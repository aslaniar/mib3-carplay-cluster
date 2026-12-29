/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_delivery.h -- Unix-socket AU forwarder (mib3cluster.sock) with
 *                    partial-header close recovery and thread-safe state.
 * ==========================================================================*/
#ifndef MIB3_SHIM_DELIVERY_H
#define MIB3_SHIM_DELIVERY_H

#include "shim_platform.h"

#define DELIVERY_SEND_BUFFER   (4u << 20)
#define DELIVERY_MODE_DISABLED 0
#define DELIVERY_MODE_CONSUMER 1

int           shim_delivery_connect(void);
void          shim_delivery_close(void);
void          shim_delivery_reconnect_periodically(void);
int           shim_delivery_is_connected(void);
int           shim_delivery_send_record(const void *data, unsigned long length);

int           shim_delivery_parameter_sets_dirty(void);
void          shim_delivery_mark_parameter_sets_dirty(int dirty);

unsigned long shim_delivery_sent_count(void);
unsigned long shim_delivery_dropped_count(void);

#if defined(SHIM_HOST_TEST)
void          shim_delivery_reset_for_test(void);
int           shim_delivery_fd_for_test(void);
#endif

#endif /* MIB3_SHIM_DELIVERY_H */
