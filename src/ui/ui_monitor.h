/* ui/ui_monitor.h - optional Home and Settings performance readout.
 *
 * Main thread only. The panel is a passive child of Home. Measurements stay
 * in memory and are discarded whenever Home is covered or monitoring stops.
 */
#ifndef HOTARU_UI_MONITOR_H
#define HOTARU_UI_MONITOR_H

#include <stdbool.h>
#include <stdint.h>
#include <lvgl.h>

/* Update visibility and the five-second window. True while collecting. */
bool ui_monitor_tick(void);
lv_obj_t *ui_monitor_panel(void); /* visible panel or NULL */

/* No menu, splash, notice, Settings screen or active session covering Home. */
bool ui_monitor_idle_home(void);
/* Time of a filtered SDL key press or completed gesture, in SDL counter ticks. */
void ui_monitor_input(uint64_t now);

/* One main-loop pass which actually redrew Home. Total excludes the loop
 * sleep. Present is a subset of LVGL. presented_at is the SDL counter value
 * when the first SDL_RenderPresent for that redraw returned. */
void ui_monitor_redraw(double total_ms, double app_ms, double lvgl_ms, double present_ms, uint64_t presented_at);

#endif
