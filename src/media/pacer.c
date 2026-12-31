/* media/pacer.c - even playout for frames that arrive in bursts (see pacer.h). */
#include "pacer.h"

#include <string.h>

#define AUTO_START_MS  150.0
#define AUTO_MAX_MS    200.0
#define AUTO_WINDOW_MS 500.0
#define AUTO_DECAY_MS  5.0

void pacer_reset(pacer_t *p) { memset(p, 0, sizeof(*p)); }

/* #49 keeps the next frame in its own slot instead of rebuilding the entire buffer. */
static bool play_slightly_late(pacer_t *p, double arrival_ms, double interval_ms) {
    if (!p->improved || p->next_ms + interval_ms <= arrival_ms) return false;
    p->next_ms = arrival_ms;
    if (p->adjust_ms < 0) p->adjust_ms = 0;
    return true;
}

static double schedule_manual(pacer_t *p, double arrival_ms, double interval_ms, double max_ms) {
    if (p->next_ms <= 0) {
        p->next_ms = arrival_ms + max_ms;
    } else {
        p->next_ms += interval_ms + p->adjust_ms;
        if (p->next_ms < arrival_ms && !play_slightly_late(p, arrival_ms, interval_ms)) {
            p->next_ms = arrival_ms + max_ms;
            p->adjust_ms = 0;
            p->win_ms = 0;
            p->restarts++;
        } else if (p->next_ms > arrival_ms + max_ms) { /* never hold a frame longer than asked */
            p->next_ms = arrival_ms + max_ms;
        }
    }
    double lead = p->next_ms - arrival_ms;
    if (p->win_ms <= 0 || lead < p->win_min) p->win_min = lead;
    p->delay_ms = p->delay_ms > 0 ? p->delay_ms * 0.95 + lead * 0.05 : lead;
    p->win_ms += interval_ms;
    if (p->win_ms >= PACER_WINDOW_MS) {
        /* spend the spare lead (or win some back) over the next window, within PACER_MAX_SPEED */
        double frames = PACER_WINDOW_MS / interval_ms;
        double adj = (PACER_MARGIN_MS - p->win_min) / frames;
        double lim = interval_ms * PACER_MAX_SPEED;
        p->adjust_ms = adj < -lim ? -lim : adj > lim ? lim : adj;
        p->win_ms = 0;
    }
    return p->next_ms;
}

/* #52 measures a burst by the span of source-clock offsets. Re-anchor each window
 * so a 59.94 fps clock does not slowly turn into an apparent stall. */
static void track_arrivals(pacer_t *p, double offset, double interval_ms) {
    if (!p->win_ms || offset < p->low_ms) p->low_ms = offset;
    if (!p->win_ms || offset > p->high_ms) p->high_ms = offset;
    p->win_ms += interval_ms;
    if (p->win_ms + 0.01 < AUTO_WINDOW_MS) return;

    p->source_ms += p->low_ms;
    double needed = p->high_ms - p->low_ms + PACER_MARGIN_MS + interval_ms;
    p->target_ms -= AUTO_DECAY_MS;
    if (needed > p->target_ms) p->target_ms = needed;
    if (p->target_ms > AUTO_MAX_MS) p->target_ms = AUTO_MAX_MS;

    double rate = (p->target_ms - (p->next_ms - p->source_ms)) / p->win_ms;
    if (rate > PACER_MAX_SPEED) rate = PACER_MAX_SPEED;
    if (rate < -PACER_MAX_SPEED) rate = -PACER_MAX_SPEED;
    p->adjust_ms = interval_ms * rate;
    p->win_ms = 0;
}

