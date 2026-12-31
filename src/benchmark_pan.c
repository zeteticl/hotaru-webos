/* benchmark_pan.c - optional, time-limited horizontal stick motion for LAN trials. */
#include "benchmark.h"
#include "chiaki/session.h"
#include <SDL.h>

enum { HALF_CYCLE_MS = 2500, REST_MS = 500, AXIS = 16384, LIMIT_MS = 30000, REFRESH_MS = 50 };
static struct {
    bool pan, move, active;
    int index;
    Uint32 start, last;
    Uint32 changed, right_ms, left_ms;
    int16_t left, right;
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
        motion.last = now - REFRESH_MS;
    }
    Uint32 elapsed = now - motion.start;
    /* With only Pan enabled outside Quick, spend half the measurement turning
     * right and half turning left. Keep Quick and character movement unchanged.
     * Always return to centre at the limit, even when a video report is late. */
    int16_t x = 0;
    if (elapsed < LIMIT_MS) {
        if (b->mode != BENCH_MODE_QUICK && motion.pan && !motion.move) x = elapsed < LIMIT_MS / 2 ? AXIS : -AXIS;
        else if (elapsed % HALF_CYCLE_MS >= REST_MS) x = (elapsed / HALF_CYCLE_MS) % 2 ? AXIS : -AXIS;
    }
    session_pad_t pad = { .left_x = motion.move ? x : 0, .right_x = motion.pan ? x : 0 };
    if (motion.left == pad.left_x && motion.right == pad.right_x && now - motion.last < REFRESH_MS) return;
    account_until(now);
    motion.left = pad.left_x;
    motion.right = pad.right_x;
    motion.last = now;
    session_set_pad(&pad);
}
