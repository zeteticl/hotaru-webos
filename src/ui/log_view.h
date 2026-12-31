/* ui/log_view.h - scrollable on-screen console fed by log_event(). */
#ifndef HOTARU_LOG_VIEW_H
#define HOTARU_LOG_VIEW_H

#include <lvgl.h>

/* creates the console in parent and registers it as the log sink */
lv_obj_t *log_view_create(lv_obj_t *parent);
/* Flush queued lines on opening the Log panel, before positioning the scroll view. */
void log_view_refresh(void);
/* Switch the current viewer between larger and compact text without losing the reader's place. */
void log_view_set_compact(bool compact);
int log_view_line_height(void);

#endif
