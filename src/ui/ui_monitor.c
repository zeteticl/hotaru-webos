/* ui/ui_monitor.c - five-second Home performance samples, independent of streaming and probe logging. */
#include "ui_monitor.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if (defined(__linux__) || defined(__APPLE__)) && !defined(HOTARU_HOST_TESTS)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "../app.h"
#include "../benchmark.h"
#include "../config/config.h"
#include "benchmark_ui.h"
#include "controls.h"
#include "dialog.h"
#include "home.h"
#include "home_internal.h"
#include "register.h"
#include "splash.h"
#include "ui.h"

/* Between the Home tabs and the controller, avatar and clock. */
#define PANEL_X      520
#define PANEL_Y      40
#define PANEL_W      970
#define PANEL_H      100
#define ROW_STEP     28
#define WINDOW_MS    5000
#define INPUT_MAX_MS 1000
#define SLOW_MS      33
#define P95_MIN      20
#define SAMPLE_CAP   1024 /* at most one sample per main loop, which sleeps 5 ms */
#define COLS         4
#define ROWS         3

typedef struct {
    double app_ms;
    uint64_t total, idle;
} cpu_t;

typedef struct {
    unsigned draws, slow, inputs;
    double ui, lvgl, present, app, input;
} window_t;

static struct {
    lv_obj_t *panel, *cell[ROWS][COLS];
    bool visible;
    uint32_t since;
    uint64_t input_at;
    cpu_t cpu;
    window_t window;
    float samples[SAMPLE_CAP];
} g_monitor;

static cpu_t cpu_read(void) {
    cpu_t cpu = { .app_ms = -1 };
#if (defined(__linux__) || defined(__APPLE__)) && !defined(HOTARU_HOST_TESTS)
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0)
        cpu.app_ms = (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0 +
                     (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
#endif
#if defined(__linux__) && !defined(HOTARU_HOST_TESTS)
    FILE *fp = fopen("/proc/stat", "r");
    if (fp) {
        unsigned long long user, nice, system, idle, wait, irq, soft, steal;
        if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &user, &nice, &system, &idle, &wait, &irq, &soft,
                   &steal) == 8) {
            cpu.idle = idle + wait;
            cpu.total = user + nice + system + cpu.idle + irq + soft + steal;
        }
        fclose(fp);
    }
#endif
    return cpu;
}

static void device_read(double *rss, double *zone) {
    *rss = *zone = -1;
#if defined(__linux__) && !defined(HOTARU_HOST_TESTS)
    FILE *fp = fopen("/proc/self/statm", "r");
    if (fp) {
        long pages, bytes = sysconf(_SC_PAGESIZE);
        if (bytes > 0 && fscanf(fp, "%*s %ld", &pages) == 1 && pages >= 0)
            *rss = (double)pages * bytes / (1024.0 * 1024.0);
        fclose(fp);
    }
    /* The thermal zone is device-specific. Do not assume it measures the CPU. */
    fp = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (fp) {
        int temp;
        if (fscanf(fp, "%d", &temp) == 1 && temp >= 1000 && temp <= 160000) *zone = temp / 1000.0;
        fclose(fp);
    }
#endif
}

static const lv_coord_t g_columns[COLS + 1] = { SP_L, 294, 514, 702, PANEL_W - SP_S };

static void build(void) {
    lv_obj_t *panel = ctl_rect(home_root(), PANEL_W, PANEL_H, R_MD, COL_SHEET, LV_OPA_80);
    lv_obj_set_pos(panel, PANEL_X, PANEL_Y);
    /* Above the backdrop, under Home's controls, notices and connection sheet. */
    lv_obj_move_to_index(panel, (int32_t)lv_obj_get_index(home_row(HOME_CONSOLES)));
    for (int row = 0; row < ROWS; row++) {
        for (int col = 0; col < COLS; col++) {
            uint32_t color = row == 0 ? COL_SUBTLE : row == 1 ? COL_TEXT : COL_INFO;
            lv_obj_t *label = ctl_label(panel, FONT_CAPTION, color, "");
            lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_CLICK_FOCUSABLE);
            lv_obj_set_pos(label, g_columns[col], SP_M + ROW_STEP * row);
            g_monitor.cell[row][col] = label;
        }
    }
    g_monitor.panel = panel;
}

static void put(int row, int col, const char *text) {
    lv_obj_t *label = g_monitor.cell[row][col];
    if (!strcmp(lv_label_get_text(label), text)) return;
    lv_coord_t width = g_columns[col + 1] - g_columns[col] - SP_S;
    bool small = lv_txt_get_width(text, (uint32_t)strlen(text), FONT_CAPTION, 0, LV_TEXT_FLAG_NONE) > width;
    lv_obj_set_style_text_font(label, small ? FONT_SMALL : FONT_CAPTION, 0);
    lv_label_set_text(label, text);
}

static void metric(int row, int col, const char *name, double value, int precision, const char *unit) {
    char text[80];
    if (value < 0) snprintf(text, sizeof(text), "%s --", name);
    else if (value > 9999) snprintf(text, sizeof(text), "%s >9999%s", name, unit);
    else snprintf(text, sizeof(text), "%s %.*f%s", name, precision, value, unit);
    put(row, col, text);
}

