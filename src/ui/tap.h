/* ui/tap.h - SDL touch and mouse gestures use the same focus and actions as the keypad, with no pointer indev. */
#ifndef HOTARU_TAP_H
#define HOTARU_TAP_H

#include <SDL.h>
#include <stdbool.h>
#include <lvgl.h>

/* Main thread only. Taps are committed on release. The inactive area of an
 * overflowing container is allowed, but clipped or hidden children never win. */
static inline bool ui_tap_hit(lv_obj_t *o, lv_coord_t x, lv_coord_t y) {
    if (!o) return false;
    for (lv_obj_t *p = o; p; p = lv_obj_get_parent(p)) {
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_HIDDEN) || lv_obj_get_style_opa(p, 0) == LV_OPA_TRANSP) return false;
        if (p != o && lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) continue;
        lv_area_t a;
        lv_obj_get_coords(p, &a);
        if (x < a.x1 || x > a.x2 || y < a.y1 || y > a.y2) return false;
    }
    return true;
}

bool ui_tap_event(const SDL_Event *event); /* accepted tap or completed drag */
bool ui_tap_active(void);
void ui_tap_cancel(void); /* invalidate a press when its controls have been replaced */
#endif
