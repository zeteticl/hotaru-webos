/* benchmark.h - volatile LAN comparisons. A run starts only from the Lab confirmation screen. */
#pragma once
#include "config/config.h"
#include "chiaki/session.h"
#include <stdbool.h>
#include <stdint.h>

enum { BENCH_COUNT = 144, BENCH_WINDOWS = 3, BENCH_PAUSE_MS = 12000 };
enum { BENCH_PAN_SECONDS = 15, BENCH_PAN_PERCENT = 80 };
enum { BENCH_CANCEL_HOLD_MS = 1200 };
typedef enum {
    BENCH_MODE_QUICK,
    BENCH_MODE_FULL,
    BENCH_MODE_PRESET,
    BENCH_MODE_REPEAT,
    BENCH_MODE_LATENCY,
    BENCH_MODE_EXTENDED,
    BENCH_MODE_COUNT
} bench_mode_t;
typedef enum { BENCH_PERFORMANCE, BENCH_BALANCED, BENCH_QUALITY, BENCH_GOAL_BUFFER, BENCH_GOAL_COUNT } bench_goal_t;
typedef enum { BENCH_AUDIO_MEASURED, BENCH_AUDIO_UNKNOWN, BENCH_AUDIO_EXCLUDED } bench_audio_t;
typedef enum { BENCH_MOTION_UNKNOWN, BENCH_MOTION_LIKELY, BENCH_MOTION_LOW, BENCH_MOTION_STALLED } bench_motion_t;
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
    double warm_mbps, right_mbps, left_mbps, min_fps, stall_ms;
    unsigned p95_ms, p99_ms; /* submission intervals. 250 is the overflow bin */
    unsigned right_ms, left_ms, low_ms;
    unsigned pan_peak, pan_switches, pan_interruptions, pan_updates;
    bool manual_override; /* player moved a stick that was automated */
    int pan_min, pan_max; /* signed horizontal commands, independent of the physical controller */
    double wait_avg_ms, cpu_avg, cpu_peak, rss_avg_mib, rss_peak_mib; /* -1 when unavailable */
    int peak_zone_mc; /* thermal zone 0 in millidegrees Celsius, -1 when unavailable */
    bench_motion_t motion;
    unsigned audio_attempts, audio_rejects, audio_drops; /* NDL calls, refused calls, feeder queue drops */
    bool audio_missing, audio_over_limit;                /* any measured window, excluding warm-up */
} bench_row_t;
typedef struct {
    bench_phase_t phase;
    bench_mode_t mode;
    int count, index, done, passed; /* index is zero-based */
    unsigned seconds;               /* elapsed in this phase */
    uint32_t pause_ms;              /* total wait in BENCH_PAUSE, otherwise zero */
    unsigned retry;                 /* 1 or 2 while waiting for or running the same profile again */
    const char *note;               /* public static text, optional */
    bench_row_t row[BENCH_COUNT];
} bench_state_t;
const bench_state_t *app_bench_state(void);
const char *app_bench_unavailable(void); /* NULL if the selected console is eligible */
bool app_bench_start(bool full);         /* full: 80 modes. quick: 10 at 1080p60 HEVC 20 Mbps */
int bench_mode_count(bench_mode_t mode);
void bench_mode_profile(int index, bench_mode_t mode, bench_row_t *out);
bool app_bench_start_mode(bench_mode_t mode);
/* Only an explicit confirmation on a complete comparison may change settings. */
bool app_bench_apply(bench_goal_t goal);
/* A single measured window over 1% excludes that profile, including its other repeats. */
static inline bool bench_audio_excess(unsigned attempts, unsigned rejects) {
    return (uint64_t)rejects * 100 > attempts;
}
bench_audio_t bench_profile_audio(const bench_state_t *s, int index);
int bench_recommend(const bench_state_t *s, bench_goal_t goal);
double bench_spread(const bench_state_t *s, int index);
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
void bench_pan_tick(const session_pad_t *player);
bool bench_pan_overridden(void);
void bench_pan_neutral(void);
void bench_pan_snapshot(bench_row_t *row, bool interrupted);
/* Only the 30-second measurement on the main thread. No per-frame /proc reads. */
void bench_resources_begin(void);
void bench_resources_tick(bench_row_t *row, bool final);
void bench_pan_elapsed(unsigned *right, unsigned *left);
