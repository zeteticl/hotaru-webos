/* ui/log_view.c - recoloured, timestamped lines in a scrollable console (see log_view.h). */
#include "log_view.h"

#include <SDL.h>
#include <stdio.h>
#include <string.h>

#include "../log.h"
#include "theme.h"

#define LOG_LINES    240
#define LOG_LINE_LEN 160
#define REFRESH_MS   120 /* a burst of events (probe mode) lays the label out once */
static char g_lines[LOG_LINES][LOG_LINE_LEN];
static int g_first, g_count;
static size_t g_evicted_bytes; /* prefix removed since the last label update, including newlines */
static bool g_dirty;
static lv_obj_t *g_view, *g_label;

static uint32_t tag_color(log_level_t level, const char *tag) {
    switch (level) {
        case LOG_OK: return COL_OK;
        case LOG_WARN: return COL_WARN;
        case LOG_ERR: return COL_ERR;
        case LOG_INFO: break;
    }
    if (!strcmp(tag, "NET") || !strcmp(tag, "REG")) return COL_INFO;
    return COL_ACCENT_HI;
}

static void store(const char *when, const char *tag, uint32_t tag_col, const char *msg) {
    int slot = (g_first + g_count) % LOG_LINES;
    if (g_count == LOG_LINES) {
        /* Saturate after a whole label's worth of text, even if Log stays hidden for hours. */
        if (g_evicted_bytes < sizeof(g_lines)) g_evicted_bytes += strlen(g_lines[slot]) + 1;
        g_first = (g_first + 1) % LOG_LINES;
    } else g_count++;
    snprintf(g_lines[slot], LOG_LINE_LEN, "#%06x %s#   #%06x [%s]#   %s", (unsigned)COL_DIM, when, (unsigned)tag_col,
             tag, msg);
}

/* The label owns a copy of the last text. Measure only the discarded prefix in our
 * scratch buffer before reusing it. Colour tags take no space and an entry can wrap
 * across several lines, so the number of events is not a reliable pixel offset. */
static lv_coord_t reading_position(char *previous, size_t len) {
    lv_coord_t y = lv_obj_get_scroll_y(g_view);
    if (y <= 0 || g_evicted_bytes >= len) return 0;
    if (!g_evicted_bytes) return y;
    previous[g_evicted_bytes - 1] = '\0'; /* exclude the separator before the first retained entry */
    lv_coord_t spacing = lv_obj_get_style_text_line_space(g_label, LV_PART_MAIN);
    lv_point_t size;
    lv_txt_get_size(&size, previous, lv_obj_get_style_text_font(g_label, LV_PART_MAIN),
                    lv_obj_get_style_text_letter_space(g_label, LV_PART_MAIN), spacing,
                    lv_obj_get_content_width(g_label), LV_TEXT_FLAG_RECOLOR);
    return LV_MAX(0, y - size.y - spacing);
}

void log_view_refresh(void) {
    if (!g_dirty) return;
    g_dirty = false;
    static char buf[LOG_LINES * LOG_LINE_LEN]; /* each entry's terminator becomes a separator or the final NUL */
    static size_t n;
    bool follow = !n || lv_obj_get_scroll_bottom(g_view) <= 1;
    bool shift = !follow && g_evicted_bytes;
    lv_coord_t y = shift ? reading_position(buf, n) : 0;
    g_evicted_bytes = 0;
    n = 0;
    for (int i = 0; i < g_count; i++) {
        const char *line = g_lines[(g_first + i) % LOG_LINES];
        size_t len = strlen(line);
        if (i) buf[n++] = '\n';
        memcpy(buf + n, line, len);
        n += len;
    }
    buf[n] = '\0';
    lv_label_set_text(g_label, buf);
    lv_obj_update_layout(g_view);
    if (follow) lv_obj_scroll_to_y(g_view, LV_COORD_MAX, LV_ANIM_OFF);
    else if (shift) lv_obj_scroll_to_y(g_view, y, LV_ANIM_OFF);
}

static void refresh(lv_timer_t *t) {
    (void)t;
    if (g_dirty && lv_obj_is_visible(g_view)) log_view_refresh();
}

static void sink(log_level_t level, const char *tag, const char *msg) {
    unsigned s = SDL_GetTicks() / 1000;
    char when[16];
    snprintf(when, sizeof(when), "%02u:%02u", s / 60, s % 60);
    store(when, tag, tag_color(level, tag), msg);
    g_dirty = true;
}

lv_obj_t *log_view_create(lv_obj_t *parent) {
    g_view = lv_obj_create(parent);
    lv_obj_add_style(g_view, &st_console, 0);
    lv_obj_set_width(g_view, LV_PCT(100));
    lv_obj_set_flex_grow(g_view, 1);
    lv_obj_set_scroll_dir(g_view, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_view, LV_SCROLLBAR_MODE_AUTO);
    g_label = lv_label_create(g_view);
    lv_obj_set_width(g_label, LV_PCT(100));
    lv_label_set_recolor(g_label, true);
    lv_label_set_text(g_label, "");
    lv_timer_create(refresh, REFRESH_MS, NULL);
    log_set_sink(sink);
    return g_view;
}
