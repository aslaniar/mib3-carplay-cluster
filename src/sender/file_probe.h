/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * file_probe.h -- offline file player (--in <file>) and multicast sniffer
 * (--probe). Kept separate from the live session hot path.
 * ==========================================================================*/
#ifndef MIB3_FILE_PROBE_H
#define MIB3_FILE_PROBE_H

#include "unit_compat.h"
#include "ts_rtp.h"
#include "wire_pacer.h"

#define DEFAULT_VIDEO_FPS 30

int play_file_input(TsRtpMux *mux, WirePacer *pacer,
                    const char *inputPath, const char *inputFormat,
                    int framesPerSecond, int loop, int realtime,
                    int gapMs, int gapEvery, u64 startMs);

int probe_multicast_group(const char *destination, int port, const char *output,
                          int count, int seconds, int videoOnly);

#endif /* MIB3_FILE_PROBE_H */
