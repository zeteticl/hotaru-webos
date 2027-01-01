/* ui/perf.c - Stream Health, drawn on the LVGL layer above the game. */
#include "perf.h"
#include "controls.h"
#include "stream_menu.h"
#include "tap.h"
#include "touch_debug.h"
#include "theme.h"
#include "ui.h"
#include "../app.h"
#include "../config/config.h"
#include "../chiaki/lab_metrics.h"
#include "../chiaki/session.h"
#include "../log.h"
#include "../input/input.h"
#include <SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define PANEL_MARGIN    34
#define COMPACT_W       352
#define COMPACT_H       135
#define COMPACT_PAD_Y   101
#define FULL_W          500
#define FULL_H          658
#define FULL_PAD_Y      625
#define INSET           SP_L
#define TRANSLUCENT_OPA 190
#define TRACE_X         (FULL_W - INSET - TRACE_W - 2)
#define TRACE_W         ((SAMPLES - 1) * 2)
#define TRACE_TOP       116
#define TRACE_STEP      34
#define TRACE_BASE      22
#define VALUE_X         172
#define TARGET_Y        84
#define DETAIL_TOP      359
#define DETAIL_STEP     29
#define TOTAL_TOP       535
#define TOTAL_STEP      27
#define POLL_MS         1000
#define TARGET_FRESH_MS 15000
#define WINDOW_FRESH_MS 4000

enum { SERIES = 5, SAMPLES = 60 };
enum { SYSTEM, PLAYBACK, UDP, FEEDBACK, VIDEO, DECODER, AUDIO, ROWS };
static const uint32_t g_colors[SERIES] = { COL_PSN_HI, COL_INFO, COL_PS_CROSS, COL_WARN, COL_PS_SQUARE };
/* The panel can be rebuilt when the layout changes. Keep the user's choice
 * separate from its temporarily clamped position above the stream menu. */
static lv_point_t g_preferred = { PANEL_MARGIN, PANEL_MARGIN };
static struct {
    lv_obj_t *box, *pad, *heading, *source, *target, *wait, *estimate, *gap, *long_gaps;
    lv_obj_t *line[SERIES], *value[SERIES], *left[ROWS], *right[ROWS];
    lv_point_t pts[SERIES][SAMPLES];
    double hist[SERIES][SAMPLES];
    int count[SERIES];
    bool visible, compact, transparent, menu, dragging;
    lv_point_t pos, start;
} g_panel;
static struct {
    uint32_t tick;
    bool sampled;
    int cpu, temp;
    unsigned long long total, idle;
} g_sample;

static lv_obj_t *label(int x, int y, const lv_font_t *font, uint32_t color, const char *s) {
    lv_obj_t *o = ctl_label(g_panel.box, font, color, s);
    lv_obj_align(o, x < 0 ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_LEFT, x, y);
    return o;
}

static void divider(int width, int y) {
    lv_obj_set_pos(ctl_rect(g_panel.box, width - 2 * INSET, 1, 0, COL_LINE, LV_OPA_COVER), INSET, y);
}

