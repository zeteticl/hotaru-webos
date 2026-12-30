/* tests/lab/pacer_x2.c - deterministic playback under isolated and combined PR #49 and #52 switches.
 * Build with gcc -std=c11 -Wall -Wextra -Werror -Isrc tests/lab/pacer_x2.c src/media/pacer.c -o pacer_x2
 */
#include "media/pacer.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

#ifdef NDEBUG
#error "The pacer regression needs assertions enabled"
#endif

static void near_ms(double actual, double value) { assert(fabs(actual - value) < 1e-6); }

/* Replay the 115 ms pauses and the 136 ms late batch in #49. Both switches off
 * must keep the original schedule and counters, including the old refill. */
static void manual_bursts(bool improved) {
    const double period = 1000.0 / 60;
    pacer_t p, original;
    pacer_reset(&p);
    pacer_reset(&original);
    double previous = 0;
    for (int i = 0; i < 60 * 60; i++) {
        double sent = i * period;
        double phase = sent - 500.0 * (int)(sent / 500.0);
        double arrival = phase < 115 ? sent - phase + 115 : sent;
        double due = pacer_schedule_x2(&p, arrival, period, 200, improved, false);
        assert(due >= arrival && due <= arrival + 200);
        near_ms(due, pacer_schedule(&original, arrival, period, 200));
        if (i >= 60 * 40) assert(due - previous > period * 0.95 && due - previous < period * 1.05);
        previous = due;
    }
    assert(p.delay_ms > 115 && p.delay_ms < 160);
    unsigned before = p.restarts;
    double arrival = 60000 + 136;
    double first = pacer_schedule_x2(&p, arrival, period, 200, improved, false);
    near_ms(first, improved ? arrival : arrival + 200);
    assert(p.restarts == before + (improved ? 0u : 1u));
    near_ms(pacer_schedule(&original, arrival, period, 200), arrival + 200);
    double second = pacer_schedule_x2(&p, arrival, period, 200, improved, false);
    if (improved) assert(second - first > period * 0.95 && second - first < period * 1.05);
    before = p.restarts;
    near_ms(pacer_schedule_x2(&p, second + 400, period, 200, improved, false), second + 600);
    assert(p.restarts == before + 1);
}

/* Isolate the less-than-one-interval threshold, with a negative speed correction. */
static void late_boundary(bool improved, bool adaptive) {
    for (int late = 19; late <= 20; late++) {
        pacer_t p = { 0 };
        double limit = adaptive ? 0 : 100;
        double first = pacer_schedule_x2(&p, 1000, 20, limit, improved, adaptive);
        near_ms(first, adaptive ? 1150 : 1100);
        p.adjust_ms = -0.25;
        double arrival = first + 19.75 + late;
        bool soft = improved && late < 20;
        double due = pacer_schedule_x2(&p, arrival, 20, limit, improved, adaptive);
        near_ms(due, arrival + (adaptive || soft ? 0 : limit));
        assert(p.restarts == (soft ? 0u : 1u));
        if (soft) {
            near_ms(p.adjust_ms, 0);
            near_ms(pacer_schedule_x2(&p, arrival, 20, limit, improved, adaptive), due + 20);
        }
    }
}

/* #52. Source frames arrive at 29.97/59.94 fps. A 235 ms batch interrupts the
 * recurring 115 ms stalls, followed by more than twenty seconds without stalls. */
