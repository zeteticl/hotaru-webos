/* ui/perf.h - Stream Health overlay. */
#pragma once
#include <stdbool.h>
#include <lvgl.h>

/* Main thread only. Return true if the display must keep refreshing over the video. */
bool ui_perf_tick(bool streaming);

/* One contact after crossing the drag threshold. Start with *steps = 0.
 * Only a completed drag changes the preferred position for this app run. */
void ui_perf_drag(lv_coord_t x0, lv_coord_t y0, lv_coord_t x, lv_coord_t y, int *steps, bool finish, bool cancel);
lv_obj_t *ui_perf_panel(void); /* visible panel, or NULL */
