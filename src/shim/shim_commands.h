/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_commands.h -- CarPlay command sender, zero-I/O ack ring, and session
 *                    lifecycle guard (prevents sending into finalized sessions).
 * ==========================================================================*/
#ifndef MIB3_SHIM_COMMANDS_H
#define MIB3_SHIM_COMMANDS_H

#include "shim_platform.h"

#define COMMAND_ANSWER_SLOT_COUNT 8

/* Session ownership: set when type-111 stream sets up, cleared immediately on
 * session_finalized / session_failed so receiver_thread never sends commands
 * into a freed session pointer. */
void shim_commands_set_session(void *session);
void shim_commands_invalidate_session(void);
int  shim_commands_session_is_current(void *session);

/* Drain any deferred ack log lines from the HTTP thread's lock-free ring. */
void shim_commands_drain_ack_logs(void);

/* High-level CarPlay commands */
void command_show_scene(void *session, const char *reason);
void command_request_keyframe(void *session, const char *reason);
void command_note_night_mode(int night);
void command_set_night_mode(void *session);
void command_pump_night_mode(void *session);
void command_switch_view_area(void *session, int areaIndex, const char *reason);
void command_zoom(void *session, int zoomingIn);
void command_set_appearance(void *session, int isMap,
                            int appearanceMode, int appearanceSetting);

#endif /* MIB3_SHIM_COMMANDS_H */
