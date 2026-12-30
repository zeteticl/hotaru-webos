#include "perf.h"
#include "controls.h"
#include "theme.h"
#include "../app.h"
#include "../config/config.h"
#include "../chiaki/lab_metrics.h"
#include "../chiaki/session.h"
#include "../log.h"
#include <SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum { SERIES = 5, SAMPLES = 60, WIDTH = 432, TRACE = 118 };
static const uint32_t colors[SERIES] = { COL_PSN_HI, COL_INFO, COL_PS_CROSS, COL_WARN, COL_PS_SQUARE };
static struct {
    lv_obj_t *box, *heading, *source, *system, *loss, *decoder, *audio, *wait;
    lv_obj_t *line[SERIES], *value[SERIES];
    lv_point_t pts[SERIES][SAMPLES];
    double hist[SERIES][SAMPLES];
    int count[SERIES];
    uint32_t tick;
    bool visible, sampled;
    unsigned long long total, idle;
} panel;

static lv_obj_t *label(int x, int y, const lv_font_t *font, uint32_t color, const char *s) {
    lv_obj_t *o = ctl_label(panel.box, font, color, s);
    lv_obj_set_pos(o, x, y);
    return o;
}

static void put(lv_obj_t *l, const char *fmt, ...) {
    char b[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (strcmp(lv_label_get_text(l), b)) lv_label_set_text(l, b);
}

static void create_panel(void) {
    static const char *const labels[SERIES] = { "Video RX", "RX frames", "Gap variation", "Wait timeouts",
                                                "NDL queue" };
    panel.box = ctl_rect(lv_layer_top(), WIDTH, 474, 18, COL_INSET, 234);
    lv_obj_set_pos(panel.box, 34, 34);
    lv_obj_clear_flag(panel.box, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_set_style_border_color(panel.box, C(COL_LINE), 0);
    lv_obj_set_style_border_width(panel.box, 1, 0);
    panel.heading = label(20, 14, FONT_CAPTION, COL_PSN_HI, "");
    label(286, 17, FONT_SMALL, COL_SUBTLE, "60 s trends");
    panel.source = label(20, 48, FONT_CAPTION, COL_TEXT, "");
    for (int i = 0; i < SERIES; i++) {
        int y = 88 + 41 * i;
        label(20, y + 3, FONT_SMALL, COL_SUBTLE, labels[i]);
        panel.value[i] = label(156, y, FONT_CAPTION, colors[i], "--");
        lv_obj_set_pos(ctl_rect(panel.box, TRACE, 1, 0, COL_LINE, LV_OPA_COVER), 294, y + 22);
        lv_obj_t *l = panel.line[i] = lv_line_create(panel.box);
        lv_obj_remove_style_all(l);
        lv_obj_set_pos(l, 294, y);
        lv_obj_set_size(l, TRACE + 2, 25);
        lv_obj_set_style_line_width(l, 2, 0);
        lv_obj_set_style_line_color(l, C(colors[i]), 0);
        lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    }
    panel.wait = label(20, 292, FONT_SMALL, COL_SUBTLE, "");
    lv_obj_set_pos(ctl_rect(panel.box, WIDTH - 40, 1, 0, COL_LINE, LV_OPA_COVER), 20, 323);
    panel.system = label(20, 335, FONT_CAPTION, COL_TEXT, "");
    panel.loss = label(20, 372, FONT_SMALL, COL_SUBTLE, "");
    panel.decoder = label(20, 402, FONT_SMALL, COL_SUBTLE, "");
    panel.audio = label(20, 432, FONT_SMALL, COL_SUBTLE, "");
}

static void trace(int i, double v, double scale, const char *fmt) {
    if (v < 0) {
        panel.count[i] = 0;
        put(panel.value[i], "--");
        lv_obj_add_flag(panel.line[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    put(panel.value[i], fmt, v);
    double *h = panel.hist[i];
    if (panel.count[i] == SAMPLES) {
        memmove(h, h + 1, (SAMPLES - 1) * sizeof(double));
        --panel.count[i];
    }
    h[panel.count[i]++] = v;
    int n = panel.count[i];
    if (n < 2) {
        lv_obj_add_flag(panel.line[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    for (int k = 0; k < n; k++)
        if (h[k] > scale) scale = h[k];
    for (int k = 0; k < n; k++) {
        panel.pts[i][k].x = (SAMPLES - n + k) * 2;
        panel.pts[i][k].y = 22 - (int)(20.0 * h[k] / scale + 0.5);
    }
    lv_obj_clear_flag(panel.line[i], LV_OBJ_FLAG_HIDDEN);
    lv_line_set_points(panel.line[i], panel.pts[i], n);
    lv_obj_invalidate(panel.line[i]);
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
            if (panel.total && total > panel.total && idle >= panel.idle && idle - panel.idle <= total - panel.total)
                *busy = 100 - (int)(100 * (idle - panel.idle) / (total - panel.total));
            panel.idle = idle;
            panel.total = total;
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

bool ui_perf_tick(bool streaming) {
    bool show = streaming && config_get()->lab.overlay;
    if (!show && panel.visible) {
        lv_obj_add_flag(panel.box, LV_OBJ_FLAG_HIDDEN);
        panel.visible = false;
        memset(panel.count, 0, sizeof(panel.count));
    }
    if (!streaming || (!show && !config_get()->lab.logging)) {
        panel.sampled = false;
        panel.total = 0;
        return false;
    }
    uint32_t now = SDL_GetTicks();
    if (panel.sampled && now - panel.tick < 1000 && show == panel.visible) return show;
    if (panel.sampled && now - panel.tick > 2000) memset(panel.count, 0, sizeof(panel.count));
    panel.sampled = true;
    panel.tick = now;
    int cpu, temp;
    system_sample(&cpu, &temp);
    if (config_get()->lab.logging) log_msg("HL decoder cpu_pct=%d zone_mc=%d overlay=%d", cpu, temp, (int)show);
    if (!show) return false;
    if (!panel.box) create_panel();
    lv_obj_clear_flag(panel.box, LV_OBJ_FLAG_HIDDEN);
    panel.visible = true;

    lab_snapshot_t s;
    lab_snapshot(&s);
    session_stats_t st;
    bool live = session_stats(&st);
    bool fresh = s.has_window && (int32_t)(now - s.reordered_at) < 4000;
    double target = (s.target_kbps ? (int)s.target_kbps : config_get()->stream.bitrate_kbps) / 1000.0;
    char res[26] = "--", proc[12] = "--", zone[16] = "--";
    if (s.width && s.height) snprintf(res, sizeof(res), "%ux%u", s.width, s.height);
    if (cpu >= 0) snprintf(proc, sizeof(proc), "%d%%", cpu);
    if (temp >= 0) snprintf(zone, sizeof(zone), "%.1f C", temp / 1000.0);
    put(panel.heading, "LAB X    /    %s", app_conn_over_psn() ? "PSN" : "LAN");
    put(panel.source, "%s    %s    Set %.1f Mbps", res,
        s.target_kbps ? (s.codec == 0   ? "H.264"
                         : s.codec == 1 ? "H.265"
                                        : "H.265 HDR")
                      : "--",
        target);
    trace(0, live ? st.mbps : -1, target > 0 ? target : 10, "%.1f Mbps");
    trace(1, live ? st.fps : -1, 60, "%.0f fps");
    trace(2, fresh ? s.jitter_us / 1000.0 : -1, 2, "%.2f ms");
    trace(3, fresh ? (double)s.timeouts : -1, 4, "%.0f");
    trace(4, s.seen && (int32_t)(now - s.last_video) < 2000 ? s.queued : -1, 5, "%.0f");
    if (fresh) put(panel.wait, "Packet wait %u ms    /    Last %.1f s window", s.budget_ms, s.window_ms / 1000.0);
    else put(panel.wait, "Waiting for a packet sample");
    put(panel.system, "System CPU %s    /    Zone 0 %s", proc, zone);
    put(panel.loss, "Video totals    Missed %u    Ref fixes %u", s.missing, s.recovered);
    put(panel.decoder, "NDL rejects %u    /    IDR requests %u", s.rejected, s.requests);
    put(panel.audio, "Audio totals    Duplicate %u    Late %u", s.dup, s.late);
    return true;
}
