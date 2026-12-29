/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * sender_log.h -- unbuffered logging, trace writer, monotonic clocks, ring
 * statistics, and emission-timing histogram.
 * ==========================================================================*/
#ifndef MIB3_SENDER_LOG_H
#define MIB3_SENDER_LOG_H

#include "unit_compat.h"

#define LOG_LINE_BYTES                 256
#define TIMING_RING_CAPACITY           512
#define TIMING_HISTOGRAM_BUCKETS       12
#define TIMING_PEAK_WINDOW_NS          25000000ull
#define TIMING_LONG_GAP_NS             20000000ull
#define TIMING_LONG_GAP_REPORT_LIMIT   32

typedef struct {
    u64 *values;
    int  capacity;
    int  index;
    int  count;
} Ring;

typedef struct {
    Ring ring;
    u64  writes;
    u64  lastNs;
    u64  longestNs;
    u64  gapsOver20Ms;
    u64  histogram[TIMING_HISTOGRAM_BUCKETS];
    u64  peakPer25Ms;
    int  enabled;
    int  ignore;
} TimingStats;

typedef struct {
    int fd;
} TraceLog;

/* Formatting & unbuffered logging */
usize_t format_line(char *out, usize_t capacity, const char *format, ...);
void    log_message(const char *format, ...);
void    log_raw(const char *text);

/* Monotonic clocks */
u64 current_time_ms(void);
u64 current_time_ns(void);

/* Trace TSV (--trace) */
void trace_open(TraceLog *trace, const char *path);
void trace_message(TraceLog *trace, const char *format, ...);
void trace_close(TraceLog *trace);

/* Ring statistics */
void ring_init(Ring *ring, u64 *storage, int capacity);
void ring_reset(Ring *ring);
void ring_push(Ring *ring, u64 value);
void ring_percentiles(const Ring *ring, u64 *p50, u64 *p95, u64 *maximum);
int  ring_values_within(const Ring *ring, u64 newest, u64 window);

/* Wire emission timing (--stats-timing) */
void timing_init(TimingStats *timing, int enabled);
void timing_note_write(TimingStats *timing);
void timing_report(const TimingStats *timing);
void timing_reset(TimingStats *timing);

#endif /* MIB3_SENDER_LOG_H */
