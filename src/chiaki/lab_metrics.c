#include "lab_metrics.h"
#include <SDL.h>
#include <stdlib.h>
#include <string.h>

static SDL_SpinLock lock;
static struct {
    lab_snapshot_t s;
    unsigned bad, attempts;
    uint32_t last_request;
    bool enabled, pending, cooling;
} m;
void lab_reset(bool recovery) {
    SDL_AtomicLock(&lock);
    memset(&m, 0, sizeof(m));
    m.s.queued = -1;
    m.enabled = recovery;
    SDL_AtomicUnlock(&lock);
}

void lab_snapshot(lab_snapshot_t *out) {
    SDL_AtomicLock(&lock);
    *out = m.s;
    SDL_AtomicUnlock(&lock);
}

static unsigned field(const char *msg, const char *key) {
    const char *p = strstr(msg, key);
    return p ? (unsigned)strtoul(p + strlen(key), NULL, 10) : 0;
}

void lab_record(const char *msg, uint32_t now) {
    if (!strncmp(msg, "HL reorder ", 11)) {
        unsigned jitter = field(msg, " jitter_us="), timeouts = field(msg, " timeouts=");
        unsigned budget = field(msg, " budget_ms="), ms = field(msg, " ms=");
        SDL_AtomicLock(&lock);
        m.s.has_window = true;
        m.s.reordered_at = now;
        m.s.jitter_us = jitter;
        m.s.timeouts = timeouts;
        m.s.budget_ms = budget;
        m.s.window_ms = ms;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL frames ", 10)) {
        unsigned missing = field(msg, " missing="), recovered = field(msg, " recovered=");
        SDL_AtomicLock(&lock);
        m.s.missing += missing;
        m.s.recovered += recovered;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL audio ", 9)) {
        unsigned dup = field(msg, " frame_dup="), late = field(msg, " frame_late=");
        SDL_AtomicLock(&lock);
        m.s.dup += dup;
        m.s.late += late;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL profile ", 11)) {
        unsigned rate = field(msg, " kbps="), codec = field(msg, " codec=");
        SDL_AtomicLock(&lock);
        m.s.target_kbps = rate;
        m.s.codec = codec;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL display ", 11)) {
        unsigned w = field(msg, " width="), h = field(msg, " height=");
        SDL_AtomicLock(&lock);
        m.s.width = w;
        m.s.height = h;
        SDL_AtomicUnlock(&lock);
    }
}

void lab_video(bool accepted, int queued, uint32_t now) {
    SDL_AtomicLock(&lock);
    m.s.seen = true;
    m.s.last_video = now;
    m.s.queued = queued;
    if (accepted) {
        m.bad = m.attempts = 0;
    } else {
        ++m.s.rejected;
        if (++m.bad >= 3) m.pending = true;
    }
    SDL_AtomicUnlock(&lock);
}

void lab_idr_sent(uint32_t now) {
    SDL_AtomicLock(&lock);
    ++m.s.requests;
    m.last_request = now;
    m.cooling = true;
    m.pending = false;
    m.bad = 0;
    SDL_AtomicUnlock(&lock);
}

static unsigned recovery_reason(uint32_t now, bool commit) {
    unsigned reason = 0;
    SDL_AtomicLock(&lock);
    /* now may have been sampled just before a worker acquired the lock. */
    if (m.cooling && (int32_t)(now - m.last_request) >= 2000) m.cooling = false;
    if (m.enabled && !m.cooling && m.s.seen && m.attempts < 2) {
        if (m.pending) reason = 1;
        else if ((int32_t)(now - m.s.last_video) >= 1800) reason = 2;
        if (reason && commit) {
            ++m.attempts;
            m.cooling = true;
            m.last_request = now;
            m.pending = false;
            m.bad = 0;
        }
    }
    SDL_AtomicUnlock(&lock);
    return reason;
}

bool lab_recovery_pending(uint32_t now) { return recovery_reason(now, false) != 0; }
unsigned lab_recovery_due(uint32_t now) { return recovery_reason(now, true); }
