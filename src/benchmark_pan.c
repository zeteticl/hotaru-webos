/* benchmark_pan.c - optional, time-limited horizontal stick motion for LAN trials. */
#include "benchmark.h"
#include "chiaki/session.h"
#include <SDL.h>

enum {
    MOVE_HALF_MS = 2500,
    MOVE_REST_MS = 500,
    MOVE_AXIS = 16384,
    PAN_AXIS = (INT16_MAX * BENCH_PAN_PERCENT + 50) / 100,
    PAN_MS = BENCH_PAN_SECONDS * 1000,
    LIMIT_MS = 2 * PAN_MS,
    REFRESH_MS = 50
};
static struct {
    bool pan, move, active;
    int index;
    Uint32 start, last;
    Uint32 changed, right_ms, left_ms;
    int16_t left, right;
    int min, max, previous;
    unsigned switches, interruptions, updates;
} motion;

/* Track the time between actual changes to the requested horizontal axis.
 * This cannot tell whether the game accepted the command or moved its camera. */
static void account_until(Uint32 now) {
    if (motion.right > 0) motion.right_ms += now - motion.changed;
    if (motion.right < 0) motion.left_ms += now - motion.changed;
    motion.changed = now;
}

void bench_pan_elapsed(unsigned *right, unsigned *left) {
    *right = motion.active ? motion.right_ms : 0;
    *left = motion.active ? motion.left_ms : 0;
    if (motion.active) {
        Uint32 dt = SDL_GetTicks() - motion.changed;
        if (motion.right > 0) *right += dt;
        if (motion.right < 0) *left += dt;
    }
}

void bench_pan_snapshot(bench_row_t *row, bool interrupted) {
    if (!motion.active) return;
    bench_pan_elapsed(&row->right_ms, &row->left_ms);
    row->pan_min = motion.min;
    row->pan_max = motion.max;
    row->pan_peak = (unsigned)(motion.max > -motion.min ? motion.max : -motion.min);
    row->pan_switches = motion.switches;
    row->pan_interruptions = motion.interruptions;
    if (interrupted && motion.right && SDL_GetTicks() - motion.start < LIMIT_MS) ++row->pan_interruptions;
    row->pan_updates = motion.updates;
}

void bench_pan_neutral(void) {
    if (!motion.active) return;
    const session_pad_t idle = { 0 };
    session_set_pad(&idle);
    motion.active = false;
    motion.left = motion.right = 0;
}

void bench_pan_set(bool enabled) {
    if (enabled && app_bench_running()) return;
    if (!enabled && motion.pan) bench_pan_neutral();
    motion.pan = enabled;
}

void bench_move_set(bool enabled) {
    if (enabled && app_bench_running()) return;
    if (!enabled && motion.move) bench_pan_neutral();
    motion.move = enabled;
}

bool bench_pan_enabled(void) { return motion.pan; }
bool bench_move_enabled(void) { return motion.move; }

void bench_pan_tick(void) {
    const bench_state_t *b = app_bench_state();
    if (b->phase != BENCH_MEASURE || (!motion.pan && !motion.move)) {
        bench_pan_neutral();
        return;
    }
    Uint32 now = SDL_GetTicks();
    if (!motion.active || motion.index != b->index) {
        bench_pan_neutral();
        motion.active = true;
        motion.index = b->index;
        motion.start = motion.changed = now;
        motion.right_ms = motion.left_ms = 0;
        motion.min = motion.max = motion.previous = 0;
        motion.switches = motion.interruptions = motion.updates = 0;
        motion.last = now - REFRESH_MS;
    }
    Uint32 elapsed = now - motion.start;
    /* The camera uses one continuous turn per half in every test. The left
     * stick has its own clock pattern and cannot interrupt or reverse Pan. */
    session_pad_t pad = { 0 };
    if (elapsed < LIMIT_MS) {
        if (motion.pan) pad.right_x = elapsed < PAN_MS ? PAN_AXIS : -PAN_AXIS;
        if (motion.move && elapsed % MOVE_HALF_MS >= MOVE_REST_MS)
            pad.left_x = (elapsed / MOVE_HALF_MS) % 2 ? MOVE_AXIS : -MOVE_AXIS;
    }
    if (motion.left == pad.left_x && motion.right == pad.right_x && now - motion.last < REFRESH_MS) return;
    account_until(now);
    /* Count commands sent by this benchmark, never a player's live input. */
    if (pad.right_x) {
        ++motion.updates;
        if (motion.previous && (motion.previous < 0) != (pad.right_x < 0)) ++motion.switches;
        motion.previous = pad.right_x;
        if (pad.right_x > motion.max) motion.max = pad.right_x;
        if (pad.right_x < motion.min) motion.min = pad.right_x;
    } else if (motion.right && elapsed < LIMIT_MS) ++motion.interruptions;
    motion.left = pad.left_x;
    motion.right = pad.right_x;
    motion.last = now;
    session_set_pad(&pad);
}
