/* chiaki/lab_metrics.c - publish stream samples without rendering on worker threads. */
#include "lab_metrics.h"
#include <SDL.h>
#include <limits.h>
#include <string.h>

static SDL_SpinLock lock;
static struct {
    lab_snapshot_t s;
    unsigned bad, attempts;
    uint32_t last_request;
    bool enabled, pending, cooling;
} m = { .s = { .queued = -1, .delay_ms = -1, .udp_delta = -1, .codec = UINT_MAX } };

void lab_reset(bool recovery) {
    SDL_AtomicLock(&lock);
    memset(&m, 0, sizeof(m));
    m.s.queued = m.s.delay_ms = -1;
    m.s.udp_delta = -1;
    m.s.codec = UINT_MAX;
    m.enabled = recovery;
    SDL_AtomicUnlock(&lock);
}

void lab_snapshot(lab_snapshot_t *out) {
    SDL_AtomicLock(&lock);
    *out = m.s;
    SDL_AtomicUnlock(&lock);
}

void lab_playback(bool core, int delay_ms, unsigned restarts) {
    SDL_AtomicLock(&lock);
    m.s.has_playback = true;
    m.s.core = core;
    m.s.delay_ms = delay_ms;
    m.s.restarts = restarts;
    SDL_AtomicUnlock(&lock);
}

void lab_submit_window(int max_gap_ms, unsigned long_gaps, unsigned audio_skips, uint32_t now) {
    SDL_AtomicLock(&lock);
    m.s.has_submit = true;
    m.s.submit_gap_ms = max_gap_ms;
    m.s.long_gaps = long_gaps;
    m.s.audio_skips = audio_skips;
    m.s.submit_at = now;
    SDL_AtomicUnlock(&lock);
}

void lab_udp(int64_t delta) {
    SDL_AtomicLock(&lock);
    m.s.udp_delta = delta >= 0 ? delta : -1;
    SDL_AtomicUnlock(&lock);
}

/* Keep a missing, malformed or out-of-range field distinct from a real zero.
 * Parse outside the spin lock, including the paired counters in a single report. */
static bool field(const char *msg, const char *key, unsigned *out) {
    const char *p = strstr(msg, key);
    if (!p) return false;
    p += strlen(key);
    if (*p < '0' || *p > '9') return false;
    unsigned n = 0;
    do {
        unsigned digit = (unsigned)(*p++ - '0');
        if (n > (UINT_MAX - digit) / 10) return false;
        n = n * 10 + digit;
    } while (*p >= '0' && *p <= '9');
    if (*p && *p != ' ') return false;
    *out = n;
    return true;
}

void lab_record(const char *msg, uint32_t now) {
    if (!strncmp(msg, "HL quality ", 11)) {
        unsigned mask, target = 0;
        bool valid = field(msg, " mask=", &mask) && (mask & 1u) && field(msg, " target=", &target);
        SDL_AtomicLock(&lock);
        m.s.has_target = valid;
        m.s.target_bitrate = target;
        m.s.target_at = now;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL cc ", 6)) {
        unsigned a, b, windows = 0;
        bool valid = field(msg, " a_lost=", &a) && field(msg, " b_lost=", &b);
        field(msg, " windows=", &windows);
        SDL_AtomicLock(&lock);
        m.s.has_cc = valid;
        m.s.cc_windows = windows;
        m.s.loss_delta = valid ? (int64_t)a - b : 0;
        m.s.cc_at = now;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL reorder ", 11)) {
        unsigned jitter, timeouts, budget, ms;
        if (!field(msg, " jitter_us=", &jitter) || !field(msg, " timeouts=", &timeouts) ||
            !field(msg, " budget_ms=", &budget) || !field(msg, " ms=", &ms))
            return;
        SDL_AtomicLock(&lock);
        m.s.has_window = true;
        m.s.reordered_at = now;
        m.s.jitter_us = jitter;
        m.s.timeouts = timeouts;
        m.s.budget_ms = budget;
        m.s.window_ms = ms;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL frames ", 10)) {
        unsigned missing, recovered;
        if (!field(msg, " missing=", &missing) || !field(msg, " recovered=", &recovered)) return;
        SDL_AtomicLock(&lock);
        m.s.has_frames = true;
        m.s.missing += missing;
        m.s.recovered += recovered;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL audio ", 9)) {
        unsigned dup, late;
        if (!field(msg, " frame_dup=", &dup) || !field(msg, " frame_late=", &late)) return;
        SDL_AtomicLock(&lock);
        m.s.has_audio = true;
        m.s.dup += dup;
        m.s.late += late;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL profile ", 11)) {
        unsigned rate = 0, codec = UINT_MAX, w = 0, h = 0;
        field(msg, " kbps=", &rate);
        field(msg, " codec=", &codec);
        field(msg, " width=", &w);
        field(msg, " height=", &h);
        SDL_AtomicLock(&lock);
        m.s.target_kbps = rate;
        m.s.codec = codec;
        m.s.requested_width = w;
        m.s.requested_height = h;
        SDL_AtomicUnlock(&lock);
    } else if (!strncmp(msg, "HL display ", 11)) {
        unsigned w = 0, h = 0;
        field(msg, " width=", &w);
        field(msg, " height=", &h);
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
        /* The sender may have been busy, or an earlier request may still be cooling down.
         * Once submission succeeds, a queued rejection no longer describes the stream. */
        m.pending = false;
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
