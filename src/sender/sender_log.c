/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * sender_log.c -- unbuffered logging, trace writer, monotonic clocks, ring
 * statistics, and emission-timing histogram.
 * ==========================================================================*/
#include "sender_log.h"

static void append_character(char *out, usize_t capacity, usize_t *used, char ch)
{
    if (*used + 1 < capacity) {
        out[(*used)++] = ch;
        out[*used] = 0;
    }
}

static void append_text(char *out, usize_t capacity, usize_t *used, const char *text)
{
    if (!text) text = "(null)";
    while (*text) append_character(out, capacity, used, *text++);
}

static void append_unsigned(char *out, usize_t capacity, usize_t *used,
                            unsigned long value, int base)
{
    static const char digits[] = "0123456789abcdef";
    char reversed[24];
    int count = 0;
    if (value == 0) reversed[count++] = '0';
    while (value) {
        reversed[count++] = digits[value % (unsigned long)base];
        value /= (unsigned long)base;
    }
    while (count > 0) append_character(out, capacity, used, reversed[--count]);
}

static void append_signed(char *out, usize_t capacity, usize_t *used, long value)
{
    if (value < 0) {
        append_character(out, capacity, used, '-');
        append_unsigned(out, capacity, used, (unsigned long)(-(value + 1)) + 1ul, 10);
    } else {
        append_unsigned(out, capacity, used, (unsigned long)value, 10);
    }
}

static usize_t format_arguments(char *out, usize_t capacity, const char *format, va_list args)
{
    usize_t used = 0;
    if (!capacity) return 0;
    out[0] = 0;
    for (const char *cursor = format; *cursor; cursor++) {
        if (*cursor != '%') {
            append_character(out, capacity, &used, *cursor);
            continue;
        }
        cursor++;
        if (!*cursor) break;
        int wide = 0;
        while (*cursor == 'l') { wide = 1; cursor++; }
        switch (*cursor) {
        case 's':
            append_text(out, capacity, &used, va_arg(args, const char *));
            break;
        case 'd': {
            long value = wide ? va_arg(args, long) : (long)va_arg(args, int);
            append_signed(out, capacity, &used, value);
            break;
        }
        case 'u': {
            unsigned long value = wide ? va_arg(args, unsigned long)
                                       : (unsigned long)va_arg(args, unsigned);
            append_unsigned(out, capacity, &used, value, 10);
            break;
        }
        case 'x': {
            unsigned long value = wide ? va_arg(args, unsigned long)
                                       : (unsigned long)va_arg(args, unsigned);
            append_unsigned(out, capacity, &used, value, 16);
            break;
        }
        case '%':
            append_character(out, capacity, &used, '%');
            break;
        default:
            append_character(out, capacity, &used, '%');
            append_character(out, capacity, &used, *cursor);
            break;
        }
    }
    return used;
}

usize_t format_line(char *out, usize_t capacity, const char *format, ...)
{
    va_list args;
    usize_t used;
    va_start(args, format);
    used = format_arguments(out, capacity, format, args);
    va_end(args);
    return used;
}

void log_raw(const char *text)
{
    if (text) (void)write(STDERR_FILENO, text, strlen(text));
}

void log_message(const char *format, ...)
{
    char line[LOG_LINE_BYTES];
    va_list args;
    usize_t used;
    va_start(args, format);
    used = format_arguments(line, sizeof line, format, args);
    va_end(args);
    append_character(line, sizeof line, &used, '\n');
    (void)write(STDERR_FILENO, line, used);
}

u64 current_time_ms(void)
{
    UnitTime now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)timespec_seconds(now) * 1000ull + (u64)timespec_nanoseconds(now) / 1000000ull;
}

u64 current_time_ns(void)
{
    UnitTime now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)timespec_seconds(now) * 1000000000ull + (u64)timespec_nanoseconds(now);
}

void trace_open(TraceLog *trace, const char *path)
{
    trace->fd = -1;
    if (path && *path) {
        trace->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (trace->fd < 0) log_message("--trace: cannot open %s", path);
    }
}

void trace_message(TraceLog *trace, const char *format, ...)
{
    char line[LOG_LINE_BYTES];
    va_list args;
    usize_t used;
    if (!trace || trace->fd < 0) return;
    va_start(args, format);
    used = format_arguments(line, sizeof line, format, args);
    va_end(args);
    append_character(line, sizeof line, &used, '\n');
    (void)write(trace->fd, line, used);
}

void trace_close(TraceLog *trace)
{
    if (trace && trace->fd >= 0) {
        close(trace->fd);
        trace->fd = -1;
    }
}

void ring_init(Ring *ring, u64 *storage, int capacity)
{
    ring->values = storage;
    ring->capacity = capacity;
    ring->index = 0;
    ring->count = 0;
}

