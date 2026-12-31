/* chiaki/lab_metrics.h - thread-safe Stream Health samples and recovery state. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Workers only publish numbers. The main thread owns LVGL and sends recovery requests.
 * The profile is the requested bitrate in kbps. target_bitrate is the unscaled console
 * report, only meaningful with has_target. loss_delta compares two capped estimates
 * over the same reporting windows (legacy minus corrected), not measured network loss. */
typedef struct {
    unsigned width, height, requested_width, requested_height;
    unsigned budget_ms, jitter_us, timeouts, window_ms, reordered_at, target_kbps, codec;
    unsigned missing, recovered, dup, late, rejected, requests;
    int queued, delay_ms;
    int64_t udp_delta, loss_delta;
    unsigned restarts, target_bitrate, cc_windows;
    uint32_t target_at, cc_at;
    bool has_window, has_frames, has_audio, has_target, has_cc, has_playback, core;
    /* Last completed ~10 s NDL submission window, not display completion. */
    int submit_gap_ms;
    unsigned long_gaps, audio_skips;
    uint32_t submit_at;
    bool has_submit;
    unsigned last_video;
    bool seen;
} lab_snapshot_t;

void lab_reset(bool recovery);
void lab_record(const char *msg, uint32_t now);
void lab_video(bool accepted, int queued, uint32_t now);
void lab_snapshot(lab_snapshot_t *out);

/* Publish the active engine and actual delay each second, then the socket drop delta
 * every ten seconds. Negative delay or drop counts mean no sample is available. */
void lab_playback(bool core, int delay_ms, unsigned restarts);
void lab_udp(int64_t delta);
void lab_submit_window(int max_gap_ms, unsigned long_gaps, unsigned audio_skips, uint32_t now);
void lab_idr_sent(uint32_t now);
bool lab_recovery_pending(uint32_t now);
unsigned lab_recovery_due(uint32_t now); /* 1 for rejected data, 2 for a stall */