static void auto_bursts(bool improved, int fps) {
    double period = 1000.0 / fps, previous = 0, worst = 0, shortest = period;
    pacer_t p = { 0 };
    for (int i = 0; i < fps * 90; i++) {
        double sent = i * 1001.0 / fps;
        double start = (int)(sent / 500) * 500.0;
        double until = start + (start == 60000 ? 235 : 115);
        double arrival = (int)((sent < until ? until : sent) + 0.5);
        double due = pacer_schedule_x2(&p, arrival, period, 0, improved, true);
        if (!i) near_ms(due, arrival + 150);
        assert(due >= arrival && due <= arrival + 200 && due >= previous);
        assert(p.delay_ms >= 0 && p.delay_ms <= 200 && p.target_ms > 0 && p.target_ms <= 200);
        assert(fabs(p.adjust_ms) <= period * PACER_MAX_SPEED);
        if (i > fps * 40) {
            if (due - previous > worst) worst = due - previous;
            if (due - previous < shortest) shortest = due - previous;
        }
        previous = due;
    }
    assert(worst < 150 && shortest > period * 0.7);
    assert(p.delay_ms > 100 && p.delay_ms < 165);
    for (int i = 0; i < fps * 24; i++) pacer_schedule_x2(&p, p.last_ms + period, period, 100, improved, true);
    assert(p.delay_ms < 50);
    double arrival = p.last_ms + 1000;
    near_ms(pacer_schedule_x2(&p, arrival, period, 0, improved, true), arrival);
    near_ms(p.source_ms, arrival);
    near_ms(p.win_ms, period);
    double due = pacer_schedule_x2(&p, arrival + period, period, 0, improved, true);
    assert(due >= arrival + period && due <= arrival + period * 1.05);
}

/* Live changes must clear stale tracking without refilling the delay, including an
 * improved-only change in either mode. Keep the audio delay and session counters. */
static void mode_changes(void) {
    for (int from = 0; from < 4; ++from) {
        for (int to = 0; to < 4; ++to) {
            if (from == to) continue;
            pacer_t p = { 0 };
            for (int i = 0; i < 12; i++) pacer_schedule_x2(&p, 1000 + i * 20, 20, 150, from & 1, from & 2);
            double previous = p.next_ms;
            p.restarts = 3;
            p.adjust_ms = -0.25;
            p.batch_ms = 320;
            p.low_ms = -80;
            p.high_ms = 60;
            double due = pacer_schedule_x2(&p, 1240, 20, 150, to & 1, to & 2);
            near_ms(due, previous + 20);
            near_ms(p.delay_ms, 150);
            assert(p.restarts == 3);
            near_ms(p.adjust_ms, 0);
            near_ms(p.batch_ms, 0);
            near_ms(p.win_ms, 20);
            near_ms(p.low_ms, 0);
            near_ms(p.high_ms, 0);
            assert((p.target_ms > 0) == !!(to & 2));
            if (to & 2) near_ms(p.source_ms, 1240);
            else near_ms(p.source_ms, 0);
            pacer_reset(&p);
            assert(!p.restarts && !p.improved && !p.next_ms && !p.delay_ms && !p.target_ms);
        }
    }
    pacer_t p = { 0 };
    near_ms(pacer_schedule(&p, 100, 20, 300), 400);
    near_ms(pacer_schedule_x2(&p, 120, 20, 0, false, true), 320);
    near_ms(p.delay_ms, 200);
    near_ms(pacer_schedule(&p, 140, 20, 100), 240);
    near_ms(p.delay_ms, 100);
}

/* Both switches: a 210 ms hold misses a 200 ms deadline by less than a frame.
 * Preserve the batch estimate so Auto can still distribute the tail. */
static void combined_batch(void) {
    pacer_t p = { 0 };
    near_ms(pacer_schedule_x2(&p, 1000, 20, 0, true, true), 1150);
    p.next_ms = 1200;
    near_ms(pacer_schedule_x2(&p, 1230, 20, 0, true, true), 1230);
    near_ms(p.batch_ms, 210);
    assert(!p.restarts);
    double next = pacer_schedule_x2(&p, 1230, 20, 0, true, true);
    assert(next > 1249 && next < 1250);
}

int main(void) {
    for (int i = 0; i <= 1; ++i) {
        manual_bursts(i);
        late_boundary(i, false);
        late_boundary(i, true);
        auto_bursts(i, 30);
        auto_bursts(i, 60);
    }
    mode_changes();
    combined_batch();
    puts("pacer X2: 4 policies, 12 live transitions, late deadlines and burst recovery passed");
    return 0;
}