static int compare_ms(const void *a, const void *b) {
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static void refresh(uint32_t elapsed) {
    cpu_t prev = g_monitor.cpu, cpu = cpu_read();
    g_monitor.cpu = cpu;
    double app = -1, busy = -1, rss, zone;
    if (elapsed && prev.app_ms >= 0 && cpu.app_ms >= prev.app_ms) app = 100.0 * (cpu.app_ms - prev.app_ms) / elapsed;
    if (elapsed && prev.total && cpu.total > prev.total && cpu.idle >= prev.idle &&
        cpu.idle - prev.idle <= cpu.total - prev.total)
        busy = 100.0 - 100.0 * (cpu.idle - prev.idle) / (cpu.total - prev.total);
    device_read(&rss, &zone);
    metric(0, 0, "App CPU", app, 0, "% of 1 core");
    metric(0, 1, "System CPU", busy, 0, "%");
    metric(0, 2, "RSS", rss, 0, " MiB");
    metric(0, 3, "Zone 0", zone, 1, " C");

    window_t w = g_monitor.window;
    unsigned n = w.draws;
    double p95 = -1;
    if (n >= P95_MIN && n <= SAMPLE_CAP) {
        qsort(g_monitor.samples, n, sizeof(g_monitor.samples[0]), compare_ms);
        p95 = g_monitor.samples[(95 * n + 99) / 100 - 1];
    }
    metric(1, 0, "UI avg", n ? w.ui / n : -1, 1, " ms");
    metric(1, 1, "UI p95", p95, 1, " ms");
    metric(1, 2, "Slow >33 ms", n ? (double)w.slow : -1, 0, "");
    metric(1, 3, "SDL to next draw", w.inputs ? w.input / w.inputs : -1, 1, " ms");
    metric(2, 0, "LVGL incl. present", n ? w.lvgl / n : -1, 1, " ms");
    metric(2, 1, "SDL present", n ? w.present / n : -1, 1, " ms");
    metric(2, 2, "App tick", n ? w.app / n : -1, 1, " ms");
    char status[48];
    if (!elapsed) snprintf(status, sizeof(status), "Sampling for 5 s");
    else if (!n) snprintf(status, sizeof(status), "Idle for %.0f s", elapsed / 1000.0);
    else snprintf(status, sizeof(status), "%u redraw%s in %.0f s", n, n == 1 ? "" : "s", elapsed / 1000.0);
    put(2, 3, status);
    g_monitor.window = (window_t){ 0 };
}

static bool uncovered(void) {
    return app_conn_state() == CONN_IDLE && home_root() && !lv_obj_has_flag(home_root(), LV_OBJ_FLAG_HIDDEN) &&
           !splash_active() && !ui_overlay_open() && !ui_register_active() && !ui_dialog_active() &&
           !ui_bench_visible() && !app_bench_running() && !home_connecting() && !home_menu_open() &&
           !home_settings_menu_open() && !home_notice_text()[0];
}

static bool allowed(void) { return config_get()->lab.ui_monitor && uncovered(); }

bool ui_monitor_idle_home(void) { return uncovered() && home_section() == HOME_CONSOLES; }

bool ui_monitor_tick(void) {
    if (!allowed()) {
        if (g_monitor.visible) {
            lv_obj_add_flag(g_monitor.panel, LV_OBJ_FLAG_HIDDEN);
            g_monitor.visible = false;
            g_monitor.input_at = 0;
            g_monitor.window = (window_t){ 0 };
        }
        return false;
    }
    uint32_t now = SDL_GetTicks();
    if (!g_monitor.visible) {
        if (!g_monitor.panel) build();
        g_monitor.since = now;
        refresh(0);
        lv_obj_clear_flag(g_monitor.panel, LV_OBJ_FLAG_HIDDEN);
        g_monitor.visible = true;
    } else if (now - g_monitor.since >= WINDOW_MS) {
        refresh(now - g_monitor.since);
        g_monitor.since = now;
    }
    return true;
}

lv_obj_t *ui_monitor_panel(void) { return g_monitor.visible ? g_monitor.panel : NULL; }

/* First observed input in a batch to the next completed UI redraw. This cannot
 * measure physical controller, display or panel latency. Ignore stale events. */
void ui_monitor_input(uint64_t now) {
    if (!now || !g_monitor.visible) return;
    if (!g_monitor.input_at || (now - g_monitor.input_at) * 1000.0 > INPUT_MAX_MS * SDL_GetPerformanceFrequency())
        g_monitor.input_at = now;
}

void ui_monitor_redraw(double total_ms, double app_ms, double lvgl_ms, double present_ms, uint64_t presented_at) {
    if (!g_monitor.visible || !presented_at || !allowed()) return;
    window_t *w = &g_monitor.window;
    if (w->draws < SAMPLE_CAP) g_monitor.samples[w->draws] = (float)total_ms;
    w->draws++;
    w->slow += total_ms > SLOW_MS;
    w->ui += total_ms;
    w->app += app_ms;
    w->lvgl += lvgl_ms;
    w->present += present_ms;
    if (g_monitor.input_at && presented_at >= g_monitor.input_at) {
        double delta = (presented_at - g_monitor.input_at) * 1000.0 / SDL_GetPerformanceFrequency();
        if (delta <= INPUT_MAX_MS) {
            w->inputs++;
            w->input += delta;
        }
        g_monitor.input_at = 0;
    }
}