void ring_reset(Ring *ring)
{
    ring->index = 0;
    ring->count = 0;
}

void ring_push(Ring *ring, u64 value)
{
    if (!ring->values || ring->capacity <= 0) return;
    ring->values[ring->index] = value;
    ring->index++;
    if (ring->index >= ring->capacity) ring->index = 0;
    if (ring->count < ring->capacity) ring->count++;
}

void ring_percentiles(const Ring *ring, u64 *p50, u64 *p95, u64 *maximum)
{
    u64 sorted[TIMING_RING_CAPACITY];
    int count = ring->count;
    if (count > TIMING_RING_CAPACITY) count = TIMING_RING_CAPACITY;
    if (count <= 0) {
        *p50 = *p95 = *maximum = 0;
        return;
    }
    for (int i = 0; i < count; i++) sorted[i] = ring->values[i];
    for (int i = 1; i < count; i++) {
        u64 value = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > value) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = value;
    }
    *p50 = sorted[count / 2];
    *p95 = sorted[(count * 95) / 100];
    *maximum = sorted[count - 1];
}

int ring_values_within(const Ring *ring, u64 newest, u64 window)
{
    int count = 0;
    for (int step = 1; step <= ring->count; step++) {
        int pos = (ring->index - step + ring->capacity) % ring->capacity;
        if (newest >= ring->values[pos] && newest - ring->values[pos] <= window) count++;
        else break;
    }
    return count;
}

static u64 g_timingRingStorage[TIMING_RING_CAPACITY];

void timing_init(TimingStats *timing, int enabled)
{
    memset(timing, 0, sizeof *timing);
    ring_init(&timing->ring, g_timingRingStorage, TIMING_RING_CAPACITY);
    timing->enabled = enabled ? 1 : 0;
}

void timing_note_write(TimingStats *timing)
{
    static const u64 edges[TIMING_HISTOGRAM_BUCKETS - 1] = {
        500000ull, 1000000ull, 2000000ull, 4000000ull, 8000000ull, 16000000ull,
        20000000ull, 40000000ull, 80000000ull, 160000000ull, 320000000ull
    };
    u64 now;
    int bucket = 0;

    if (!timing || !timing->enabled) return;
    now = current_time_ns();
    if (timing->ignore) {
        timing->lastNs = now;
        return;
    }
    if (timing->lastNs) {
        u64 gap = now > timing->lastNs ? now - timing->lastNs : 0;
        if (gap > timing->longestNs) timing->longestNs = gap;
        if (gap > TIMING_LONG_GAP_NS) {
            timing->gapsOver20Ms++;
            if (timing->gapsOver20Ms <= TIMING_LONG_GAP_REPORT_LIMIT) {
                log_message("timing: idle %ld us before write %ld (gap %ld)",
                            (long)(gap / 1000), (long)timing->writes,
                            (long)timing->gapsOver20Ms);
            }
        }
        while (bucket < TIMING_HISTOGRAM_BUCKETS - 1 && gap > edges[bucket]) bucket++;
        timing->histogram[bucket]++;
    }
    timing->lastNs = now;
    timing->writes++;

    ring_push(&timing->ring, now);
    {
        int density = ring_values_within(&timing->ring, now, TIMING_PEAK_WINDOW_NS);
        if ((u64)density > timing->peakPer25Ms) timing->peakPer25Ms = (u64)density;
    }
}

void timing_report(const TimingStats *timing)
{
    static const char *labels[TIMING_HISTOGRAM_BUCKETS] = {
        "<0.5ms", "<1ms", "<2ms", "<4ms", "<8ms", "<16ms",
        "<20ms", "<40ms", "<80ms", "<160ms", "<320ms", ">=320ms"
    };

    if (!timing || !timing->enabled) return;
    log_message("timing: writes=%ld  longest-gap=%ld us  gaps>20ms=%ld  peak-dg/25ms=%ld",
                (long)timing->writes, (long)(timing->longestNs / 1000),
                (long)timing->gapsOver20Ms, (long)timing->peakPer25Ms);
    log_message("timing: inter-datagram gap histogram (count per bucket)");
    for (int i = 0; i < TIMING_HISTOGRAM_BUCKETS; i++) {
        if (!timing->histogram[i]) continue;
        log_message("  timing:   %s %ld", labels[i], (long)timing->histogram[i]);
    }
}

void timing_reset(TimingStats *timing)
{
    Ring ring = timing->ring;
    int enabled = timing->enabled;
    memset(timing, 0, sizeof *timing);
    timing->ring = ring;
    timing->enabled = enabled;
    ring_reset(&timing->ring);
}
