/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_log.c -- unbuffered logging with tmpfs size cap + rotation, and
 *               monotonic milliseconds clock.
 * ==========================================================================*/
#include "shim_log.h"

void text_buffer_append_character(textBuffer *buffer, char character)
{
    if (buffer->length < buffer->capacity) {
        buffer->characters[buffer->length] = character;
        buffer->length++;
    }
}

void text_buffer_append_string(textBuffer *buffer, const char *text)
{
    unsigned long index = 0;
    while (text && text[index]) text_buffer_append_character(buffer, text[index++]);
}

void text_buffer_append_number(textBuffer *buffer, word64 value,
                               unsigned long base, int minimumWidth)
{
    char reversedDigits[24];
    int digitCount = 0;
    const char *digitCharacters = "0123456789abcdef";

    if (value == 0) reversedDigits[digitCount++] = '0';
    while (value) {
        reversedDigits[digitCount++] = digitCharacters[value % base];
        value /= base;
    }
    while (digitCount < minimumWidth) reversedDigits[digitCount++] = '0';
    while (digitCount--) text_buffer_append_character(buffer, reversedDigits[digitCount]);
}

void text_buffer_append_hexadecimal(textBuffer *buffer, word64 value)
{
    text_buffer_append_string(buffer, "0x");
    text_buffer_append_number(buffer, value, 16, 0);
}

static volatile int log_lock = 0;
static int log_file_descriptor = -1;
static unsigned long log_bytes_written = 0;
static const char *log_path = SHIM_LOG_DEFAULT_PATH;
static const char *log_backup_path = SHIM_LOG_BACKUP_PATH;
static unsigned long log_max_bytes = SHIM_LOG_MAX_BYTES;

static void open_log_file_locked(int truncate)
{
    int flags = FLAG_WRITE_ONLY | FLAG_CREATE | (truncate ? FLAG_TRUNCATE : FLAG_APPEND);
    if (log_file_descriptor < 0)
        log_file_descriptor = open(log_path, flags, 0644);
}

void log_message(const char *tag, const char *message)
{
    char bufferStorage[512];
    textBuffer buffer = { bufferStorage, sizeof(bufferStorage) - 2, 0 };

    buffer.characters[0] = '\0';
    text_buffer_append_string(&buffer, "[mib3shim] ");
    text_buffer_append_string(&buffer, tag);
    text_buffer_append_string(&buffer, ": ");
    text_buffer_append_string(&buffer, message);
    text_buffer_append_character(&buffer, '\n');
    buffer.characters[buffer.length] = '\0';

    shim_spin_lock(&log_lock);
    if (log_file_descriptor >= 0 && log_max_bytes > 0
        && log_bytes_written + buffer.length > log_max_bytes) {
        close(log_file_descriptor);
        log_file_descriptor = -1;
        log_bytes_written = 0;
        if (log_backup_path)
            (void)rename(log_path, log_backup_path);
        open_log_file_locked(1);
    } else {
        open_log_file_locked(0);
    }
    if (log_file_descriptor >= 0) {
        long written = write(log_file_descriptor, buffer.characters, buffer.length);
        if (written > 0) log_bytes_written += (unsigned long)written;
    }
    shim_spin_unlock(&log_lock);
}

void log_number(const char *tag, const char *label, word64 value, int asHex)
{
    char labelStorage[192];
    textBuffer buffer = { labelStorage, sizeof(labelStorage) - 2, 0 };

    text_buffer_append_string(&buffer, label);
    text_buffer_append_character(&buffer, '=');
    if (asHex) text_buffer_append_hexadecimal(&buffer, value);
    else       text_buffer_append_number(&buffer, value, 10, 0);
    buffer.characters[buffer.length] = '\0';

    log_message(tag, buffer.characters);
}

#if defined(SHIM_HOST_TEST)
void shim_log_set_path_for_test(const char *path, const char *backupPath,
                                unsigned long maxBytes)
{
    shim_spin_lock(&log_lock);
    if (log_file_descriptor >= 0) {
        close(log_file_descriptor);
        log_file_descriptor = -1;
    }
    log_path = path ? path : SHIM_LOG_DEFAULT_PATH;
    log_backup_path = backupPath;
    log_max_bytes = maxBytes;
    log_bytes_written = 0;
    shim_spin_unlock(&log_lock);
}

word64 monotonic_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (word64)now.tv_sec * 1000u + (word64)now.tv_nsec / 1000000u;
}
#else
typedef struct { long seconds; long nanoseconds; } timestampStorage;

static long (*clock_gettime_symbol)(int, void *);
static long (*syscall_symbol)(long, ...);
static int clock_warning_has_been_logged = 0;

word64 monotonic_milliseconds(void)
{
    timestampStorage now;
    now.seconds = 0;
    now.nanoseconds = 0;

    if (!clock_gettime_symbol && !syscall_symbol) {
        clock_gettime_symbol = (long (*)(int, void *))dlsym(LOOKUP_ANY_OBJECT, "clock_gettime");
        if (!clock_gettime_symbol)
            syscall_symbol = (long (*)(long, ...))dlsym(LOOKUP_ANY_OBJECT, "syscall");
    }
    if (clock_gettime_symbol)      clock_gettime_symbol(1 /* CLOCK_MONOTONIC */, &now);
    else if (syscall_symbol)       syscall_symbol(113 /* SYS_clock_gettime */, 1, &now);
    else if (!clock_warning_has_been_logged) {
        clock_warning_has_been_logged = 1;
        log_message("time", "no clock available - timers are disabled");
    }
    return (word64)now.seconds * 1000u + (word64)now.nanoseconds / 1000000u;
}
#endif
