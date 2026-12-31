/* benchmark_rank.c - order completed Lab runs and recommend only from matched profiles. */
#include "benchmark.h"
#include "chiaki/bench_session.h"
#include <limits.h>
#include <math.h>

enum { WINDOW_MS = 10000, REPEATS = 3, BALANCED_KBPS = 10000 };

static bool same_profile(const bench_row_t *a, const bench_row_t *b) {
    const stream_settings_t *x = &a->stream, *y = &b->stream;
    return a->core == b->core && a->improved == b->improved && a->adaptive == b->adaptive && x->width == y->width &&
           x->height == y->height && x->fps == y->fps && x->codec == y->codec && x->hdr == y->hdr &&
           x->bitrate_kbps == y->bitrate_kbps && x->smooth_ms == y->smooth_ms;
}

/* A fixed grid keeps all comparisons transitive. Comparing pairs with fabs(a-b) < 0.3 would not.
 * The 60 fps profiles get no extra credit for a sample slightly above their target. */
static int fps_band(double fps) {
    if (!isfinite(fps) || fps < 0) return -1;
    return fps >= 60 ? 200 : (int)((fps * 10 + 1.5) / 3);
}

static int whole_ms(double ms) { return isfinite(ms) && ms >= 0 && ms < INT_MAX - 1 ? (int)(ms + 0.5) : INT_MAX; }

/* Measured Mbps depends on scene content. Only the requested bitrate is a profile preference.
 * Neither engine nor codec breaks a tie. Missing timing measurements sort after known ones. */
static bool better(const bench_row_t *a, const bench_row_t *b, bench_goal_t goal) {
    if (a->result != BENCH_OK) return false;
    if (b->result != BENCH_OK) return true;

    /* All runs take the same number of windows. Tiny differences in their elapsed time must
     * not decide between equal gap counts, even if the displayed per-minute rates differ. */
    if (a->gaps != b->gaps) return a->gaps < b->gaps;
    int sa = whole_ms(a->stall_ms), sb = whole_ms(b->stall_ms);
    if (sa != sb) return sa < sb;
    if (a->rejects != b->rejects) return a->rejects < b->rejects;
    if (a->restarts != b->restarts) return a->restarts < b->restarts;
    if (a->skips != b->skips) return a->skips < b->skips;
    int ma = fps_band(a->min_fps), mb = fps_band(b->min_fps);
    if (ma != mb) return ma > mb;
    int fa = fps_band(a->accepted_fps), fb = fps_band(b->accepted_fps);
    if (fa != fb) return fa > fb;

    if (goal != BENCH_PERFORMANCE) {
        if (a->stream.height != b->stream.height) return a->stream.height > b->stream.height;
        int ra = a->stream.bitrate_kbps, rb = b->stream.bitrate_kbps;
        if (goal == BENCH_QUALITY && ra != rb) return ra > rb;
        if (goal == BENCH_BALANCED && (ra == BALANCED_KBPS) != (rb == BALANCED_KBPS)) return ra == BALANCED_KBPS;
    }
    if (a->p99_ms != b->p99_ms) return a->p99_ms < b->p99_ms;
    if (a->p95_ms != b->p95_ms) return a->p95_ms < b->p95_ms;
    int da = whole_ms(a->delay_ms), db = whole_ms(b->delay_ms);
    if (da != db) return da < db;
    if (a->stream.height != b->stream.height) return a->stream.height > b->stream.height;
    return a->max_gap_ms >= 0 && (b->max_gap_ms < 0 || a->max_gap_ms < b->max_gap_ms);
}

int bench_rank_rows(const bench_state_t *s, int order[BENCH_COUNT]) {
    if (!s || !order) return 0;
    int rows = 0;
    for (int i = 0; i < s->count && i < BENCH_COUNT; ++i) {
        if (s->row[i].result == BENCH_EMPTY) continue;
        int j = rows++;
        while (j && better(&s->row[i], &s->row[order[j - 1]], BENCH_PERFORMANCE)) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = i;
    }
    return rows;
}

static bool valid_sample(const bench_row_t *r) {
    if (r->result != BENCH_OK || r->windows != BENCH_WINDOWS || r->sample_ms < BENCH_WINDOWS * WINDOW_MS ||
        r->sample_ms >= 2 * BENCH_WINDOWS * WINDOW_MS || r->max_gap_ms < 0 || r->max_gap_ms > 500 ||
        r->motion == BENCH_MOTION_STALLED || r->delay_ms < -1 || r->p95_ms > r->p99_ms ||
        r->p99_ms > BENCH_HIST_MAX_MS || !isfinite(r->fps) || r->fps <= 0 || !isfinite(r->accepted_fps) ||
        r->accepted_fps < 50 || !isfinite(r->min_fps) || r->min_fps < 50 || !isfinite(r->mbps) || r->mbps <= 0 ||
        !isfinite(r->gaps_min) || r->gaps_min < 0 || !isfinite(r->stall_ms) || r->stall_ms < 0)
        return false;
    /* Per-window health is checked at collection. Recheck the aggregate 1% rejection cap
     * against the integer number of accepted submissions, allowing for division roundoff. */
    return 99.0 * r->rejects <= r->accepted_fps * r->sample_ms / 1000.0 + 0.5;
}

bool bench_comparison_ready(const bench_state_t *s) {
    if (!s || s->phase != BENCH_END || (unsigned)s->mode >= BENCH_MODE_COUNT || s->count <= 0 ||
        s->count > BENCH_COUNT || s->count != bench_mode_count(s->mode) || s->done != s->count || s->passed != s->count)
        return false;
    for (int i = 0; i < s->count; ++i) {
        bench_row_t expected;
        bench_mode_profile(i, s->mode, &expected);
        if (!same_profile(&s->row[i], &expected) || !valid_sample(&s->row[i])) return false;
    }
    return true;
}

double bench_spread(const bench_state_t *s, int index) {
    if (!s || s->mode != BENCH_MODE_REPEAT || index < 0 || index >= s->count || s->count > BENCH_COUNT) return -1;
    const bench_row_t *ref = &s->row[index];
    double lo = ref->accepted_fps, hi = lo;
    int n = 0;
    for (int i = 0; i < s->count; ++i) {
        const bench_row_t *r = &s->row[i];
        if (!same_profile(r, ref)) continue;
        if (r->result != BENCH_OK || !isfinite(r->accepted_fps) || r->accepted_fps <= 0) return -1;
        if (r->accepted_fps < lo) lo = r->accepted_fps;
        if (r->accepted_fps > hi) hi = r->accepted_fps;
        ++n;
    }
    return n == REPEATS ? hi - lo : -1;
}

int bench_recommend(const bench_state_t *s, bench_goal_t goal) {
    if ((unsigned)goal >= BENCH_GOAL_COUNT || !bench_comparison_ready(s)) return -1;
    int order[BENCH_COUNT], best = -1;
    int count = bench_rank_rows(s, order);
    for (int i = 0; i < count; ++i) {
        int index = order[i];
        const bench_row_t *r = &s->row[index];
        if (s->mode == BENCH_MODE_REPEAT) {
            /* The middle appearance in performance order is an actual run. Source order may
             * interleave the profiles, so never assume a fixed offset between repeats. */
            int prior = 0;
            for (int j = 0; j < i; ++j)
                if (same_profile(&s->row[order[j]], r)) ++prior;
            if (prior != REPEATS / 2) continue;
        }
        if (best < 0 || better(r, &s->row[best], goal)) best = index;
    }
    return best;
}
