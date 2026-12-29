/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_log.h -- stack-buffered formatting, size-capped unbuffered logging,
 *               and monotonic milliseconds clock.
 * ==========================================================================*/
#ifndef MIB3_SHIM_LOG_H
#define MIB3_SHIM_LOG_H

#include "shim_platform.h"

#define SHIM_LOG_DEFAULT_PATH "/tmp/mib3shim.log"
#define SHIM_LOG_BACKUP_PATH  "/tmp/mib3shim.log.1"
#define SHIM_LOG_MAX_BYTES    (512u * 1024u)

typedef struct {
    char *characters;
    unsigned long capacity;
    unsigned long length;
} textBuffer;

void   text_buffer_append_character(textBuffer *buffer, char character);
void   text_buffer_append_string(textBuffer *buffer, const char *text);
void   text_buffer_append_number(textBuffer *buffer, word64 value,
                                 unsigned long base, int minimumWidth);
void   text_buffer_append_hexadecimal(textBuffer *buffer, word64 value);

void   log_message(const char *tag, const char *message);
void   log_number(const char *tag, const char *label, word64 value, int asHex);

word64 monotonic_milliseconds(void);

#if defined(SHIM_HOST_TEST)
void   shim_log_set_path_for_test(const char *path, const char *backupPath,
                                  unsigned long maxBytes);
#endif

#endif /* MIB3_SHIM_LOG_H */
