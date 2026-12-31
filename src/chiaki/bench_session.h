/* chiaki/bench_session.h - explicit LAN-only profile and most recent completed decoder interval. */
#pragma once
#include "../config/config.h"
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

enum { BENCH_HIST_MAX_MS = 250 };
typedef struct {
    unsigned id, ms, frames, accepted, gaps, rejects, skips, restarts;
    unsigned audio_attempts, audio_rejects; /* PCM calls to NDL, including the rejected subset */
    unsigned audio_drops;                   /* audio packets refused by the feeder, separate from catch-up skips */
    uint64_t bytes;
    int max_gap_ms, delay_ms;
    /* Actual time asleep for video pacing after dequeue, before calling NDL.
     * Divide summed wait_ms by summed wait_frames, including zero waits and
     * rejected submissions. A zero denominator means no samples. */
    uint64_t wait_ms;
    unsigned wait_frames;
    bool core;
    unsigned tail_ms;                     /* age of the last successful NDL submission, UINT_MAX if none this session */
    unsigned stall_ms;                    /* sum of completed gaps >= 50 ms, without histogram clipping */
    unsigned hist[BENCH_HIST_MAX_MS + 1]; /* successful submission intervals in ms, last bin includes longer gaps */
    uint64_t first_bytes, second_bytes;   /* received video in the first 5 s and the rest of this interval */
} bench_window_t;
bool session_start_bench(const config_host_t *host, const stream_settings_t *stream, const lab_settings_t *lab);
bool session_bench_window(bench_window_t *out); /* current session only. Counters are per interval, first id is 1 */
/* A frame arriving just before a delayed control tick must not hide a long
 * gap earlier in this measurement window. Completed windows are checked separately. */
static inline bool bench_fresh_sample(uint32_t age_ms, int gap_ms, uint32_t max_age_ms) {
    return age_ms <= max_age_ms && (gap_ms < 0 || (uint32_t)gap_ms <= max_age_ms);
}
/* Main thread. False outside a connected benchmark or before its first successful NDL submission. */
bool session_bench_video_fresh(uint32_t max_age_ms);
bool session_bench_available(void); /* both engines present and H.265-capable. True in simulated tests */
