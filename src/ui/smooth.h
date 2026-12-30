/* ui/smooth.h - shared Smooth playback choices at Home and during a stream. */
#ifndef HOTARU_UI_SMOOTH_H
#define HOTARU_UI_SMOOTH_H

#include "../config/config.h"

static const int g_smooth_ms[] = { 0, 100, 150, 200 };
enum { SMOOTH_AUTO_INDEX = sizeof(g_smooth_ms) / sizeof(g_smooth_ms[0]), SMOOTH_COUNT = SMOOTH_AUTO_INDEX + 1 };

/* Round old numeric limits down for the selector only. Auto preserves the exact saved limit. */
static inline int ui_smooth_index(const config_t *c) {
    if (c->lab.adaptive) return SMOOTH_AUTO_INDEX;
    int best = 0;
    for (int i = 1; i < SMOOTH_AUTO_INDEX; i++)
        if (c->stream.smooth_ms >= g_smooth_ms[i]) best = i;
    return best;
}

static inline void ui_smooth_select(config_t *c, int index) {
    if (index < 0 || index >= SMOOTH_COUNT) return;
    c->lab.adaptive = index == SMOOTH_AUTO_INDEX;
    if (!c->lab.adaptive) c->stream.smooth_ms = g_smooth_ms[index];
}

#endif
