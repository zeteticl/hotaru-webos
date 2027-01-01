/* Shared by config and input without pulling the UI or the session into either. */
#ifndef HOTARU_PAD_SETTINGS_H
#define HOTARU_PAD_SETTINGS_H

#include <stdbool.h>

/* Stored in input.touch_mode. Keep the numeric values stable. */
typedef enum {
    PAD_TOUCH_PRESS = 0,
    PAD_TOUCH_SMART = 1,
    PAD_TOUCH_NATIVE = 2,
    PAD_TOUCH_CLICK_ONLY = 3
} pad_touch_mode_t;

typedef struct {
    bool rumble;
    bool touchpad;    /* controls finger contact only. Physical clicks always pass through. */
    bool touch_debug; /* local overlay only */
    pad_touch_mode_t touch_mode;
} input_settings_t;

#endif
