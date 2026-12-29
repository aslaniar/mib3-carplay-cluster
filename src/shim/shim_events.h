/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_events.h -- dynamic-size session delegate hook (Seam 4:
 *                  AirPlayReceiverSessionSetDelegate), safe writable-maps scan
 *                  for handleSessionFailed, detached ask_socket_thread, and
 *                  command-session invalidation on finalize/fail.
 * ==========================================================================*/
#ifndef MIB3_SHIM_EVENTS_H
#define MIB3_SHIM_EVENTS_H

#include "shim_platform.h"

#define DELEGATE_TABLE_MAX_ENTRIES  32
#define DELEGATE_TABLE_DEFAULT_BYTES 96UL

/* Probe AirPlayReceiverSessionSetDelegate aarch64 instructions to extract the
 * exact memcpy byte count (mov x2/w2, #imm before bl memcpy@plt).
 * Returns the discovered byte count (multiple of 8, in 32..256), or 0 if
 * unrecognised. */
unsigned long shim_probe_delegate_bytes(const word32 *instructions,
                                        unsigned long instructionCount);

#endif /* MIB3_SHIM_EVENTS_H */
