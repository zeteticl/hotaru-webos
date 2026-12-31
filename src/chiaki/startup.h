/* chiaki/startup.h - bounded per-second stream counters, always accessed under the session stats lock. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

enum { STARTUP_SECONDS = 60, STARTUP_BUCKET_MS = 1000 };
typedef struct {
    uint64_t bytes;
    unsigned frames, accepted, rejects;
    int gap_ms;  /* largest interval ending in this second, -1 without two submissions */
    int capture; /* last state sampled by the main loop, -1 if the loop missed this second */
} startup_second_t;

typedef struct {
    uint32_t start, last_accepted;
    unsigned next;
    bool started, have_accepted;
    startup_second_t second[STARTUP_SECONDS];
} startup_trace_t;

/* The enclosing stats are reset in media_begin. Ignore duplicate connected events. */
static inline void startup_begin(startup_trace_t *t, uint32_t now) {
    if (t->started) return;
    t->started = true;
    t->start = now;
    for (unsigned i = 0; i < STARTUP_SECONDS; ++i) t->second[i] = (startup_second_t){ .gap_ms = -1, .capture = -1 };
}

static inline startup_second_t *startup_bucket(startup_trace_t *t, uint32_t now) {
    if (!t->started || t->next == STARTUP_SECONDS) return NULL;
    unsigned i = (now - t->start) / STARTUP_BUCKET_MS;
    return i >= t->next && i < STARTUP_SECONDS ? &t->second[i] : NULL;
}

static inline void startup_receive(startup_trace_t *t, uint32_t now, uint64_t bytes) {
    startup_second_t *s = startup_bucket(t, now);
    if (!s) return;
    s->bytes += bytes;
    s->frames++;
}

static inline void startup_submit(startup_trace_t *t, uint32_t now, bool accepted) {
    startup_second_t *s = startup_bucket(t, now);
    if (!s) return;
    if (!accepted) {
        ++s->rejects;
        return;
    }
    ++s->accepted;
    if (t->have_accepted) {
        int gap = (int)(now - t->last_accepted);
        if (gap > s->gap_ms) s->gap_ms = gap;
    }
    t->last_accepted = now;
    t->have_accepted = true;
}

/* Count frames in their original seconds even if the main thread is late.
 * Emit at most one closed second per poll. Never duplicate an old pad reading. */
static inline unsigned startup_take(startup_trace_t *t, uint32_t now, int capture, startup_second_t *out) {
    if (!t->started || t->next == STARTUP_SECONDS) return 0;
    startup_second_t *current = startup_bucket(t, now);
    if (current) current->capture = capture;
    if ((now - t->start) / STARTUP_BUCKET_MS <= t->next) return 0;
    *out = t->second[t->next];
    return ++t->next;
}
