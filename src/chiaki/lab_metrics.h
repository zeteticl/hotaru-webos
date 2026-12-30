#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Workers only publish numbers. The main thread owns LVGL and sends recovery requests. */
typedef struct {
    unsigned width, height, budget_ms, jitter_us, timeouts, window_ms, reordered_at, target_kbps, codec;
    unsigned missing, recovered, dup, late, rejected, requests;
    int queued;
    bool has_window;
    unsigned last_video;
    bool seen;
} lab_snapshot_t;
void lab_reset(bool recovery);
void lab_record(const char *msg, uint32_t now);
void lab_video(bool accepted, int queued, uint32_t now);
void lab_snapshot(lab_snapshot_t *out);
void lab_idr_sent(uint32_t now);
bool lab_recovery_pending(uint32_t now);
unsigned lab_recovery_due(uint32_t now); /* 1 for rejected data, 2 for a stall */