static double schedule_auto(pacer_t *p, double arrival_ms, double interval_ms) {
    p->source_ms += interval_ms;
    double offset = arrival_ms - p->source_ms;
    double gap = arrival_ms - p->last_ms;
    if (gap > interval_ms / 2) {
        p->batch_ms = 0;
        if (p->next_ms == p->last_ms && gap < interval_ms * 1.5) {
            /* Normal cadence after a miss means the timeline moved without a backlog. */
            p->source_ms = arrival_ms;
            p->adjust_ms = interval_ms * PACER_MAX_SPEED;
            p->win_ms = p->delay_ms = offset = 0;
        }
    }
    /* Compress an oversized batch so its tail does not bunch at the delay cap. */
    double keep = p->batch_ms > AUTO_WINDOW_MS ? AUTO_START_MS : 0;
    double step = interval_ms + p->adjust_ms;
    if (p->batch_ms > AUTO_MAX_MS && p->next_ms + step - arrival_ms > keep)
        step = interval_ms * (AUTO_MAX_MS - keep) / (p->batch_ms - keep);
    p->next_ms += step;
    if (p->next_ms < arrival_ms) {
        if (!play_slightly_late(p, arrival_ms, interval_ms)) {
            p->restarts++;
            p->next_ms = arrival_ms;
        }
        /* Even a small deadline miss can start a batch larger than the delay cap. */
        p->batch_ms = offset;
        if (offset > AUTO_WINDOW_MS && gap > AUTO_WINDOW_MS) {
            /* A whole window went missing. Start tracking from the first new arrival. */
            p->source_ms = arrival_ms;
            p->win_ms = p->delay_ms = offset = 0;
            p->adjust_ms = interval_ms * PACER_MAX_SPEED;
        }
    }
    if (p->next_ms > arrival_ms + AUTO_MAX_MS) p->next_ms = arrival_ms + AUTO_MAX_MS;
    p->last_ms = arrival_ms;
    p->delay_ms += (p->next_ms - arrival_ms - p->delay_ms) * 0.05;
    track_arrivals(p, offset, interval_ms);
    return p->next_ms;
}

/* Requested fps can exceed the steady rate of frames actually delivered. Confirm
 * four similar, slower gaps before stretching the timeline. Smooth millisecond
 * quantisation, but leave stalls and back-to-back packets to the normal pacer. */
static double cadence_interval(pacer_t *p, double arrival_ms, double interval_ms, bool enabled) {
    enum { CONFIRM_GAPS = 4 };
    double gap = arrival_ms - p->cadence_arrival_ms;
    p->cadence_arrival_ms = arrival_ms;
    if (!enabled || p->next_ms <= 0 || gap <= interval_ms + 1.0 || gap > 75.0) {
        p->slow_gaps = 0;
        return interval_ms;
    }
    double tolerance = interval_ms * 0.25;
    if (!p->slow_gaps || gap < p->slow_ms - tolerance || gap > p->slow_ms + tolerance) {
        p->slow_gaps = 1;
        p->slow_ms = gap;
        return interval_ms;
    }
    if (p->slow_gaps < CONFIRM_GAPS) ++p->slow_gaps;
    p->slow_ms += (gap - p->slow_ms) / p->slow_gaps;
    return p->slow_gaps == CONFIRM_GAPS ? p->slow_ms : interval_ms;
}

double pacer_schedule_ex(pacer_t *p, double arrival_ms, double interval_ms, double max_ms, bool improved, bool adaptive,
                         bool improved_schedule) {
    interval_ms = cadence_interval(p, arrival_ms, interval_ms, improved_schedule);
    if (p->improved != improved || (p->target_ms > 0) != adaptive) {
        /* Preserve the deadline, audio delay and restart count. Windows and batch
         * estimates from a different scheduling policy are no longer valid. */
        p->improved = improved;
        p->win_min = p->win_ms = p->adjust_ms = 0;
        p->low_ms = p->high_ms = p->batch_ms = 0;
        if (adaptive) {
            if (p->target_ms <= 0) p->target_ms = AUTO_START_MS;
            p->last_ms = arrival_ms;
            p->source_ms = arrival_ms - interval_ms;
            if (p->next_ms <= 0) {
                p->delay_ms = p->target_ms;
                p->next_ms = arrival_ms + p->target_ms - interval_ms;
            }
        } else {
            p->target_ms = p->source_ms = p->last_ms = 0;
        }
        double cap = adaptive ? AUTO_MAX_MS : max_ms;
        if (p->delay_ms > cap) p->delay_ms = cap;
    }
    return adaptive ? schedule_auto(p, arrival_ms, interval_ms) : schedule_manual(p, arrival_ms, interval_ms, max_ms);
}

double pacer_schedule_x2(pacer_t *p, double arrival_ms, double interval_ms, double max_ms, bool improved,
                         bool adaptive) {
    return pacer_schedule_ex(p, arrival_ms, interval_ms, max_ms, improved, adaptive, false);
}

double pacer_schedule(pacer_t *p, double arrival_ms, double interval_ms, double max_ms) {
    return pacer_schedule_x2(p, arrival_ms, interval_ms, max_ms, false, false);
}
