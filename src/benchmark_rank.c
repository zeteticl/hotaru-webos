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

/* Keep completed video results visible even when the decoder rejected audio.
 * One bad interval must not disappear in a 30 s average or a three-run median.
 * Old results without audio counters can still be compared on video alone. */
bench_audio_t bench_profile_audio(const bench_state_t *s, int index) {
    if (!s || index < 0 || index >= s->count || s->count > BENCH_COUNT) return BENCH_AUDIO_UNKNOWN;
    bool repeat = s->mode == BENCH_MODE_REPEAT;
    bench_audio_t health = BENCH_AUDIO_MEASURED;
    for (int i = repeat ? 0 : index; i < (repeat ? s->count : index + 1); ++i) {
        const bench_row_t *r = &s->row[i];
        if (repeat && !same_profile(r, &s->row[index])) continue;
        if (r->audio_over_limit || bench_audio_excess(r->audio_attempts, r->audio_rejects)) return BENCH_AUDIO_EXCLUDED;
        if (r->audio_missing || !r->audio_attempts) health = BENCH_AUDIO_UNKNOWN;
    }
    return health;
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
static bool better(const bench_state_t *s, int ai, int bi, bench_goal_t goal) {
    const bench_row_t *a = &s->row[ai], *b = &s->row[bi];
    if (a->result != BENCH_OK) return false;
    if (b->result != BENCH_OK) return true;
    bench_audio_t aa = bench_profile_audio(s, ai), ab = bench_profile_audio(s, bi);
    if (aa != ab) return aa < ab;

    if (goal == BENCH_GOAL_BUFFER && a->wait_avg_ms != b->wait_avg_ms) return a->wait_avg_ms < b->wait_avg_ms;
    /* All runs take the same number of windows. Tiny differences in their elapsed time must
     * not decide between equal gap counts, even if the displayed per-minute rates differ. */
    if (a->gaps != b->gaps) return a->gaps < b->gaps;
    int sa = whole_ms(a->stall_ms), sb = whole_ms(b->stall_ms);
    if (sa != sb) return sa < sb;
    /* Pacer resets are implementation events. Compare the observed cadence of
     * successful submissions instead, before any requested quality preference. */
    if (a->p99_ms != b->p99_ms) return a->p99_ms < b->p99_ms;
    if (a->p95_ms != b->p95_ms) return a->p95_ms < b->p95_ms;
    if (a->rejects != b->rejects) return a->rejects < b->rejects;
    int ma = fps_band(a->min_fps), mb = fps_band(b->min_fps);
    if (ma != mb) return ma > mb;
    int fa = fps_band(a->accepted_fps), fb = fps_band(b->accepted_fps);
    if (fa != fb) return fa > fb;
    if (aa == BENCH_AUDIO_MEASURED) {
        uint64_t ra = (uint64_t)a->audio_rejects * b->audio_attempts;
        uint64_t rb = (uint64_t)b->audio_rejects * a->audio_attempts;
        if (ra != rb) return ra < rb;
        if (a->audio_drops != b->audio_drops) return a->audio_drops < b->audio_drops;
        if (a->skips != b->skips) return a->skips < b->skips;
    }

    if (goal == BENCH_PERFORMANCE || goal == BENCH_GOAL_BUFFER) {
        /* Use comparable measurements only after delivery and audio health tie.
         * Round to one core percentage point and one MiB to avoid false precision. */
        int ca = whole_ms(a->cpu_avg), cb = whole_ms(b->cpu_avg);
        if (ca != cb) return ca < cb;
        int ra = whole_ms(a->rss_avg_mib), rb = whole_ms(b->rss_avg_mib);
        if (ra != rb) return ra < rb;
    } else {
        if (a->stream.height != b->stream.height) return a->stream.height > b->stream.height;
        int ra = a->stream.bitrate_kbps, rb = b->stream.bitrate_kbps;
        if (goal == BENCH_QUALITY && ra != rb) return ra > rb;
        if (goal == BENCH_BALANCED && (ra == BALANCED_KBPS) != (rb == BALANCED_KBPS)) return ra == BALANCED_KBPS;
    }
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
        while (j && better(s, i, order[j - 1], BENCH_PERFORMANCE)) {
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
    bool eligible = false;
    for (int i = 0; i < s->count; ++i) {
        bench_row_t expected;
        bench_mode_profile(i, s->mode, &expected);
        if (!same_profile(&s->row[i], &expected) || !valid_sample(&s->row[i])) return false;
        if (bench_profile_audio(s, i) != BENCH_AUDIO_EXCLUDED) eligible = true;
    }
    return eligible;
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
        if (bench_profile_audio(s, index) == BENCH_AUDIO_EXCLUDED) continue;
        const bench_row_t *r = &s->row[index];
        if (s->mode == BENCH_MODE_REPEAT) {
            /* The middle appearance in performance order is an actual run. Source order may
             * interleave the profiles, so never assume a fixed offset between repeats. */
            int prior = 0;
            for (int j = 0; j < i; ++j)
                if (same_profile(&s->row[order[j]], r)) ++prior;
            if (prior != REPEATS / 2) continue;
        }
        if (goal == BENCH_GOAL_BUFFER && (!isfinite(r->wait_avg_ms) || r->wait_avg_ms < 0)) continue;
        if (best < 0 || better(s, index, best, goal)) best = index;
    }
    return best;
}
