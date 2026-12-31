/* benchmark.h - volatile LAN comparisons. A run starts only from the Lab confirmation screen. */
#pragma once
#include "config/config.h"
#include <stdbool.h>
#include <stdint.h>

enum { BENCH_COUNT = 64, BENCH_WINDOWS = 3, BENCH_PAUSE_MS = 12000 };
typedef enum { BENCH_IDLE, BENCH_CONNECT, BENCH_WARM, BENCH_MEASURE, BENCH_PAUSE, BENCH_END } bench_phase_t;
typedef enum { BENCH_EMPTY, BENCH_OK, BENCH_FAILED, BENCH_CANCELLED } bench_result_t;
typedef struct {
    bool core, improved, adaptive;
    stream_settings_t stream;
    bench_result_t result;
    const char *reason; /* public, static English text or NULL */
    unsigned windows, sample_ms, gaps, rejects, skips, restarts;
    int max_gap_ms, delay_ms; /* -1 if unavailable */
    double fps, mbps, accepted_fps, gaps_min;
} bench_row_t;
typedef struct {
    bench_phase_t phase;
    int count, index, done, passed; /* index is zero-based */
    unsigned seconds;               /* elapsed in this phase */
    uint32_t pause_ms;              /* total wait in BENCH_PAUSE, otherwise zero */
    unsigned retry;                 /* 1 or 2 while waiting for or running the same profile again */
    const char *note;               /* public static text, optional */
    bench_row_t row[BENCH_COUNT];
} bench_state_t;
const bench_state_t *app_bench_state(void);
const char *app_bench_unavailable(void); /* NULL if the selected console is eligible */
bool app_bench_start(bool full);         /* full: 64 modes. quick: 8 at 1080p60 HEVC 20 Mbps */
void app_bench_cancel(void);
bool app_bench_running(void);
void bench_profile(int index, bool full, bench_row_t *out);
/* Row indices, best first. Failed/cancelled attempts follow the ranked rows. */
int bench_rank_rows(const bench_state_t *s, int order[BENCH_COUNT]);
/* A complete matched set is required to compare engines. Individual results stay available. */
bool bench_comparison_ready(const bench_state_t *s);
void bench_pan_set(bool enabled);
bool bench_pan_enabled(void);
void bench_move_set(bool enabled);
bool bench_move_enabled(void);
void bench_pan_tick(void);
void bench_pan_neutral(void);
