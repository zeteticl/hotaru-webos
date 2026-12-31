/* chiaki/bench_session.h - explicit LAN-only profile and most recent completed decoder interval. */
#pragma once
#include "../config/config.h"
#include <stdbool.h>
#include <stdint.h>
typedef struct {
    unsigned id, ms, frames, accepted, gaps, rejects, skips, restarts;
    uint64_t bytes;
    int max_gap_ms, delay_ms;
    bool core;
} bench_window_t;
bool session_start_bench(const config_host_t *host, const stream_settings_t *stream, const lab_settings_t *lab);
bool session_bench_window(bench_window_t *out); /* current session only. Counters are per interval, first id is 1 */
bool session_bench_available(void);             /* both engines present and H.265-capable. True in simulated tests */