static void put(lv_obj_t *l, const char *fmt, ...) {
    char b[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (strcmp(lv_label_get_text(l), b)) lv_label_set_text(l, b);
}

static void place_panel(int x, int y) {
    int width = g_panel.compact ? COMPACT_W : FULL_W;
    int height = g_panel.compact ? COMPACT_H : FULL_H;
    int bottom = lv_disp_get_ver_res(NULL) - (g_panel.menu ? STREAM_MENU_HEIGHT : 0);
    x = LV_CLAMP(0, x, LV_MAX(0, lv_disp_get_hor_res(NULL) - width));
    y = LV_CLAMP(0, y, LV_MAX(0, bottom - height));
    if (g_panel.pos.x == x && g_panel.pos.y == y) return;
    g_panel.pos = (lv_point_t){ x, y };
    /* LVGL invalidates the old and new areas for the next display refresh.
     * Avoid a full display flush (or a fresh metrics sample) per motion. */
    lv_obj_set_pos(g_panel.box, x, y);
}

lv_obj_t *ui_perf_panel(void) { return g_panel.visible ? g_panel.box : NULL; }

void ui_perf_drag(lv_coord_t x0, lv_coord_t y0, lv_coord_t x, lv_coord_t y, int *steps, bool finish, bool cancel) {
    if (!steps || *steps < 0) return;
    if (cancel || !g_panel.visible || !config_get()->lab.overlay || app_conn_state() != CONN_STREAMING ||
        g_panel.menu != ui_overlay_open()) {
        if (g_panel.dragging) place_panel(g_preferred.x, g_preferred.y);
        g_panel.dragging = false;
        *steps = -1;
        return;
    }
    if (*steps == 0) {
        lv_obj_update_layout(g_panel.box);
        lv_area_t area;
        lv_obj_get_coords(g_panel.box, &area);
        lv_point_t down = { x0, y0 };
        if (!ui_tap_hit(g_panel.box, x0, y0) || !_lv_area_is_point_on(&area, &down, R_MD)) {
            *steps = -1; /* never capture a drag that started outside */
            return;
        }
        g_panel.start = g_panel.pos;
        g_panel.dragging = true;
        *steps = 1;
    }
    if (!g_panel.dragging) {
        *steps = -1; /* layout, menu or visibility changed during this contact */
        return;
    }
    place_panel(g_panel.start.x + x - x0, g_panel.start.y + y - y0);
    if (finish) {
        g_preferred = g_panel.pos;
        g_panel.dragging = false;
        *steps = -1;
    }
}

static void create_panel(bool compact, bool transparent) {
    /* Only one layout exists at a time. Compact mode allocates no graph objects. */
    if (g_panel.box) lv_obj_del(g_panel.box);
    memset(&g_panel, 0, sizeof(g_panel));
    g_panel.compact = compact;
    g_panel.transparent = transparent;
    int width = compact ? COMPACT_W : FULL_W;
    g_panel.box = ctl_rect(lv_layer_top(), width, compact ? COMPACT_H : FULL_H, R_MD, COL_INSET,
                           transparent ? TRANSLUCENT_OPA : LV_OPA_COVER);
    lv_obj_clear_flag(g_panel.box, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_set_style_border_color(g_panel.box, C(COL_LINE), 0);
    lv_obj_set_style_border_width(g_panel.box, 1, 0);
    g_panel.pad = label(INSET, compact ? COMPACT_PAD_Y : FULL_PAD_Y, FONT_SMALL, COL_SUBTLE, "");
    g_panel.heading = label(INSET, 12, FONT_CAPTION, COL_PSN_HI, "");
    if (compact) {
        g_panel.value[1] = label(-INSET, 12, FONT_CAPTION, COL_INFO, "--");
        divider(width, 43);
        label(INSET, 49, FONT_SMALL, COL_SUBTLE, "Video RX");
        label(-INSET, 49, FONT_SMALL, COL_SUBTLE, "Console target");
        g_panel.value[0] = label(INSET, 70, FONT_CAPTION, COL_TEXT, "--");
        g_panel.target = label(-INSET, 70, FONT_CAPTION, COL_TEXT, "--");
        return;
    }
    label(-INSET, 14, FONT_SMALL, COL_SUBTLE, "Stream Health");
    g_panel.source = label(INSET, 44, FONT_SMALL, COL_TEXT, "");
    divider(width, 74);
    label(INSET, TARGET_Y + 3, FONT_SMALL, COL_TEXT, "Console target");
    g_panel.target = label(VALUE_X, TARGET_Y, FONT_CAPTION, COL_TEXT, "--");
    label(-INSET, TARGET_Y + 3, FONT_SMALL, COL_SUBTLE, "60 s trends");
    static const char *const labels[SERIES] = { "Video RX", "RX frames", "Gap variation", "Wait timeouts",
                                                "NDL queue" };
    for (int i = 0; i < SERIES; i++) {
        int y = TRACE_TOP + TRACE_STEP * i;
        label(INSET, y + 3, FONT_SMALL, COL_SUBTLE, labels[i]);
        g_panel.value[i] = label(VALUE_X, y, FONT_CAPTION, g_colors[i], "--");
        lv_obj_set_pos(ctl_rect(g_panel.box, TRACE_W, 1, 0, COL_LINE, LV_OPA_COVER), TRACE_X, y + TRACE_BASE);
        lv_obj_t *l = g_panel.line[i] = lv_line_create(g_panel.box);
        lv_obj_remove_style_all(l);
        lv_obj_set_pos(l, TRACE_X, y);
        lv_obj_set_size(l, TRACE_W + 2, TRACE_BASE + 3);
        lv_obj_set_style_line_width(l, 2, 0);
        lv_obj_set_style_line_color(l, C(g_colors[i]), 0);
        lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    }
    g_panel.wait = label(INSET, 287, FONT_SMALL, COL_SUBTLE, "");
    g_panel.gap = label(INSET, 315, FONT_SMALL, COL_TEXT, "");
    g_panel.long_gaps = label(-INSET, 315, FONT_SMALL, COL_TEXT, "");
    divider(width, 346);
    for (int i = 0; i < ROWS; i++) {
        int y = i < VIDEO ? DETAIL_TOP + i * DETAIL_STEP : TOTAL_TOP + (i - VIDEO) * TOTAL_STEP;
        g_panel.left[i] = label(INSET, y, FONT_SMALL, COL_TEXT, "");
        g_panel.right[i] = label(-INSET, y, FONT_SMALL, COL_TEXT, "");
    }
    g_panel.estimate = label(INSET, 472, FONT_SMALL, COL_SUBTLE, "");
    divider(width, 500);
    label(INSET, 509, FONT_SMALL, COL_PSN_HI, "Session totals");
    label(-INSET, 509, FONT_SMALL, COL_SUBTLE, "-- = unavailable");
}

static void trace(int i, double v, double scale, const char *fmt) {
    if (v < 0) {
        g_panel.count[i] = 0;
        put(g_panel.value[i], "--");
        lv_obj_add_flag(g_panel.line[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    put(g_panel.value[i], fmt, v);
    double *h = g_panel.hist[i];
    if (g_panel.count[i] == SAMPLES) {
        memmove(h, h + 1, (SAMPLES - 1) * sizeof(double));
        --g_panel.count[i];
    }
    h[g_panel.count[i]++] = v;
    int n = g_panel.count[i];
    if (n < 2) {
        lv_obj_add_flag(g_panel.line[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    for (int k = 0; k < n; k++)
        if (h[k] > scale) scale = h[k];
    for (int k = 0; k < n; k++) {
        g_panel.pts[i][k].x = (SAMPLES - n + k) * 2;
        g_panel.pts[i][k].y = TRACE_BASE - (int)(20.0 * h[k] / scale + 0.5);
    }
    lv_obj_clear_flag(g_panel.line[i], LV_OBJ_FLAG_HIDDEN);
    lv_line_set_points(g_panel.line[i], g_panel.pts[i], n);
    lv_obj_invalidate(g_panel.line[i]);
}

/* Linux scheduler totals, not application usage. Zone 0 is device-specific. */
static void system_sample(int *busy, int *zone) {
    *busy = *zone = -1;
#if defined(__linux__) && !defined(HOTARU_HOST_TESTS)
    unsigned long long a, b, c, d, e, f, g, h;
    FILE *fp = fopen("/proc/stat", "r");
    if (fp) {
        if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &a, &b, &c, &d, &e, &f, &g, &h) == 8) {
            unsigned long long total = a + b + c + d + e + f + g + h, idle = d + e;
            if (g_sample.total && total > g_sample.total && idle >= g_sample.idle &&
                idle - g_sample.idle <= total - g_sample.total)
                *busy = 100 - (int)(100 * (idle - g_sample.idle) / (total - g_sample.total));
            g_sample.idle = idle;
            g_sample.total = total;
        }
        fclose(fp);
    }
    fp = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (fp) {
        int temp;
        if (fscanf(fp, "%d", &temp) == 1 && temp >= 1000 && temp <= 160000) *zone = temp;
        fclose(fp);
    }
#endif
}

static void totals(lv_obj_t *label_obj, const char *name, bool valid, unsigned value) {
    if (valid) put(label_obj, "%s  %u", name, value);
    else put(label_obj, "%s  --", name);
}

static void details(const lab_snapshot_t *s, uint32_t now) {
    if (g_sample.cpu >= 0) put(g_panel.left[SYSTEM], "System CPU  %d%%", g_sample.cpu);
    else put(g_panel.left[SYSTEM], "System CPU  --");
    if (g_sample.temp >= 0) put(g_panel.right[SYSTEM], "Zone 0  %.1f C", g_sample.temp / 1000.0);
    else put(g_panel.right[SYSTEM], "Zone 0  --");
    bool delay = s->has_playback && s->delay_ms >= 0;
    if (delay) put(g_panel.left[PLAYBACK], "Smoothing delay  %d ms", s->delay_ms);
    else put(g_panel.left[PLAYBACK], "Smoothing delay  --");
    totals(g_panel.right[PLAYBACK], "Pacing resets", s->has_playback, s->restarts);
    /* A missing interval means fewer than two usable timestamps. Never show it as zero gaps. */
    bool recent = s->has_submit && (int32_t)(now - s->submit_at) < 15000;
    if (recent && s->submit_gap_ms >= 0) {
        put(g_panel.gap, "NDL max gap  %d ms", s->submit_gap_ms);
        put(g_panel.long_gaps, "Gaps 50+ ms  %u", s->long_gaps);
    } else {
        put(g_panel.gap, "NDL max gap  --");
        put(g_panel.long_gaps, "Gaps 50+ ms  --");
    }
    if (!s->core) {
        put(g_panel.left[UDP], "UDP socket drops (10 s)");
        if (s->udp_delta >= 0) put(g_panel.right[UDP], "%lld", (long long)s->udp_delta);
        else put(g_panel.right[UDP], "--");
        put(g_panel.left[FEEDBACK], "Capped loss estimate");
        if (s->has_cc && (int32_t)(now - s->cc_at) < WINDOW_FRESH_MS) {
            if (s->loss_delta == 1 || s->loss_delta == -1)
                put(g_panel.right[FEEDBACK], "%+lld packet", (long long)s->loss_delta);
            else if (s->loss_delta) put(g_panel.right[FEEDBACK], "%+lld packets", (long long)s->loss_delta);
            else put(g_panel.right[FEEDBACK], "0 packets");
            if (s->cc_windows == 1) put(g_panel.estimate, "Legacy minus corrected for one report");
            else if (s->cc_windows) put(g_panel.estimate, "Legacy minus corrected over %u reports", s->cc_windows);
            else put(g_panel.estimate, "Legacy minus corrected for the same sample");
        } else {
            put(g_panel.right[FEEDBACK], "--");
            put(g_panel.estimate, "Waiting for paired loss reports");
        }
    } else {
        /* The Core module has no socket or paired loss report API. Use the space
         * for the actual local pipeline instead of rows of unavailable counts. */
        put(g_panel.left[UDP], "Audio packets skipped");
        if (recent) put(g_panel.right[UDP], "%u", s->audio_skips);
        else put(g_panel.right[UDP], "--");
        put(g_panel.left[FEEDBACK], "Last submit attempt");
        if (s->seen && (int32_t)(now - s->last_video) >= 0)
            put(g_panel.right[FEEDBACK], "%u ms ago", (unsigned)(now - s->last_video));
        else put(g_panel.right[FEEDBACK], "--");
        put(g_panel.estimate, "Submission does not confirm display");
    }
    bool frames = s->has_frames;
    bool audio = !s->core && s->has_audio;
    totals(g_panel.left[VIDEO], "Missed frames", frames, s->missing);
    totals(g_panel.right[VIDEO], "Recovered", frames, s->recovered);
    totals(g_panel.left[DECODER], "NDL rejects", s->seen, s->rejected);
    totals(g_panel.right[DECODER], "IDR requests", s->has_playback && !s->core, s->requests);
    totals(g_panel.left[AUDIO], "Audio duplicates", audio, s->dup);
    totals(g_panel.right[AUDIO], "Late audio", audio, s->late);
}

/* While waiting for a preferred pad, an existing controller can still be active. */
static void update_pad(void) {
    pad_capture_t state = input_pad_capture();
    bool active = input_pad_state() == PAD_ONLINE;
    const char *text;
    switch (state) {
        case CAPTURE_READY: text = "Controller ready"; break;
        case CAPTURE_WAIT_KEYS: text = active ? "Release new pad buttons" : "Release all pad buttons"; break;
        case CAPTURE_WAIT_AXES: text = active ? "Centre new pad sticks" : "Centre both pad sticks"; break;
        case CAPTURE_FAILED: text = active ? "New pad unavailable" : "Pad unavailable. Reconnect."; break;
        default: text = "No controller detected"; break;
    }
    if (strcmp(lv_label_get_text(g_panel.pad), text)) {
        put(g_panel.pad, "%s", text);
        uint32_t color = state == CAPTURE_READY ? COL_PSN_HI : state == CAPTURE_NONE ? COL_SUBTLE : COL_WARN;
        lv_obj_set_style_text_color(g_panel.pad, C(color), 0);
    }
}

static void update(uint32_t now) {
    lab_snapshot_t s;
    lab_snapshot(&s);
    session_stats_t st;
    bool live = session_stats(&st);
    const char *engine = !s.has_playback ? "--" : s.core ? "Core #54" : "Lab X";
    put(g_panel.heading, "%s" BULLET "%s", engine, app_conn_over_psn() ? "PSN" : "LAN");

    /* The protocol has no unit tag. Estimate Mbps from the reported value as bits/s.
     * Neither the requested profile nor the RX measurement is a substitute for it. */
    if (s.has_target && (int32_t)(now - s.target_at) < TARGET_FRESH_MS)
        put(g_panel.target, "~%.2f Mbps", s.target_bitrate / 1e6);
    else put(g_panel.target, "--");
    if (g_panel.compact) {
        if (live) {
            put(g_panel.value[0], "%.2f Mbps", st.mbps);
            put(g_panel.value[1], "%.0f fps", st.fps);
        } else {
            put(g_panel.value[0], "--");
            put(g_panel.value[1], "-- fps");
        }
        return;
    }

    char res[32] = "--", requested[32] = "--";
    if (s.width && s.height) snprintf(res, sizeof(res), "%ux%u", s.width, s.height);
    else if (s.requested_width && s.requested_height)
        snprintf(res, sizeof(res), "Set %ux%u", s.requested_width, s.requested_height);
    if (s.target_kbps) snprintf(requested, sizeof(requested), "%.2f Mbps", s.target_kbps / 1000.0);
    static const char *const codecs[] = { "H.264", "H.265", "H.265 HDR" };
    const char *codec = s.codec < 3 ? codecs[s.codec] : "--";
    put(g_panel.source, "%s" BULLET "%s" BULLET "Set %s", res, codec, requested);
    bool fresh = !s.core && s.has_window && (int32_t)(now - s.reordered_at) < WINDOW_FRESH_MS;
    trace(0, live ? st.mbps : -1, s.target_kbps ? s.target_kbps / 1000.0 : 10, "%.2f Mbps");
    trace(1, live ? st.fps : -1, 60, "%.0f fps");
    trace(2, fresh ? s.jitter_us / 1000.0 : -1, 2, "%.2f ms");
    trace(3, fresh ? (double)s.timeouts : -1, 4, "%.0f");
    trace(4, s.seen && (int32_t)(now - s.last_video) < 2000 ? s.queued : -1, 5, "%.0f");
    if (fresh)
        put(g_panel.wait, "Wait %u ms" BULLET "%.1f s" BULLET "NDL gaps (10 s)", s.budget_ms, s.window_ms / 1000.0);
    else
        put(g_panel.wait,
            s.core ? "TV submission gaps and skips (10 s)" : "Waiting for timing" BULLET "NDL gaps (10 s)");
    details(&s, now);
}

bool ui_perf_tick(bool streaming) {
    const lab_settings_t *lab = &config_get()->lab;
    bool show = streaming && lab->overlay;
    bool debug = ui_touch_debug_tick(streaming, show && g_panel.pos.x > lv_disp_get_hor_res(NULL) / 2);
    if (!show && g_panel.visible) {
        lv_obj_add_flag(g_panel.box, LV_OBJ_FLAG_HIDDEN);
        g_panel.visible = false;
        g_panel.dragging = false;
        memset(g_panel.count, 0, sizeof(g_panel.count));
    }
    if (!streaming || (!show && !lab->logging)) {
        g_sample.sampled = false;
        g_sample.total = 0;
        return debug;
    }

    /* Sample at most once per second, including during layout and opacity changes.
     * With only the compact overlay active there is no need to read kernel files. */
    uint32_t now = SDL_GetTicks();
    bool poll = !g_sample.sampled || now - g_sample.tick >= POLL_MS;
    if (poll) {
        if (g_sample.sampled && now - g_sample.tick > 2 * POLL_MS) memset(g_panel.count, 0, sizeof(g_panel.count));
        g_sample.tick = now;
        g_sample.sampled = true;
        if (lab->logging || !lab->compact) system_sample(&g_sample.cpu, &g_sample.temp);
        else {
            g_sample.total = 0;
            g_sample.cpu = g_sample.temp = -1;
        }
        if (lab->logging)
            log_msg("HL decoder cpu_pct=%d zone_mc=%d overlay=%d", g_sample.cpu, g_sample.temp, (int)show);
    }
    if (!show) return debug;
    if (!g_panel.box || g_panel.compact != lab->compact) create_panel(lab->compact, lab->transparent);
    bool menu = ui_overlay_open();
    if (!g_panel.visible || g_panel.menu != menu) {
        g_panel.menu = menu;
        g_panel.dragging = false;
        place_panel(g_preferred.x, g_preferred.y);
    }
    if (g_panel.transparent != lab->transparent) {
        g_panel.transparent = lab->transparent;
        lv_obj_set_style_bg_opa(g_panel.box, lab->transparent ? TRANSLUCENT_OPA : LV_OPA_COVER, 0);
    }
    update_pad();
    if (!poll && g_panel.visible) return true;
    lv_obj_clear_flag(g_panel.box, LV_OBJ_FLAG_HIDDEN);
    g_panel.visible = true;
    update(now);
    return true;
}
