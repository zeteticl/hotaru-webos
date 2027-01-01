/* tests/host/harness.c - host behaviour tests: the real modules render offscreen and a fake
 * evdev FIFO drives the real gamepad code. Checks config persistence (round trip, corrupt
 * file), the feeder and the pacer, Home (layout, focus rings, D-pad / left stick / L1 R1
 * navigation, settings edited in place, quick cards), console grouping (a PIN pairing and the
 * PSN entry of the same console are one host with a route choice), the connecting screen,
 * the session, the stream menu (see-through, adjust, restart, Share + Options, Disconnect),
 * right-stick scrolling, hotplug, every step of Add a console, simulated registrations, the
 * confirm and passcode dialogs and the empty host list. Runtime state (config, fake evdev
 * FIFOs and fake sysfs) lives in an isolated dir (HOTARU_TEST_DIR, else the build dir), wiped
 * on every run. Run with tests/host/run.sh (runs the suite and the short v1-settings pass in
 * parallel, each in its own temp dir). */
#include <SDL.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/input.h>
#include <lvgl.h>

#include "app.h"
#include "benchmark.h"
#include "chiaki/session.h"
#include "config/config.h"
#include "input/haptic.h"
#include "input/dstrigger.h"
#include "input/input_internal.h"
#include "ui/batt_notice.h"
#include "ui/benchmark_ui.h"
#include "ui/ui_monitor.h"
#include "chiaki/bench_session.h"
#include "log.h"
#include "media/feeder.h"
#include "media/pacer.h"
#include "net/avatar.h"
#include "net/update.h"
#include "platform/tv.h"
#include "src/extra/libs/png/lodepng.h"
#include "ui/art.h"
#include "ui/controls.h"
#include "ui/dialog.h"
#include "ui/home.h"
#include "ui/home_internal.h"
#include "ui/qr.h"
#include "ui/register.h"
#include "ui/splash.h"
#include "ui/stream_menu.h"
#include "ui/perf.h"
#include "chiaki/lab_metrics.h"
#include "chiaki/startup.h"
#include "ui/theme.h"
#include "ui/tap.h"
#include "net/psn_transfer.h"
#include "ui/ui.h"
#include "ui/widgets.h"

#define W      1920
#define H      1080
#define POISON 0xff00ff00u /* what the draw buffer holds before LVGL draws: unpainted pixels show it */
static uint32_t *fb;
static int g_fail;
static int g_pad_offline_events;
static void test_pad_changed(pad_state_t state) {
    if (state == PAD_OFFLINE) g_pad_offline_events++;
    ui_set_pad_state(state);
}

#define SHIM_TRACK_MAX 32
static struct {
    bool used;
    int fd;
    dev_t dev;
    ino_t ino;
} g_shim_grabs[SHIM_TRACK_MAX];
static struct {
    bool used;
    int fd;
    dev_t dev;
    ino_t ino;
    int id;
} g_shim_ff[SHIM_TRACK_MAX];

void shim_record_grab(int fd, dev_t dev, ino_t ino, bool on) {
    for (int i = 0; i < SHIM_TRACK_MAX; i++)
        if (g_shim_grabs[i].used && g_shim_grabs[i].fd == fd) g_shim_grabs[i].used = false;
    if (!on) return;
    for (int i = 0; i < SHIM_TRACK_MAX; i++)
        if (!g_shim_grabs[i].used) {
            g_shim_grabs[i].used = true;
            g_shim_grabs[i].fd = fd;
            g_shim_grabs[i].dev = dev;
            g_shim_grabs[i].ino = ino;
            return;
        }
}

int shim_record_ff_upload(int fd, dev_t dev, ino_t ino, int16_t id) {
    if (id >= 0) {
        for (int i = 0; i < SHIM_TRACK_MAX; i++)
            if (g_shim_ff[i].used && g_shim_ff[i].fd == fd && g_shim_ff[i].id == id) return id;
    }
    int next = 0;
    for (int i = 0; i < SHIM_TRACK_MAX; i++)
        if (g_shim_ff[i].used && g_shim_ff[i].fd == fd && g_shim_ff[i].id >= next) next = g_shim_ff[i].id + 1;
    for (int i = 0; i < SHIM_TRACK_MAX; i++)
        if (!g_shim_ff[i].used) {
            g_shim_ff[i].used = true;
            g_shim_ff[i].fd = fd;
            g_shim_ff[i].dev = dev;
            g_shim_ff[i].ino = ino;
            g_shim_ff[i].id = next;
            return next;
        }
    return -1;
}

int shim_record_ff_remove(int fd, int id) {
    for (int i = 0; i < SHIM_TRACK_MAX; i++)
        if (g_shim_ff[i].used && g_shim_ff[i].fd == fd && g_shim_ff[i].id == id) {
            g_shim_ff[i].used = false;
            return 0;
        }
    return -1;
}

void shim_record_close(int fd) {
    for (int i = 0; i < SHIM_TRACK_MAX; i++) {
        if (g_shim_grabs[i].used && g_shim_grabs[i].fd == fd) g_shim_grabs[i].used = false;
        if (g_shim_ff[i].used && g_shim_ff[i].fd == fd) g_shim_ff[i].used = false;
    }
}

bool shim_grabbed(dev_t dev, ino_t ino) {
    for (int i = 0; i < SHIM_TRACK_MAX; i++) {
        if (!g_shim_grabs[i].used || g_shim_grabs[i].dev != dev || g_shim_grabs[i].ino != ino) continue;
        struct stat st;
        if (fstat(g_shim_grabs[i].fd, &st) == 0 && st.st_dev == dev && st.st_ino == ino) return true;
    }
    return false;
}

int shim_ff_count(dev_t dev, ino_t ino) {
    int n = 0;
    for (int i = 0; i < SHIM_TRACK_MAX; i++) {
        if (!g_shim_ff[i].used || g_shim_ff[i].dev != dev || g_shim_ff[i].ino != ino) continue;
        struct stat st;
        if (fstat(g_shim_ff[i].fd, &st) == 0 && st.st_dev == dev && st.st_ino == ino) n++;
    }
    return n;
}
static Uint32 g_now = 1000; /* non-zero: callers treat 0 as "not started yet" */
static char g_input_dir[512];

Uint32 SDL_GetTicks(void) { return g_now; }
static char g_sys_input_dir[512];
static char g_config_dir[512];
static char g_shots_dir[512];

static void init_test_dirs(void) {
    const char *base = getenv("HOTARU_TEST_DIR");
    if (base && *base) {
        snprintf(g_input_dir, sizeof(g_input_dir), "%s/devinput", base);
        snprintf(g_sys_input_dir, sizeof(g_sys_input_dir), "%s/sys/class/input", base);
        snprintf(g_config_dir, sizeof(g_config_dir), "%s/config", base);
    } else {
        snprintf(g_input_dir, sizeof(g_input_dir), "%s", INPUT_DIR);
        snprintf(g_sys_input_dir, sizeof(g_sys_input_dir), "%s", SYS_INPUT_DIR);
        snprintf(g_config_dir, sizeof(g_config_dir), "%s", CONFIG_DIR);
    }
    const char *shots = getenv("HOTARU_SHOTS_DIR");
    snprintf(g_shots_dir, sizeof(g_shots_dir), "%s", shots && *shots ? shots : SHOTS_DIR);
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        for (struct dirent *e; (e = readdir(d));) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            rm_rf(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static void poison(lv_color_t *px, size_t n) {
    for (size_t i = 0; i < n; i++) px[i].full = POISON;
}
static unsigned long long flushed_pixels;
static void flush_cb(lv_disp_drv_t *drv, const lv_area_t *a, lv_color_t *px) {
    int w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
    flushed_pixels += (unsigned long long)w * h;
    for (int y = a->y1; y <= a->y2; y++) memcpy(&fb[y * W + a->x1], &px[(y - a->y1) * w], (size_t)w * 4);
    poison(px, (size_t)w * (size_t)h); /* the next refresh must paint every pixel it flushes */
    lv_disp_flush_ready(drv);
}
/* pixels on screen that no refresh painted: the poison, or the poison under a fading layer */
static int unpainted(void) {
    int n = 0;
    for (int i = 0; i < W * H; i++) {
        unsigned r = (fb[i] >> 16) & 255, g = (fb[i] >> 8) & 255, b = fb[i] & 255;
        if (g > 170 && r < 90 && b < 90) n++;
    }
    return n;
}
static void pump(int ms) {
    Uint32 end = g_now + (Uint32)ms;
    while ((Sint32)(g_now - end) < 0) {
        input_tick();
        app_tick();
        ui_bench_tick();
        lv_timer_handler();
        g_now += 5;
    }
}
static void expect(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

/* Count display work under a deterministic clock, independent of host CPU speed. */
static void settings_redraw_tests(void) {
    pump(800);
    for (int rapid = 0; rapid < 2; rapid++) {
        bool reached = true;
        flushed_pixels = 0;
        for (int i = 0; i < 10; i++) {
            home_key(i < 5 ? LV_KEY_RIGHT : LV_KEY_LEFT);
            pump(rapid ? 75 : 600);
            reached = reached && home_index() == (i < 5 ? i + 1 : 9 - i);
        }
        pump(700);
        printf("Settings icons at %d ms: %llu pixels\n", rapid ? 75 : 600, flushed_pixels);
        expect(reached && flushed_pixels > 0 && flushed_pixels < 25ULL * W * H && unpainted() == 0,
               rapid ? "rapid Settings steps land on every icon within the redraw budget"
                     : "ten Settings steps avoid repeated full-screen redraws");
    }
    home_key(LV_KEY_DOWN);
    pump(700);
    bool reached = true;
    flushed_pixels = 0;
    for (int i = 0; i < 10; i++) {
        home_key(i % 2 ? LV_KEY_UP : LV_KEY_DOWN);
        pump(300);
        reached = reached && home_zone() == HOME_PANEL && (i % 2 ? home_item() == 0 : home_item() > 0);
    }
    pump(500);
    printf("Settings rows: %llu pixels\n", flushed_pixels);
    expect(reached && flushed_pixels > 0 && flushed_pixels < 3ULL * W * H && unpainted() == 0,
           "ten Stream focus steps repaint just the affected rows");
    home_key(LV_KEY_UP);
    pump(500);
}

/* the frame with its alpha, for scripts/make-screenshots.sh to lay over a game frame */
static void shot_rgba(const char *name) {
    char path[640];
    snprintf(path, sizeof(path), "%s/%s.pam", g_shots_dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        g_fail++;
        return;
    }
    fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", W, H);
    for (int i = 0; i < W * H; i++) {
        unsigned char px[4] = { (fb[i] >> 16) & 255, (fb[i] >> 8) & 255, fb[i] & 255, fb[i] >> 24 };
        fwrite(px, 1, 4, f);
    }
    fclose(f);
}
/* over_video: blend the UI by its alpha over a bright stand-in for the NDL video plane, as
 * the TV composites the app surface while streaming (and keep the alpha in <name>.pam) */
static void shot_ex(const char *name, bool over_video) {
    pump(50);
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    if (getenv("LAB_SELECTED") && strncmp(name, "lab-", 4)) return;
    char path[640];
    snprintf(path, sizeof(path), "%s/%s.ppm", g_shots_dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        g_fail++;
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; i++) {
        unsigned char rgb[3] = { (fb[i] >> 16) & 255, (fb[i] >> 8) & 255, fb[i] & 255 };
        if (over_video) {
            unsigned a = fb[i] >> 24, x = (unsigned)(i % W), y = (unsigned)(i / W);
            unsigned v[3] = { 120 + (x * 135) / W, 200 - (y * 120) / H, ((x / 120 + y / 120) & 1) ? 230 : 90 };
            for (int c = 0; c < 3; c++) rgb[c] = (unsigned char)((rgb[c] * a + v[c] * (255 - a)) / 255);
        }
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    if (over_video && !getenv("LAB_SELECTED")) shot_rgba(name);
}
static void shot(const char *name) { shot_ex(name, false); }

/* Exercise SDL input at the same boundary as main.c, including TVs that synthesize a mouse. */
static bool contact(Uint32 type, int x, int y, int id) {
    SDL_Event e = { 0 };
    e.type = type;
    if (type == SDL_FINGERDOWN || type == SDL_FINGERUP || type == SDL_FINGERMOTION) {
        e.tfinger.fingerId = id;
        e.tfinger.x = ((float)x + 0.5f) / W;
        e.tfinger.y = ((float)y + 0.5f) / H;
    } else if (type == SDL_MOUSEBUTTONDOWN || type == SDL_MOUSEBUTTONUP) {
        e.button.which = id ? SDL_TOUCH_MOUSEID : 0;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = x;
        e.button.y = y;
    }
    return ui_tap_event(&e);
}

static void tap(int x, int y) {
    contact(SDL_FINGERDOWN, x, y, 1);
    contact(SDL_FINGERUP, x, y, 1);
    pump(600);
}

static void slide(int x0, int y0, int x, int y) {
    contact(SDL_FINGERDOWN, x0, y0, 1);
    contact(SDL_FINGERMOTION, (x + x0) / 2, (y + y0) / 2, 1);
    pump(40);
    contact(SDL_FINGERMOTION, x, y, 1);
    pump(40);
    contact(SDL_FINGERUP, x, y, 1);
    pump(600);
}

static void tap_center(lv_obj_t *obj) {
    if (!obj) return;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    tap((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
}

static lv_obj_t *find_visible_part(lv_obj_t *o, const char *txt);
static void test_optimize(void);

static void touch_home_tests(void) {
    bool core = config_get()->lab.core;
    contact(SDL_FINGERDOWN, 365, 75, 1);
    contact(SDL_FINGERMOTION, 500, 75, 1);
    contact(SDL_FINGERUP, 365, 75, 1);
    expect(home_section() == HOME_CONSOLES, "dragging back to the original position is not a tap");
    contact(SDL_FINGERDOWN, 365, 75, 1);
    contact(SDL_FINGERDOWN, 165, 75, 2);
    contact(SDL_FINGERUP, 365, 75, 1);
    contact(SDL_FINGERUP, 165, 75, 2);
    expect(home_section() == HOME_CONSOLES, "two fingers do not activate a tile");
    contact(SDL_FINGERDOWN, 365, 75, 1);
    contact(SDL_APP_WILLENTERBACKGROUND, 0, 0, 0);
    contact(SDL_FINGERUP, 365, 75, 1);
    expect(home_section() == HOME_CONSOLES, "backgrounding cancels a pending tap");
    contact(SDL_FINGERDOWN, 365, 75, 1);
    pump(800);
    contact(SDL_FINGERUP, 365, 75, 1);
    expect(home_section() == HOME_CONSOLES, "holding a finger does not activate a tile");
    tap(365, 75);
    expect(home_section() == HOME_SETTINGS && home_index() == 0, "tapping Settings opens Stream");
    settings_redraw_tests();
    for (int mode = UI_LITE; mode <= UI_MINIMAL; mode++) {
        config_get()->lab.ui_mode = mode;
        home_ui_mode_changed();
        printf("Testing UI mode %s\n", mode == UI_LITE ? "Lite" : "Minimal");
        settings_redraw_tests();
    }
    config_get()->lab.ui_mode = UI_NORMAL;
    home_ui_mode_changed();
    pump(600);
    shot("lab-touch-settings");
    lv_obj_t *icons = home_row(HOME_SETTINGS);
    lv_area_t before, during;
    lv_obj_get_coords(lv_obj_get_child(icons, 2), &before);
    contact(SDL_FINGERDOWN, 1010, 250, 1);
    contact(SDL_FINGERMOTION, 850, 250, 1);
    pump(80);
    lv_obj_get_coords(lv_obj_get_child(icons, 2), &during);
    expect(home_index() == 0 && during.x1 == before.x1 - 160,
           "Settings icons follow the finger before snapping without changing focus");
    shot("lab-drag-icons");
    contact(SDL_FINGERUP, 850, 250, 1);
    pump(660);
    expect(home_index() == 1 && home_zone() == HOME_ROW, "release snaps the Settings row to Controller");
    slide(220, 250, 380, 250);
    expect(home_index() == 0, "swipe back from the selected icon to Stream");
    contact(SDL_FINGERDOWN, 1010, 250, 1);
    contact(SDL_FINGERMOTION, 500, 250, 1);
    contact(SDL_APP_WILLENTERBACKGROUND, 0, 0, 0);
    contact(SDL_FINGERUP, 500, 250, 1);
    pump(650);
    lv_obj_get_coords(lv_obj_get_child(icons, 2), &during);
    expect(home_index() == 0 && before.x1 == during.x1, "cancelling a horizontal drag restores the Settings row");
    tap(1155, 514);
    expect(config_get()->stream.custom, "a direct tap on Custom reveals stream controls");
    int old_rate = config_get()->stream.bitrate_kbps;
    contact(SDL_FINGERDOWN, 840, 922, 1);
    contact(SDL_FINGERMOTION, 980, 922, 1);
    pump(800);
    expect(config_get()->stream.bitrate_kbps == old_rate, "bitrate drag only previews until release");
    shot("lab-drag-rate");
    contact(SDL_APP_WILLENTERBACKGROUND, 0, 0, 0);
    contact(SDL_FINGERUP, 980, 922, 1);
    pump(100);
    expect(config_get()->stream.bitrate_kbps == old_rate, "backgrounding cancels a bitrate drag");
    slide(840, 922, 1360, 922);
    expect(config_get()->stream.bitrate_kbps == 50000, "dragging past the right endpoint selects 50 Mbps");
    slide(900, 922, 500, 922);
    expect(config_get()->stream.bitrate_kbps == 2000, "dragging past the left endpoint selects 2 Mbps");
    tap(1000, 922);
    expect(config_get()->stream.bitrate_kbps > 2000 && config_get()->stream.bitrate_kbps < 50000 &&
               config_get()->stream.bitrate_kbps != 10000,
           "tap on the bitrate track selects a new value");
    tap(834, 514);
    expect(!config_get()->stream.custom && config_get()->stream.bitrate_kbps == 10000 &&
               config_stream_preset(false) == PRESET_BALANCED,
           "tap on Balanced restores the 1080p60 preset");
    slide(1010, 250, 350, 250);
    expect(home_index() == 5 && home_zone() == HOME_ROW, "one long horizontal drag reaches Lab");
    slide(220, 250, 880, 250);
    expect(home_index() == 0 && home_zone() == HOME_ROW, "one reverse drag returns from Lab to Stream");
    tap(1714, 250);
    expect(home_index() == 5, "tapping Lab selects the last settings tile");
    expect(!contact(SDL_FINGERUP, 1629, 522, 1) && !ui_tap_active(), "an unmatched release is not a UI sample");
    contact(SDL_FINGERDOWN, 1, 1, 1);
    expect(ui_tap_active() && !contact(SDL_FINGERUP, 1, 1, 1), "empty Home space cannot start an input sample");
    const lab_settings_t *opts = &config_get()->lab;
    lab_settings_t old_lab = *opts;
    expect(!opts->single_framebuffer && !opts->adaptive_menu && !opts->idle_sleep && !opts->improved_schedule &&
               !opts->extended_stats,
           "new performance experiments default off");
    for (int i = 0; i < 5; ++i) tap(1629, 522 + 99 * i);
    expect(opts->single_framebuffer && opts->adaptive_menu && opts->idle_sleep && opts->improved_schedule &&
               opts->extended_stats && home_item() == 21,
           "five independent Lab experiments support touch");
    shot("lab-experiments");
    for (int i = 4; i >= 0; --i) tap(1629, 522 + 99 * i);
    expect(!memcmp(opts, &old_lab, sizeof(old_lab)), "turning off experiments restores the original Lab choices");
    tap(940, 998);
    expect(config_get()->lab.ui_mode == UI_LITE, "Lab enables Lite with one tap");
    shot("lab-lite");
    tap(940, 998);
    expect(config_get()->lab.ui_mode == UI_MINIMAL, "Lab enables Minimal");
    slide(220, 250, 880, 250);
    expect(home_index() == 0, "Minimal still tracks and snaps icon drags");
    shot("lab-minimal");
    slide(1010, 250, 350, 250);
    tap(940, 998);
    tap(1340, 998);
    expect(config_get()->lab.ui_mode == UI_NORMAL && ui_monitor_tick() && ui_monitor_panel(),
           "Normal and UI monitor are independent");
    for (int i = 0; i < 20; i++) ui_monitor_redraw(i == 19 ? 40 : 10, 1, 8, 2, SDL_GetPerformanceCounter());
    pump(5010);
    ui_monitor_tick();
    expect(find_visible_part(home_root(), "UI avg 11.5 ms") && find_visible_part(home_root(), "UI p95 10.0 ms") &&
               find_visible_part(home_root(), "Slow >33 ms 1"),
           "UI monitor summarises 20 redrawn frames");
    shot("lab-ui-monitor");
    pump(5010);
    ui_monitor_tick();
    expect(find_visible_part(home_root(), "Idle") && find_visible_part(home_root(), "UI p95 --"),
           "an idle UI is not reported as dropped frames");
    tap(1340, 998);
    expect(!ui_monitor_tick() && !ui_monitor_panel(), "monitor disappears when disabled");
    test_optimize();
    contact(SDL_FINGERDOWN, 500, 508, 1);
    contact(SDL_MOUSEBUTTONDOWN, 500, 508, 1);
    contact(SDL_FINGERUP, 500, 508, 1);
    contact(SDL_MOUSEBUTTONUP, 500, 508, 1);
    pump(600);
    expect(home_zone() == HOME_PANEL && home_item() == 0 && config_get()->lab.core != core,
           "finger with overlapping synthetic mouse changes engine exactly once");
    shot("lab-touch-engine");
    slide(220, 250, 880, 250);
    tap(996, 514);
    expect(config_stream_preset(false) == PRESET_HIGH && config_get()->lab.core != core,
           "touching High quality keeps the selected engine");
    shot("lab-preset-engine");
    bool safe = true;
    const int delay[] = { 0, 80, 180 };
    for (unsigned j = 0; j < 3; ++j) {
        tap(996, 514);
        contact(SDL_FINGERDOWN, 1180, 718, 1);
        contact(SDL_FINGERUP, 1180, 718, 1);
        pump(delay[j]);
        tap(1180, 718);
        safe =
            safe && config_get()->lab.adaptive && !config_get()->stream.hdr && config_get()->stream.codec == CODEC_H265;
    }
    expect(safe, "two taps on Auto at 0, 80 and 180 ms keep H.265 SDR");
    tap(700, 718);
    expect(!config_get()->lab.adaptive && config_get()->stream.smooth_ms == 0 &&
               find_visible_part(lv_scr_act(), "Frame pacing #49 inactive"),
           "manual Off explains why #49 is currently inactive");
    shot("lab-timing-off");
    tap(1180, 718);
    expect(config_get()->lab.adaptive && config_stream_preset(false) == PRESET_CUSTOM && home_stream_row_visible(3),
           "tapping Auto shows Custom with the bitrate control");
    tap(834, 514);
    expect(!config_get()->lab.adaptive && config_stream_preset(false) == PRESET_BALANCED &&
               !home_stream_row_visible(3) && config_get()->lab.core != core,
           "tapping Balanced restores 100 ms smoothing without changing engines");
    tap(1714, 250);
    contact(SDL_MOUSEBUTTONDOWN, 500, 508, 0);
    contact(SDL_MOUSEBUTTONUP, 500, 508, 0);
    contact(SDL_FINGERDOWN, 500, 508, 1);
    contact(SDL_FINGERUP, 500, 508, 1);
    pump(600);
    expect(config_get()->lab.core == core, "left mouse followed by finger echo changes engine once");
    contact(SDL_MOUSEBUTTONDOWN, 500, 934, 1);
    contact(SDL_MOUSEBUTTONUP, 500, 934, 1);
    pump(600);
    expect(!config_get()->lab.logging, "synthetic mouse alone can toggle Lab logging");
    tap(1400, 934);
    expect(ui_dialog_active() && ui_dialog_focus() == 0, "tap on Restore asks for confirmation");
    tap(365, 75);
    expect(ui_dialog_active() && home_index() == 5 && home_zone() == HOME_PANEL, "modal blocks tabs behind it");
    tap_center(ui_dialog_button(0));
    expect(!ui_dialog_active() && !config_get()->lab.logging, "Cancel preserves Lab values");
    tap(35, 250);
    tap(1100, 922);
    expect(home_index() == 4 && config_get()->debug.probe && !log_probe_on(),
           "Extra diagnostics stays selected but paused without logging");
    shot("lab-touch-paused");
    tap(898, 250);
    tap(500, 934);
    expect(config_get()->lab.logging && log_probe_on(), "restoring logging resumes requested diagnostics");
    shot("lab-log-logging");
    tap(35, 250);
    tap(1100, 922);
    expect(!config_get()->debug.probe && !log_probe_on(), "tap to stop Extra diagnostics");
    for (int i = 0; i < 4; ++i) tap(35, 250);
    expect(home_index() == 0, "touch goes back through the Settings row to Stream");
    tap(165, 75);
    expect(home_section() == HOME_CONSOLES && home_zone() == HOME_ROW, "tap returns to Consoles");
    int old_selection = home_index();
    slide(898, 250, 738, 250);
    expect(home_index() == old_selection + 1 && app_conn_state() == CONN_IDLE && !ui_register_active(),
           "swiping the console row changes focus without connecting or pairing");
    slide(220, 250, 380, 250);
    expect(home_index() == old_selection && app_selected() == old_selection, "swipe back to the original console");
}

static void touch_stream_tests(void) {
    tap(960, 380);
    expect(ui_stream_menu_open() && ui_overlay_open(), "tapping video opens the stream menu");
    shot_ex("lab-touch-stream", true);
    bool health = config_get()->lab.overlay;
    tap(health ? 195 : 349, 950);
    expect(ui_stream_menu_open() && config_get()->lab.overlay != health,
           "tapping the Stream Health value does not activate Resume");
    tap(health ? 349 : 195, 950);
    expect(ui_stream_menu_open() && config_get()->lab.overlay == health, "tap to restore Stream Health");
    bool sleep = config_get()->session.sleep_on_disconnect;
    tap(sleep ? 1573 : 1723, 950);
    expect(ui_stream_menu_open() && !ui_dialog_active() && config_get()->session.sleep_on_disconnect != sleep,
           "the bottom row on Disconnect only changes the rest mode preference");
    tap(sleep ? 1723 : 1573, 950);
    expect(ui_stream_menu_open() && !ui_dialog_active() && config_get()->session.sleep_on_disconnect == sleep,
           "tap to restore the rest mode preference");
    bool rumble = config_get()->input.rumble;
    tap(rumble ? 1229 : 1379, 950);
    expect(ui_stream_menu_open() && config_get()->input.rumble != rumble,
           "touching Controller adjusts rumble while the game remains connected");
    tap(rumble ? 1379 : 1229, 950);
    expect(config_get()->input.rumble == rumble, "tap to restore rumble");
    pad_touch_mode_t original = config_get()->input.touch_mode;
    bool debug = config_get()->input.touch_debug;
    tap(1304, 858);
    tap(230, 882);
    expect(ui_overlay_open() && config_get()->input.touch_mode == PAD_TOUCH_NATIVE && !app_stream_settings_pending() &&
               app_conn_state() == CONN_STREAMING,
           "touching Controller opens touch modes, Native applies without restarting");
    tap(522, 882);
    expect(config_get()->input.touch_mode == PAD_TOUCH_SMART, "Smart switches live");
    tap(1106, 882);
    expect(config_get()->input.touch_mode == PAD_TOUCH_CLICK_ONLY && !config_get()->input.touchpad,
           "Click only disables streamed contacts");
    tap(814, 882);
    tap(1398, 882);
    expect(config_get()->input.touch_debug != debug && config_get()->input.touch_mode == PAD_TOUCH_PRESS,
           "live debug switch is independent of On press");
    shot_ex("lab-touch-modes", true);
    tap(1398, 882);
    tap(1690, 882);
    expect(ui_overlay_open() && config_get()->input.touch_debug == debug && !app_stream_settings_pending(),
           "Done returns to the stream menu without a restart");
    app_touch_mode_set(original);
    tap(541, 880);
    expect(app_stream_settings_pending(), "touching a lower quality marks the stream for restart");
    tap(691, 880);
    expect(!app_stream_settings_pending(), "restoring quality by touch avoids a restart");
    tap(1648, 880);
    expect(ui_dialog_active() && ui_dialog_focus() == 0, "tapping Disconnect asks first, default Cancel");
    shot_ex("lab-touch-confirm", true);
    tap_center(ui_dialog_button(0));
    expect(!ui_dialog_active() && ui_stream_menu_open() && app_conn_state() == CONN_STREAMING,
           "tapping Cancel keeps the stream connected");
    tap(272, 880);
    expect(!ui_overlay_open() && app_conn_state() == CONN_STREAMING, "tapping Resume returns to the game");
    tap(960, 380);
    tap(960, 380);
    expect(!ui_overlay_open() && app_conn_state() == CONN_STREAMING, "tap above the menu dismisses it");
}

static unsigned fb_alpha(lv_coord_t x, lv_coord_t y) { return fb[y * W + x] >> 24; }

/* mkdir -p */
static void mkpath(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(tmp, 0755);
        *p = '/';
    }
    mkdir(tmp, 0755);
}

/* Exercise both ends of all four axes before a replug. Released triggers in the shim are at zero. */
static bool sticks_delay_grab(int rx, int ry) {
    int sticks[] = { ABS_X, ABS_Y, rx, ry };
    bool waited = true;
    for (size_t i = 0; i < sizeof(sticks) / sizeof(sticks[0]); i++) {
        char code[16];
        snprintf(code, sizeof(code), "%d", sticks[i]);
        setenv("SHIM_PAD_AXIS", code, 1);
        setenv("SHIM_PAD_VALUE", "0", 1);
        if (gamepad_try_acquire()) waited = false;
        setenv("SHIM_PAD_VALUE", "255", 1);
        if (gamepad_try_acquire()) waited = false;
    }
    unsetenv("SHIM_PAD_AXIS");
    unsetenv("SHIM_PAD_VALUE");
    return waited;
}

static bool evdev_name_lengths(int fd, const char *name) {
    unsigned char got[256];
    size_t full = strlen(name) + 1;
    if (full >= sizeof(got)) return false;
    for (size_t len = 0; len <= full + 1; len++) {
        memset(got, 0xa5, sizeof(got));
        size_t copied = len < full ? len : full;
        if (ioctl(fd, EVIOCGNAME(len), (void *)got) != (int)copied || memcmp(got, name, copied) || got[copied] != 0xa5)
            return false;
    }
    return true;
}

/* A burst logs once per queue. Only the queue and the count belong in the diagnostic. */
static bool evdev_overruns(int fd) {
    struct input_event events[] = { { .type = EV_SYN, .code = SYN_DROPPED },
                                    { .type = EV_SYN, .code = SYN_REPORT },
                                    { .type = EV_SYN, .code = SYN_DROPPED },
                                    { .type = EV_SYN, .code = SYN_REPORT } };
    return write(fd, events, sizeof(events)) == (ssize_t)sizeof(events);
}

static int g_pad_w = -1, g_pad_r = -1;
static char g_node[640];
static void pad_plug(const char *node) {
    mkpath(g_input_dir);
    snprintf(g_node, sizeof(g_node), "%s/%s", g_input_dir, node);
    unlink(g_node);
    mkfifo(g_node, 0600);
    g_pad_r = open(g_node, O_RDONLY | O_NONBLOCK);
    g_pad_w = open(g_node, O_WRONLY | O_NONBLOCK);
}
static void pad_unplug(void) {
    close(g_pad_w);
    close(g_pad_r);
    unlink(g_node);
}

/* What the TV shows for a DualShock 4 on `node`: /sys/class/input/eventN/device is inputN,
 * which sits in the HID device's input/ directory, and hid-sony's power_supply hangs off that
 * HID device. A node with no tree here (event13, the DualSense) reports no battery. */
static void fake_sysfs_supply(const char *node, const char *file, const char *value) {
    char uhid[640], ev[640], path[800], link[800];
    snprintf(uhid, sizeof(uhid), "%s/../../../devices/virtual/misc/uhid/pad-%s", g_sys_input_dir, node);
    snprintf(ev, sizeof(ev), "%s/%s", g_sys_input_dir, node);
    mkpath(ev);
    mkpath(uhid);
    snprintf(path, sizeof(path), "%s/input/input%s", uhid, node + 5);
    mkpath(path);
    snprintf(path, sizeof(path), "%s/power_supply/sony_controller_battery_02:aa:bb:cc:dd:ee", uhid);
    mkpath(path);
    snprintf(path, sizeof(path), "%s/device", ev);
    snprintf(link, sizeof(link), "%s/input/input%s", uhid, node + 5);
    unlink(path);
    if (symlink(link, path) != 0) printf("fake sysfs: no device link\n");
    snprintf(path, sizeof(path), "%s/power_supply/sony_controller_battery_02:aa:bb:cc:dd:ee/%s", uhid, file);
    FILE *f = fopen(path, "w");
    if (!f) {
        printf("fake sysfs: no %s file\n", file);
        return;
    }
    fprintf(f, "%s\n", value);
    fclose(f);
}
static void fake_sysfs_pad(const char *node) { fake_sysfs_supply(node, "capacity", "60"); }
static void fake_sysfs(void) {
    fake_sysfs_pad("event9");  /* the pad the tests start on */
    fake_sysfs_pad("event12"); /* ... and the one they replug later (a DualSense takes event13) */
}
/* runs batt_notice_tick() beside the app for `ms`, as main.c does; counts the times the pill comes up and keeps
 * its last text */
static int batt_pump(int ms, bool streaming, char *last, size_t n) {
    int shown = 0;
    for (int t = 0; t < ms; t += 5) {
        bool was = batt_notice_visible();
        batt_notice_tick(streaming);
        if (!was && batt_notice_visible()) {
            shown++;
            snprintf(last, n, "%s", batt_notice_text());
        }
        pump(5);
    }
    return shown;
}
/* the HID side of a pad on `node`, for its hidraw node: <hid device>/driver names the driver and
 * <hid device>/hidraw/hidraw0 the node, which HOTARU_HIDRAW_DIR holds as a FIFO the test reads. The HID
 * device is the one fake_sysfs_supply() uses, so the two can share it */
static int fake_sysfs_hid(const char *node, const char *driver, const char *hidraw_dir) {
    char uhid[640], ev[640], path[800], link[800];
    snprintf(uhid, sizeof(uhid), "%s/../../../devices/virtual/misc/uhid/pad-%s", g_sys_input_dir, node);
    snprintf(ev, sizeof(ev), "%s/%s", g_sys_input_dir, node);
    mkpath(ev);
    snprintf(path, sizeof(path), "%s/input/input%s", uhid, node + 5);
    mkpath(path);
    snprintf(path, sizeof(path), "%s/hidraw/hidraw0", uhid);
    mkpath(path);
    snprintf(path, sizeof(path), "%s/device", ev);
    snprintf(link, sizeof(link), "%s/input/input%s", uhid, node + 5);
    unlink(path);
    if (symlink(link, path) != 0) printf("fake sysfs: no device link\n");
    snprintf(path, sizeof(path), "%s/driver", uhid);
    snprintf(link, sizeof(link), "../../../../bus/hid/drivers/%s", driver);
    unlink(path);
    if (symlink(link, path) != 0) printf("fake sysfs: no driver link\n");
    mkpath(hidraw_dir);
    snprintf(path, sizeof(path), "%s/hidraw0", hidraw_dir);
    unlink(path);
    mkfifo(path, 0600);
    return open(path, O_RDONLY | O_NONBLOCK); /* the reader first, so the app's write-only open succeeds */
}
static ssize_t hidraw_read(int fd, uint8_t *buf, size_t cap) {
    ssize_t n = read(fd, buf, cap);
    return n < 0 ? 0 : n;
}
static void pad_ev(int type, int code, int value) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = (uint16_t)type;
    ev.code = (uint16_t)code;
    ev.value = value;
    if (write(g_pad_w, &ev, sizeof(ev)) != (ssize_t)sizeof(ev)) printf("pad write failed\n");
}
static void pad_btn(int code) {
    pad_ev(EV_KEY, code, 1);
    pump(60);
    pad_ev(EV_KEY, code, 0);
    pump(60);
}
static void dpad(int code, int v) {
    pad_ev(EV_ABS, code, v);
    pump(80);
    pad_ev(EV_ABS, code, 0);
    pump(80);
}
static void center_of(lv_obj_t *o, int *x, int *y) {
    *x = (o->coords.x1 + o->coords.x2) / 2;
    *y = (o->coords.y1 + o->coords.y2) / 2;
}
static lv_obj_t *find_btn(lv_obj_t *o, const char *txt) {
    if (lv_obj_check_type(o, &lv_label_class) && !strcmp(lv_label_get_text(o), txt)) return lv_obj_get_parent(o);
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *r = find_btn(lv_obj_get_child(o, (int32_t)i), txt);
        if (r) return r;
    }
    return NULL;
}
static lv_obj_t *find_textarea(lv_obj_t *o, const char *placeholder) {
    if (lv_obj_check_type(o, &lv_textarea_class)) {
        const char *p = lv_textarea_get_placeholder_text(o);
        if (p && !strcmp(p, placeholder)) return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *r = find_textarea(lv_obj_get_child(o, (int32_t)i), placeholder);
        if (r) return r;
    }
    return NULL;
}
static void check_overflow(lv_obj_t *o) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    lv_obj_t *p = lv_obj_get_parent(o);
    /* tile rows run past the screen edge; a tile's art is laid out at the focused size and zoomed */
    bool scrolls_by_design = o == home_row(HOME_CONSOLES) || o == home_row(HOME_SETTINGS) ||
                             (p && (p == home_row(HOME_CONSOLES) || p == home_row(HOME_SETTINGS))) ||
                             o == ui_scroll_fallback() || lv_obj_check_type(o, &lv_dropdownlist_class) ||
                             lv_obj_check_type(o, &lv_textarea_class);
    if (!scrolls_by_design && (lv_obj_get_scroll_bottom(o) > 0 || lv_obj_get_scroll_right(o) > 0)) {
        printf("OVERFLOW at (%d,%d)-(%d,%d), by %d right, %d below\n", o->coords.x1, o->coords.y1, o->coords.x2,
               o->coords.y2, (int)lv_obj_get_scroll_right(o), (int)lv_obj_get_scroll_bottom(o));
        g_fail++;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) check_overflow(lv_obj_get_child(o, (int32_t)i));
}
/* A label resizes to its new text on the next layout pass, so for one refresh its box is still the
 * old size while the text is not: measuring there reads a few pixels of overflow that is not there
 * once the layout has run. Roll it on first, so what is measured is what the TV draws. */
static void overflow_check(lv_obj_t *root) {
    lv_obj_update_layout(root);
    check_overflow(root);
}
static bool visible(lv_obj_t *o) {
    for (; o; o = lv_obj_get_parent(o))
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return false;
    return true;
}
/* a label with this text that is on screen now: the hidden panels hold labels of their own */
static lv_obj_t *find_visible_text(lv_obj_t *o, const char *txt) {
    if (lv_obj_check_type(o, &lv_label_class) && visible(o) && !strcmp(lv_label_get_text(o), txt)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *r = find_visible_text(lv_obj_get_child(o, (int32_t)i), txt);
        if (r) return r;
    }
    return NULL;
}
/* a visible label that contains `txt`, for the ones that carry a value or a symbol beside it */
static lv_obj_t *find_visible_part(lv_obj_t *o, const char *txt) {
    if (lv_obj_check_type(o, &lv_label_class) && visible(o) && strstr(lv_label_get_text(o), txt)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *r = find_visible_part(lv_obj_get_child(o, (int32_t)i), txt);
        if (r) return r;
    }
    return NULL;
}
static lv_obj_t *find_type(lv_obj_t *o, const lv_obj_class_t *cls) {
    if (lv_obj_check_type(o, cls)) return o;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *r = find_type(lv_obj_get_child(o, (int32_t)i), cls);
        if (r) return r;
    }
    return NULL;
}
/* Home's focus rings: every outline being shown fits inside whatever clips it */
static int g_rings, g_rings_clipped;
static void rings_fit(lv_obj_t *o) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_get_style_outline_width(o, 0) > 0 && lv_obj_get_style_outline_opa(o, 0) > LV_OPA_MIN) {
        g_rings++;
        lv_obj_refresh_ext_draw_size(o);
        lv_coord_t ext = _lv_obj_get_ext_draw_size(o);
        lv_area_t need = o->coords;
        lv_area_increase(&need, ext, ext);
        lv_obj_t *clip = lv_obj_get_parent(o);
        while (clip && lv_obj_has_flag(clip, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) clip = lv_obj_get_parent(clip);
        if (!clip || !_lv_area_is_in(&need, &clip->coords, 0)) {
            printf("CLIPPED ring at (%d,%d)-(%d,%d)\n", need.x1, need.y1, need.x2, need.y2);
            g_rings_clipped++;
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) rings_fit(lv_obj_get_child(o, (int32_t)i));
}
static void home_check(const char *name) {
    pump(450); /* let the focus and layout animations land */
    overflow_check(lv_scr_act());
    rings_fit(lv_scr_act());
    shot(name);
}
static void key(SDL_Keycode k) {
    input_remote_key(k, KMOD_NONE);
    pump(90);
}

static void test_optimize(void) {
    config_t saved, expected;
    memcpy(&saved, config_get(), sizeof(saved));
    memcpy(&expected, &saved, sizeof(expected));
    key(SDLK_LEFT);
    key(SDLK_LEFT);
    key(SDLK_LEFT);
    expect(home_item() == 22, "Left from Stream benchmark reaches Optimize");
    key(SDLK_RETURN);
    expect(home_settings_menu_open() && find_visible_text(lv_scr_act(), "Aggressive") &&
               !memcmp(&saved, config_get(), sizeof(saved)),
           "Optimize previews both modes without changing any setting");
    home_check("lab-optimize");
    key(SDLK_ESCAPE);
    expect(!home_settings_menu_open() && home_item() == 22, "Back closes Optimize and retains focus");
    tap(216, 998);
    tap(960, 794);
    expect(!home_settings_menu_open() && !memcmp(&saved, config_get(), sizeof(saved)), "Cancel preserves settings");
    tap(216, 998);
    tap(200, 508);
    expect(!home_settings_menu_open() && !memcmp(&saved, config_get(), sizeof(saved)),
           "Dismissing Optimize does not toggle the engine underneath");
    key(SDLK_RETURN);
    key(SDLK_DOWN);
    home_check("lab-optimize-aggressive");
    key(SDLK_RETURN);
    expected.lab.ui_mode = UI_MINIMAL;
    expected.lab.adaptive_menu = expected.lab.idle_sleep = true;
    expected.lab.single_framebuffer = expected.lab.improved_schedule = true;
    expect(!home_settings_menu_open() && !memcmp(&expected, config_get(), sizeof(expected)),
           "Aggressive enables only the four performance switches and Minimal UI");
    tap(216, 998);
    tap(960, 456);
    expected.lab.ui_mode = UI_LITE;
    expected.lab.single_framebuffer = expected.lab.improved_schedule = false;
    expect(!home_settings_menu_open() && !memcmp(&expected, config_get(), sizeof(expected)),
           "Normal leaves only both adaptive performance switches on and selects Lite UI");
    home_check("lab-optimize-normal");
    key(SDLK_RIGHT);
    expect(home_item() == 14, "Right from Optimize returns to Stream benchmark");
    config_get()->lab = saved.lab;
    home_ui_mode_changed();
    home_settings_lab_changed();
    app_settings_changed();
    pump(600);
}

/* Typed keys queue up and LVGL drains one key per indev period (30 ms), which a loaded runner's
 * slow frames stretch: wait for the field to hold what was typed instead of guessing the time */
static bool wait_text(const char *want) {
    for (int i = 0; i < 300 && strcmp(ui_register_text(), want) != 0; i++) pump(20);
    return strcmp(ui_register_text(), want) == 0;
}
/* the same for the passcode sheet */
static bool wait_passcode(const char *want) {
    for (int i = 0; i < 300 && strcmp(ui_passcode_text(), want) != 0; i++) pump(20);
    return strcmp(ui_passcode_text(), want) == 0;
}
/* the keyboard coming up or going away: a pad press takes its own frames to land */
static bool wait_typing(bool typing) {
    for (int i = 0; i < 300 && ui_register_typing() != typing; i++) pump(20);
    return ui_register_typing() == typing;
}
/* Add a console's step: it fits 1080p and its focus rings are not clipped */
static void reg_check(const char *name) {
    pump(500);
    overflow_check(ui_register_root());
    rings_fit(ui_register_root());
    shot(name);
}
/* Circle until Home is back on its consoles row (bounded) */
static void home_reset(void) {
    for (int i = 0; i < 6 && (home_zone() != HOME_ROW || home_section() != HOME_CONSOLES || home_menu_open()); i++)
        pad_btn(0x132);
    pump(400);
}
static int find_host(bool lan, bool psn) {
    for (int i = 0; i < app_host_count(); i++)
        if (app_host(i)->lan == lan && app_host(i)->psn == psn) return i;
    return -1;
}
static int count_hosts(bool lan, bool psn) {
    int n = 0;
    for (int i = 0; i < app_host_count(); i++) n += app_host(i)->lan == lan && app_host(i)->psn == psn;
    return n;
}

static int check_clipping(lv_obj_t *o) {
    lv_obj_add_state(o, LV_STATE_FOCUS_KEY);
    lv_obj_refresh_ext_draw_size(o);
    lv_coord_t ext = _lv_obj_get_ext_draw_size(o);
    lv_area_t need = o->coords;
    lv_area_increase(&need, ext, ext);
    lv_obj_t *clip = lv_obj_get_parent(o);
    while (clip && lv_obj_has_flag(clip, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) clip = lv_obj_get_parent(clip);
    lv_obj_clear_state(o, LV_STATE_FOCUS_KEY);
    return clip && _lv_area_is_in(&need, &clip->coords, 0);
}

/* A directory at the atomic writer's temporary path forces EISDIR even as root.
 * Never obstruct a file outside the harness's isolated config directory. */
static bool block_save(char *tmp, size_t cap) {
    size_t n = strlen(g_config_dir);
    if (strncmp(config_path(), g_config_dir, n) || config_path()[n] != '/') return false;
    int len = snprintf(tmp, cap, "%s.tmp", config_path());
    return len > 0 && (size_t)len < cap && mkdir(tmp, 0700) == 0;
}

static void test_stream_presets(void) {
    config_t *c = config_get();
    config_t saved = *c;
    const int runs[] = { 6, 66, 76 };
    bool matches = true;
    for (int core = 0; core <= 1; ++core) {
        for (int i = 0; i < PRESET_CUSTOM; ++i) {
            bench_row_t row;
            bench_profile(runs[i] - 1 - !core, true, &row);
            c->lab.core = core;
            c->lab.route = core ? LAB_LAN_ONLY : LAB_PSN_ONLY;
            c->lab.improved = false;
            c->lab.adaptive = true;
            c->stream.hdr = true;
            c->stream.codec = CODEC_H265_HDR;
            c->stream.smooth_ms = 200;
            config_select_stream_preset(i, false);
            const stream_settings_t *s = &c->stream;
            matches = matches && config_stream_preset(false) == i && s->codec == row.stream.codec &&
                      s->width == row.stream.width && s->height == row.stream.height && s->fps == row.stream.fps &&
                      s->bitrate_kbps == row.stream.bitrate_kbps && s->smooth_ms == row.stream.smooth_ms && !s->hdr &&
                      !s->custom && c->lab.improved == row.improved && c->lab.adaptive == row.adaptive &&
                      c->lab.core == row.core && c->lab.route == (core ? LAB_LAN_ONLY : LAB_PSN_ONLY);
        }
    }
    expect(matches, "presets match Full Test runs 6/66/76 or 5/65/75 without changing engine or route");
    c->stream.smooth_ms = 125;
    bool custom = config_stream_preset(false) == PRESET_CUSTOM;
    c->stream.smooth_ms = 100;
    c->lab.adaptive = true;
    custom = custom && config_stream_preset(false) == PRESET_CUSTOM;
    c->lab.adaptive = false;
    c->lab.improved = false;
    custom = custom && config_stream_preset(false) == PRESET_CUSTOM;
    c->lab.improved = true;
    c->stream.hdr = true;
    custom = custom && config_stream_preset(false) == PRESET_CUSTOM;
    c->stream.hdr = false;
    c->stream.codec = CODEC_H264;
    custom = custom && config_stream_preset(false) == PRESET_CUSTOM;
    c->stream.codec = CODEC_H265;
    config_select_stream_preset(PRESET_CUSTOM, false);
    expect(custom && config_stream_preset(false) == PRESET_CUSTOM && c->stream.bitrate_kbps == 20000 &&
               c->stream.smooth_ms == 100,
           "manual timing, Auto, pacing off, HDR, codec overrides and explicit Custom stay distinct");
    *c = saved;
}

/* settings, consoles, the PSN account and the device UID survive config_save() + config_load() */
static void test_persistence(void) {
    expect(!config_load() && config_host_count() == 0 && config_psn_count() == 0,
           "no config file: defaults, no consoles, no PSN account");
    expect(config_stream_preset(false) == PRESET_BALANCED && !config_get()->lab.core,
           "first launch uses Balanced without restricting PSN connections");
    test_stream_presets();
    size_t clen = strlen(g_config_dir);
    expect(strncmp(config_path(), g_config_dir, clen) == 0 && config_path()[clen] == '/',
           "the config file is in HOTARU_CONFIG_DIR");
    const char *tdir = getenv("HOTARU_TEST_DIR");
    if (tdir && *tdir) {
        size_t tlen = strlen(tdir);
        const char *in = getenv("HOTARU_INPUT_DIR"), *sys = getenv("HOTARU_SYS_INPUT_DIR");
        expect(strncmp(config_path(), tdir, tlen) == 0 && config_path()[tlen] == '/' && in &&
                   strncmp(in, tdir, tlen) == 0 && in[tlen] == '/' && sys && strncmp(sys, tdir, tlen) == 0 &&
                   sys[tlen] == '/',
               "HOTARU_TEST_DIR isolates config, fake evdev and fake sysfs");
    }
    char duid[CONFIG_DUID_LEN + 1];
    snprintf(duid, sizeof(duid), "%s", config_device_uid());
    config_t *c = config_get();
    c->stream.codec = CODEC_H264;
    c->stream.width = 1280;
    c->stream.height = 720;
    c->stream.bitrate_kbps = 23000;
    c->stream.custom = true;
    c->input.rumble = false;
    c->input.touchpad = false;
    c->input.touch_mode = PAD_TOUCH_CLICK_ONLY;
    c->input.touch_debug = true;
    c->session.sleep_on_disconnect = true;
    config_host_t h = { .nickname = "Round \\ trip\nPS5",
                        .addr = "10.0.0.7",
                        .is_ps5 = true,
                        .server_mac = { 0x02, 1, 2, 3, 4, 5 },
                        .via_psn = true };
    memcpy(h.rp_regist_key, "0123456789abcdef", 16);
    for (int i = 0; i < 16; i++) h.rp_key[i] = (uint8_t)(0xf0 + i);
    for (int i = 0; i < 32; i++) h.psn_uid[i] = (uint8_t)(0x20 + i);
    expect(config_host_add(&h) && !config_host_add(&h), "a console is added once, its duplicate is refused");
    const uint8_t acc[8] = { 1, 2, 3, 4, 5, 6, 7, 0xff };
    config_psn_t acc_cfg = { .linked = true };
    memcpy(acc_cfg.account_id, acc, 8);
    snprintf(acc_cfg.online_id, sizeof(acc_cfg.online_id), "tester");
    snprintf(acc_cfg.access_token, sizeof(acc_cfg.access_token), "access=token");
    snprintf(acc_cfg.refresh_token, sizeof(acc_cfg.refresh_token), "refresh-token");
    config_psn_add(&acc_cfg);
    c->lab.core = c->lab.adaptive = true;
    c->lab.improved = c->lab.udp_exact = c->lab.compact = c->lab.transparent = false;
    expect(config_save(), "config_save() writes the file");
    if (tdir && *tdir && clen && !strncmp(config_path(), g_config_dir, clen) && config_path()[clen] == '/') {
        char alias[1024];
        int size = snprintf(alias, sizeof(alias), "%s.tmp", config_path());
        if (size > 0 && (size_t)size < sizeof(alias)) {
            bool made = symlink(config_path(), alias) == 0;
            expect(made && !config_save(), "save refuses a symbolic link at the temporary path");
            if (made) unlink(alias);
            made = link(config_path(), alias) == 0;
            expect(made && !config_save(), "save refuses a hard link to the saved pairing file");
            if (made) unlink(alias);
            int stale = open(alias, O_WRONLY | O_CREAT | O_EXCL, 0600);
            bool prepared = stale >= 0 && fchmod(stale, 0644) == 0;
            if (stale >= 0) close(stale);
            struct stat st;
            expect(prepared && config_save() && stat(config_path(), &st) == 0 && (st.st_mode & 0777) == 0600,
                   "an interrupted save is private again before it can become the pairing file");
        }
    }

    c->stream.bitrate_kbps = 5000; /* change memory: what comes back must be the file */
    config_host_remove(0);
    bool loaded = config_load();
    expect(loaded && c->input.touch_mode == PAD_TOUCH_CLICK_ONLY && c->input.touch_debug,
           "Click only and the local Touchpad Debug switch survive a settings reload");
    expect(loaded && c->lab.core && c->lab.adaptive && !c->lab.improved && !c->lab.udp_exact && !c->lab.compact &&
               !c->lab.transparent,
           "X2 preferences persist beside the original pairing");
    const config_host_t *r = config_host(0);
    const config_psn_t *p = config_psn_at(0);
    expect(loaded && c->stream.codec == CODEC_H264 && c->stream.height == 720 && c->stream.bitrate_kbps == 23000 &&
               c->stream.custom && !c->input.rumble && !c->input.touchpad && c->session.sleep_on_disconnect &&
               config_host_count() == 1 && r && !strcmp(r->nickname, h.nickname) && !strcmp(r->addr, h.addr) &&
               r->is_ps5 && !memcmp(r->server_mac, h.server_mac, 6) && !memcmp(r->rp_regist_key, h.rp_regist_key, 16) &&
               r->via_psn && !memcmp(r->psn_uid, h.psn_uid, 32) && !memcmp(r->rp_key, h.rp_key, 16) && p->linked &&
               !memcmp(p->account_id, acc, 8) && !strcmp(p->online_id, "tester") &&
               !strcmp(p->access_token, "access=token") && !strcmp(p->refresh_token, "refresh-token") &&
               !strcmp(config_device_uid(), duid),
           "settings, consoles, PSN account and device UID survive save + load");

    stream_settings_t previous = c->stream;
    config_select_stream_preset(PRESET_HIGH, false);
    expect(config_save() && config_load() && config_stream_preset(false) == PRESET_HIGH && c->lab.core &&
               !c->lab.udp_exact && !c->lab.compact && !c->lab.transparent && !c->input.rumble &&
               config_host_count() == 1 && config_psn_count() == 1 && !memcmp(config_host(0)->rp_key, h.rp_key, 16) &&
               !memcmp(config_psn_at(0)->account_id, acc, 8) && !strcmp(config_device_uid(), duid),
           "saving High quality preserves the engine, controller, monitor, PS5 pairing and PSN account");
    c->stream = previous;
    config_reset_lab();
    config_host_t keep = { .addr = "10.0.0.8", .is_ps5 = true };
    expect(config_host_add(&keep) && !config_forget_hosts(0, CONFIG_MAX_HOSTS) && config_host_count() == 2 &&
               config_forget_hosts(0, 0) && config_load() && config_host_count() == 1 && config_host_find(&keep) == 0 &&
               config_psn_count() == 1 && c->stream.bitrate_kbps == 23000 && !strcmp(config_device_uid(), duid),
           "a single entry carrying both routes is forgotten once, preserving the rest of the file");

    const int old_rates[] = { 8000, 15000, 30000 };
    bool unchanged = true;
    for (int i = 0; i < 3; ++i) {
        c->stream = (stream_settings_t){ .codec = CODEC_H265,
                                         .fps = 60,
                                         .width = i ? 1920 : 1280,
                                         .height = i ? 1080 : 720,
                                         .bitrate_kbps = old_rates[i] };
        unchanged = unchanged && config_save() && config_load() && config_stream_preset(false) == PRESET_CUSTOM &&
                    c->stream.bitrate_kbps == old_rates[i] && !c->stream.smooth_ms && !c->stream.custom;
    }
    expect(unchanged, "existing 8/15/30 Mbps profiles retain their exact values and display as Custom");

    /* bad lines, unknown keys and older builds' keys */
    static const char junk[] = "garbage \x01\x02 no equals sign\nstream.bitrate_kbps=lots\nstream.fps=45\n"
                               "host.99.addr=10.0.0.9\nhost.0.server_mac=zz\ninput.cursor_speed=120\n"
                               "input.touchpad=0\ninput.motion=0\n";
    FILE *f = fopen(config_path(), "w");
    fputs(junk, f);
    for (int i = 0; i < 3000; i++) fputc('x', f); /* a line longer than any valid one */
    fputs("\ninput.touch=0\n", f);
    fclose(f);
    expect(config_load() && c->stream.bitrate_kbps == 15000 && !c->stream.smooth_ms && c->stream.fps == 60 &&
               config_stream_preset(false) == PRESET_CUSTOM && config_host_count() == 0 && !c->input.touchpad &&
               !c->session.sleep_on_disconnect,
           "a corrupt file: bad lines and unknown keys are skipped, good ones kept, the rest defaults");
    expect(c->input.touch_mode == PAD_TOUCH_CLICK_ONLY && !c->input.touchpad && !c->input.touch_debug,
           "legacy settings keep touch forwarding off, and debug is opt-in");
    f = fopen(config_path(), "w");
    fputs("input.touch=1\ninput.ignore_taps=1\n", f);
    fclose(f);
    expect(config_load() && c->input.touch_mode == PAD_TOUCH_PRESS && c->input.touchpad,
           "1.0.3 tap protection upgrades to On press with Touchpad still on");
    f = fopen(config_path(), "w");
    fputs("input.touch=1\ninput.ignore_taps=0\n", f);
    fclose(f);
    expect(config_load() && c->input.touch_mode == PAD_TOUCH_NATIVE && c->input.touchpad,
           "an explicit 1.0.3 opt-out preserves all touches");
    f = fopen(config_path(), "w");
    fputs("input.touch=1\ninput.touch_mode=1\n", f);
    fclose(f);
    expect(config_load() && c->input.touch_mode == PAD_TOUCH_SMART, "1.0.4 Swipes upgrades to Smart");
    f = fopen(config_path(), "w");
    fputs("input.touch_mode=99\n", f);
    fclose(f);
    expect(config_load() && c->input.touch_mode == PAD_TOUCH_PRESS, "invalid touch modes default to On press");
    unlink(config_path());
    bool dir_created = mkdir(config_path(), 0700) == 0;
    expect(dir_created && !config_load() && !config_host_count() && !config_psn_count(),
           "a settings path that fails on read is not a successful load");
    if (dir_created) expect(rmdir(config_path()) == 0, "remove the isolated read-error fixture");
    config_load();

    /* a file from before accounts were a list: its one psn.* block becomes account 0, and its pairings
     * are stamped with it, so they keep working */
    static const char legacy[] = "version=1\npsn.linked=1\npsn.account_id=3132333435363738\n"
                                 "psn.online_id=older\npsn.access_token=old-access\npsn.refresh_token=old-refresh\n"
                                 "host.0.nickname=Old PS5\nhost.0.addr=10.0.0.30\nhost.0.is_ps5=1\n"
                                 "host.0.server_mac=020000000031\n"
                                 "host.1.nickname=Old PSN PS5\nhost.1.is_ps5=1\nhost.1.via_psn=1\n"
                                 "host.1.psn_uid=0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    f = fopen(config_path(), "w");
    fputs(legacy, f);
    fclose(f);
    const uint8_t old_id[8] = { 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38 };
    expect(config_load() && config_psn_count() == 1 && !memcmp(config_psn_at(0)->account_id, old_id, 8) &&
               !strcmp(config_psn_at(0)->online_id, "older") && config_host_count() == 2 &&
               !memcmp(config_host(0)->psn_account_id, old_id, 8) &&
               !memcmp(config_host(1)->psn_account_id, old_id, 8) && config_host(1)->via_psn,
           "a single-account file migrates: its account is stored, and its PIN and PSN pairings belong to it");
    unlink(config_path());
    config_load();
}

/* MAC is the identity when both are known; the address is a fallback (DHCP reuses addresses) */
/* tv identity: webOS publishes the model and its release in two flat JSON files; log-only on a TV, so the
 * parsing (and the absent-file path) is what the host can prove */
/* a PS5's haptics stream (3 kHz stereo int16, 30 samples a frame) turned into a rumble level */
static void haptic_frame(uint8_t *buf, int16_t left, int16_t right) {
    for (int i = 0; i < 30; i++) {
        int16_t lr[2] = { (int16_t)(i & 1 ? left : -left), (int16_t)(i & 1 ? right : -right) };
        memcpy(buf + i * 4, lr, sizeof(lr));
    }
}
static void test_haptic(void) {
    haptic_acc_t acc;
    haptic_reset(&acc);
    uint8_t buf[120], level = 0;
    haptic_frame(buf, 8000, 2000);
    bool early = haptic_feed(&acc, buf, sizeof(buf), &level);
    early = haptic_feed(&acc, buf, sizeof(buf), &level) || early;
    bool third = haptic_feed(&acc, buf, sizeof(buf), &level);
    expect(!early && third && level == 62, "three haptics frames make one level, from the louder side (8000 -> 62)");
    for (int i = 0; i < 3; i++) third = haptic_feed(&acc, buf, sizeof(buf), &level);
    expect(!third, "the same level again is not sent twice");
    haptic_frame(buf, 40, 0); /* under chiaki-ng's floor */
    bool off = false;
    for (int i = 0; i < 3; i++) off = haptic_feed(&acc, buf, sizeof(buf), &level) || off;
    expect(off && level == 0, "a frame under the floor is silence, and the motors stop");
    haptic_frame(buf, 100, 100);
    bool weak = false;
    for (int i = 0; i < 3; i++) weak = haptic_feed(&acc, buf, sizeof(buf), &level) || weak;
    expect(weak && level == 2, "a weak haptic still turns the motors (at least 2)");
    haptic_acc_t stale;
    haptic_reset(&stale);
    haptic_frame(buf, 8000, 8000);
    (void)haptic_feed(&stale, buf, sizeof(buf), &level); /* two frames of a batch, then the stream stops */
    (void)haptic_feed(&stale, buf, sizeof(buf), &level);
    haptic_reset(&stale); /* what the idle release does */
    haptic_frame(buf, 100, 100);
    bool fresh = false;
    for (int i = 0; i < 3; i++) fresh = haptic_feed(&stale, buf, sizeof(buf), &level) || fresh;
    expect(fresh && level == 2, "an idle reset drops the partial batch instead of averaging it into the next burst");
    haptic_frame(buf, 32767, 32767);
    bool full = false;
    for (int i = 0; i < 3; i++) full = haptic_feed(&acc, buf, sizeof(buf), &level) || full;
    expect(full && level == 255, "a full-scale haptic is a full rumble");
    expect(!haptic_feed(&acc, buf, 3, &level), "a frame shorter than one stereo sample is ignored");
}

/* the low-battery warning over the stream, on the levels the drivers report: a DualShock 4 on hid-sony
 * walks 30, 20, 10, a DualSense on hid-playstation 25, 15, 5. A warning at 20% and at 10%, then every
 * 2 minutes from 10% down, and again after a charge */
static int batt_run(batt_warn_t *st, const int *pct, int n, uint32_t *now, uint32_t step_ms, int *steps) {
    int shown = 0;
    for (int i = 0; i < n; i++, *now += step_ms) {
        int s = batt_warn_check(st, pct[i], *now);
        if (s) steps[shown++] = s;
    }
    return shown;
}
static void test_batt_warn(void) {
    batt_warn_t st = { 0 };
    uint32_t now = 1000;
    int steps[16];
    /* readings 30 s apart, as the tick polls */
    const int ds4[] = { 30, 20, 20, 10, 10, 10 };
    int n = batt_run(&st, ds4, 6, &now, 30000, steps);
    expect(n == 2 && steps[0] == BATT_LOW && steps[1] == BATT_CRIT,
           "a DualShock 4 (30, 20, 10): a warning at 20% and at 10%, once per step");
    const int ds4_more[] = { 10, 10, 10, 10 }; /* on to 3 minutes after the 10% warning, still at 10% */
    n = batt_run(&st, ds4_more, 4, &now, 30000, steps);
    expect(n == 1 && steps[0] == BATT_CRIT, "... and at 10% the warning comes back every 2 minutes");

    st = (batt_warn_t){ 0 };
    now = 1000;
    const int ds[] = { 25, 15, 15, 5, 5, 5, 5, 5, 5, 5 };
    n = batt_run(&st, ds, 10, &now, 30000, steps);
    expect(n == 3 && steps[0] == BATT_LOW && steps[1] == BATT_CRIT && steps[2] == BATT_CRIT,
           "a DualSense (25, 15, 5): 20% at 15, 10% at 5, then again 2 minutes later");

    st = (batt_warn_t){ 0 };
    expect(batt_warn_check(&st, 80, 0) == 0 && batt_warn_check(&st, 21, 1000) == 0, "no warning above 20%");
    expect(batt_warn_check(&st, 10, 2000) == BATT_CRIT, "a first reading at 10% warns for 10% straight away");
    expect(batt_warn_check(&st, 20, 30000) == 0,
           "a pad that rises from 10% to 20% is not warned for 20% on the way up");
    expect(batt_warn_check(&st, 30, 60000) == 0 && batt_warn_check(&st, 20, 90000) == BATT_LOW,
           "after a charge, 20% warns again");
}

/* a PS5's L2/R2 effect as the DualSense output report; the CRC was checked against zlib */
static void test_dstrigger(void) {
    ds_trigger_t l = { .mode = DS_TRIGGER_OFF }, r = { .mode = 0x21 };
    for (int i = 0; i < DS_TRIGGER_PARAMS; i++) r.param[i] = (uint8_t)(i + 1);
    uint8_t buf[DS_REPORT_MAX];
    size_t n = ds_trigger_report(buf, true, 3, &l, &r, DS_POWER_STRONG);
    expect(n == 78 && buf[0] == 0x31 && buf[1] == 0x30 && buf[2] == 0x10,
           "a Bluetooth trigger report is 0x31, 78 bytes, with the sequence and the 0x10 tag");
    expect(buf[3] == 0x0c && buf[13] == 0x21 && buf[14] == 1 && buf[23] == 10 && buf[24] == DS_TRIGGER_OFF,
           "it sets only the trigger flags, the right effect at 10 and the left at 21");
    uint32_t crc = (uint32_t)buf[74] | (uint32_t)buf[75] << 8 | (uint32_t)buf[76] << 16 | (uint32_t)buf[77] << 24;
    expect(buf[4] == 0x40 && buf[3 + 36] == DS_POWER_STRONG,
           "it sets the power flag and the console's trigger intensity (Strong) in byte 36 of the common part");
    expect(crc == 0x69adfc60u, "its CRC32 is seeded with 0xA2 and covers the first 74 bytes");
    (void)ds_trigger_report(buf, true, 3, &l, &r, DS_POWER_WEAK);
    expect(buf[3 + 36] == 0x90, "Weak is 0x90 there, as chiaki-ng sends it");
    (void)ds_trigger_report(buf, true, 19, &l, &r, DS_POWER_STRONG);
    expect(buf[1] == 0x30, "the sequence wraps at 16");
    n = ds_trigger_report(buf, false, 3, &l, &r, DS_POWER_STRONG);
    expect(n == 48 && buf[0] == 0x02 && buf[1] == 0x0c && buf[11] == 0x21 && buf[22] == DS_TRIGGER_OFF,
           "a USB trigger report is 0x02, 48 bytes, without a sequence or CRC");
    (void)ds_trigger_report(buf, false, 3, &l, &r, DS_POWER_MEDIUM);
    expect(buf[2] == 0x40 && buf[1 + 36] == 0x60, "... with the same power byte (Medium 0x60)");
}

static void test_tv_identity(void) {
    char dir[600], missing[600];
    snprintf(dir, sizeof(dir), "%s/tv", g_config_dir);
    snprintf(missing, sizeof(missing), "%s/no-such-dir", g_config_dir);
    mkpath(dir);
    char path[700];
    snprintf(path, sizeof(path), "%s/device_info.json", dir);
    FILE *f = fopen(path, "wb");
    expect(f != NULL, "the TV identity fixture is written");
    if (f) {
        fputs("{\n    \"board_type\": \"LM21A_DVB\",\n    \"product_id\": \"50UP75003LF\"\n}\n", f);
        fclose(f);
    }
    snprintf(path, sizeof(path), "%s/os_info.json", dir);
    f = fopen(path, "wb");
    if (f) {
        fputs("{\"webos_release_codename\": \"kisscurl-koli\", \"core_os_release\": \"6.5.3-47\", "
              "\"webos_name\": \"webOS TV Lite\", \"webos_release\": \"6.5.3\"}\n",
              f);
        fclose(f);
    }
    tv_identity_t id;
    tv_identity_read(dir, &id);
    expect(!strcmp(id.model, "50UP75003LF") && !strcmp(id.board, "LM21A_DVB") && !strcmp(id.os, "webOS TV Lite") &&
               !strcmp(id.release, "6.5.3"),
           "the TV identity comes from webOS's device_info.json and os_info.json, by exact key");
    tv_identity_read(missing, &id);
    expect(!id.model[0] && !id.board[0] && !id.os[0] && !id.release[0], "no files, no identity: every field is empty");
}

static void test_host_identity(void) {
    config_host_t a = { .addr = "10.0.0.20", .server_mac = { 0x02, 0, 0, 0, 0, 0x0a } };
    config_host_t b = { .addr = "10.0.0.20", .server_mac = { 0x02, 0, 0, 0, 0, 0x0b } };
    expect(config_host_add(&a) && config_host_add(&b) && config_host_count() == 2,
           "two consoles with different MACs at the same address are both kept");
    config_host_t b2 = b;
    snprintf(b2.addr, sizeof(b2.addr), "%s", "10.0.0.99");
    expect(config_host_update(1, &b2) && config_host_count() == 2 && !strcmp(config_host(1)->addr, "10.0.0.99"),
           "a known MAC updates the console in place when its address changes");
    config_host_remove(1);
    config_host_remove(0);

    /* a console is paired per PSN account: the same console at one address under two accounts is
     * two entries, and the same account and MAC is still the same entry */
    const uint8_t acc_a[8] = { 1, 1, 1, 1, 1, 1, 1, 1 }, acc_b[8] = { 2, 2, 2, 2, 2, 2, 2, 2 };
    config_host_t pa = { .addr = "10.0.0.21" }, pb = pa, pa2 = pa;
    memcpy(pa.psn_account_id, acc_a, 8);
    memcpy(pb.psn_account_id, acc_b, 8);
    memcpy(pa2.psn_account_id, acc_a, 8);
    expect(config_host_add(&pa) && config_host_add(&pb) && config_host_count() == 2 && config_host_find(&pa2) == 0,
           "the same console under two PSN accounts is two pairings");
    while (config_host_count()) config_host_remove(0);
}

/* a manually entered account id persists without marking the PSN account linked */
static void test_psn_account_id(void) {
    const uint8_t id[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    config_psn_add_id(id);
    expect(config_psn_count() > 0 && !config_psn_at(0)->linked && !strcmp(config_psn_at(0)->online_id, "PSN 1122"),
           "a manual account ID is not a PSN link, and gets a label of its own");
    expect(config_save(), "saving a manual account ID writes the file");
    config_psn_remove(0);
    expect(config_load() && config_psn_count() > 0 && !config_psn_at(0)->linked &&
               !memcmp(config_psn_at(0)->account_id, id, 8),
           "a manual account ID survives save + load");
    /* signing out keeps a PIN pairing's account stamp: signing in again rejoins it, and re-pairing
     * updates that entry instead of adding another */
    const uint8_t kept[8] = { 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48 };
    int k = config_psn_add_id(kept);
    config_host_t ph = { .addr = "10.0.0.40", .server_mac = { 0x02, 0, 0, 0, 0, 0x40 } };
    memcpy(ph.psn_account_id, kept, 8);
    expect(k >= 0 && config_host_add(&ph), "a PIN pairing is stored with its account");
    config_psn_remove(k);
    expect(config_host_count() == 1 && !memcmp(config_host(0)->psn_account_id, kept, 8),
           "signing out keeps the pairing and its account stamp");
    expect(config_psn_add_id(kept) >= 0, "signing in again stores that account next to the others");
    config_host_t again = ph;
    expect(config_host_find(&again) == 0, "re-pairing the console updates the same entry, not a second one");
    config_host_remove(0);
    while (config_psn_count()) config_psn_remove(0);
    config_save();

    /* several accounts keep their place and their ids */
    const uint8_t id2[8] = { 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28 };
    config_psn_add_id(id); /* the account the block above cleared */
    config_psn_add_id(id2);
    expect(config_psn_count() == 2 && config_save(), "a second account is stored next to the first");
    config_psn_remove(0);
    expect(config_load() && config_psn_count() == 2 && !memcmp(config_psn_at(0)->account_id, id, 8) &&
               !memcmp(config_psn_at(1)->account_id, id2, 8),
           "linked accounts keep their order and ids across save + load");
    while (config_psn_count()) config_psn_remove(0);
    /* two pairings of one console under two accounts, both signed out: the stamps keep them apart */
    uint8_t two_a[8] = { 0x71, 0, 0, 0, 0, 0, 0, 1 }, two_b[8] = { 0x72, 0, 0, 0, 0, 0, 0, 2 };
    int ia = config_psn_add_id(two_a), ib = config_psn_add_id(two_b);
    config_host_t ha = { .addr = "10.0.0.50", .server_mac = { 0x02, 0, 0, 0, 0, 0x50 } }, hb = ha;
    memcpy(ha.psn_account_id, two_a, 8);
    memcpy(hb.psn_account_id, two_b, 8);
    expect(ia >= 0 && ib >= 0 && config_host_add(&ha) && config_host_add(&hb),
           "one console is paired for two accounts");
    config_psn_remove(ib);
    config_psn_remove(ia);
    expect(config_host_count() == 2 && config_save(), "signing both out keeps both pairings");
    config_psn_remove(0); /* whatever is left */
    while (config_host_count()) config_host_remove(0);
    expect(config_load() && config_host_count() == 2 && !memcmp(config_host(0)->psn_account_id, two_a, 8) &&
               !memcmp(config_host(1)->psn_account_id, two_b, 8),
           "their different stamps keep them apart across a reload");
    while (config_host_count()) config_host_remove(0);
    while (config_psn_count()) config_psn_remove(0);
    config_save();

    /* four linked accounts are the most the panel holds */
    uint8_t cap[4][8];
    int made = 0;
    for (int i = 0; i < 4; i++) {
        cap[i][0] = 0x50;
        cap[i][7] = (uint8_t)(i + 1);
        if (config_psn_add_id(cap[i]) >= 0) made++;
    }
    uint8_t fifth[8] = { 0x60, 1, 2, 3, 4, 5, 6, 7 };
    expect(made == 4 && config_psn_add_id(fifth) < 0 && config_psn_count() == 4,
           "four PSN accounts are the most: a fifth is refused");
    while (config_psn_count()) config_psn_remove(0);
    config_save();
    unlink(config_path());
    config_load();
}

/* media/feeder.c: buffers reach the worker in order, and a full queue refuses instead of blocking */
static SDL_sem *g_feed_gate;
static SDL_atomic_t g_feed_n;
static int g_feed_seen[8];

static void feed_cb(int tag, uint8_t *data, size_t len, uint32_t pushed_ms, void *user) {
    (void)user;
    (void)pushed_ms;
    SDL_SemWait(g_feed_gate); /* held: the worker stalls like a busy decoder */
    int n = SDL_AtomicGet(&g_feed_n), v = -1;
    if (len == sizeof(v)) memcpy(&v, data, sizeof(v));
    if (n < 8) g_feed_seen[n] = v * 10 + tag;
    SDL_AtomicSet(&g_feed_n, n + 1);
}

static void test_feeder(void) {
    g_feed_gate = SDL_CreateSemaphore(0);
    feeder_t *f = feeder_start("test-feeder", 3, feed_cb, NULL);
    expect(f != NULL, "a feeder starts its worker thread");
    int accepted = 0;
    for (int i = 0; i < 6; i++) accepted += feeder_push(f, i % 2, &i, sizeof(i));
    expect(accepted == 3, "a full feeder refuses buffers instead of blocking the caller");
    for (int i = 0; i < 3; i++) SDL_SemPost(g_feed_gate);
    for (int t = 0; t < 200 && SDL_AtomicGet(&g_feed_n) < 3; t++) SDL_Delay(5);
    expect(SDL_AtomicGet(&g_feed_n) == 3 && g_feed_seen[0] == 0 && g_feed_seen[1] == 11 && g_feed_seen[2] == 20,
           "the feeder delivers copies in push order on its own thread");
    feeder_stats_t st;
    feeder_stats(f, &st, true);
    expect(st.pushed == 3 && st.dropped == 3 && st.depth_max == 3, "feeder stats count pushes, drops and depth");
    feeder_stats_t after;
    feeder_stats(f, &after, false);
    expect(st.capacity_bytes > 0 && after.capacity_bytes == st.capacity_bytes && !after.dropped && !after.pushed,
           "feeder measurement reset retains allocated slot capacity");
    feeder_stop(f);
    SDL_DestroySemaphore(g_feed_gate);
}

/* media/pacer.c: 60 fps that stalls 115 ms every 500 ms (what the TV's Wi-Fi did) plays out
 * evenly once the delay covers the stall, and the delay shrinks to about the stall */
static void test_pacer(void) {
    const double T = 1000.0 / 60;
    pacer_t p;
    pacer_reset(&p);
    double prev = 0, worst_step = 0, best_step = 1e9;
    unsigned restarts_settled = 0;
    for (int i = 0; i < 60 * 60; i++) {
        double sent = i * T, arrival = sent;
        double phase = sent - 500.0 * (int)(sent / 500.0);
        if (phase < 115) arrival = sent - phase + 115; /* held back by the stall, then a burst */
        double due = pacer_schedule(&p, arrival, T, 200);
        if (i >= 60 * 40) { /* settled: the last 20 s */
            double step = due - prev;
            if (step > worst_step) worst_step = step;
            if (step < best_step) best_step = step;
            if (i == 60 * 40) restarts_settled = p.restarts;
        }
        prev = due;
    }
    expect(worst_step < T * 1.05 && best_step > T * 0.95 && p.restarts == restarts_settled,
           "smoothing plays a stalling 60 fps stream at an even cadence");
    expect(p.delay_ms > 115 && p.delay_ms < 160, "smoothing shrinks its delay to about the stall");
    unsigned before = p.restarts;
    pacer_schedule(&p, prev + 400, T, 200); /* a stall longer than the delay */
    expect(p.restarts == before + 1, "a stall longer than the delay restarts the cadence");
    for (int auto_mode = 0; auto_mode < 2; ++auto_mode) {
        pacer_t legacy = { 0 }, adaptive = { 0 };
        double last = 0, peak = 0, now = 1000;
        for (int i = 0; i < 420; ++i) {
            now += i >= 60 && i < 360 ? 2 * T : T;
            double stamp = floor(now + 0.5);
            pacer_schedule_x2(&legacy, stamp, T, 100, true, auto_mode);
            double due = pacer_schedule_ex(&adaptive, stamp, T, 100, true, auto_mode, true);
            if (last > 0 && due - last > peak) peak = due - last;
            last = due;
        }
        printf("60-30-60 auto=%d resets=%u -> %u peak=%.2f ms\n", auto_mode, legacy.restarts, adaptive.restarts, peak);
        expect(peak < 45 && !adaptive.slow_gaps && adaptive.restarts < legacy.restarts,
               "variable cadence handles a steady lower rate and recovers at 60 fps");
        pacer_schedule_ex(&adaptive, now + 400, T, 100, true, auto_mode, true);
        pacer_schedule_ex(&adaptive, now + 400, T, 100, true, auto_mode, true);
        expect(!adaptive.slow_gaps, "a stall followed by a burst is not a lower frame rate");
    }
}

static const unsigned char k_avatar_png[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xb6, 0x0d, 0x24, 0x00, 0x00, 0x00, 0x12, 0x49,
    0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0xf0, 0x1f, 0x84, 0x19, 0xa0, 0xf4, 0x7f, 0x00, 0x43, 0xce,
    0x07, 0xf9, 0xfa, 0x81, 0x4a, 0xfd, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82
}; /* a 2 x 2 PNG, red on top, blue below */

/* the 2 x 2 PNG (its first n bytes) where the account's picture is kept, written as net/avatar.c
 * writes one: a new file renamed over the old */
static void put_avatar_bytes(const uint8_t id[8], const unsigned char *png, size_t n) {
    char path[600], tmp[620];
    avatar_path(id, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fwrite(png, 1, n, f);
    fclose(f);
    rename(tmp, path);
}

static void put_avatar(const uint8_t id[8], size_t n) { put_avatar_bytes(id, k_avatar_png, n); }

/* a 2 x 2 PNG of one colour, transparent parts as asked: the disc rule's edge cases */
static size_t avatar_png(unsigned char *out, size_t cap, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    unsigned char px[16];
    for (int i = 0; i < 4; i++) {
        px[i * 4] = r;
        px[i * 4 + 1] = g;
        px[i * 4 + 2] = b;
        px[i * 4 + 3] = a;
    }
    unsigned char *png = NULL;
    size_t len = 0;
    if (lodepng_encode32(&png, &len, px, 2, 2) != 0 || len > cap) {
        free(png);
        return 0;
    }
    memcpy(out, png, len);
    free(png);
    return len;
}

/* the avatar pictures ctl_avatar_set() put in round avatars under o, whether each one's initials (its
 * other children) are hidden, and whether each is drawn as it is, inside its circle (not zoomed) */
static int count_avatars(lv_obj_t *o, bool *initials_shown, bool *zoomed) {
    int n = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_check_type(c, &lv_img_class) && lv_obj_get_user_data(c) == CTL_AVATAR_TAG) {
            n++;
            for (uint32_t k = 0; k < lv_obj_get_child_cnt(o); k++) {
                lv_obj_t *sib = lv_obj_get_child(o, (int32_t)k);
                if (sib != c && !lv_obj_has_flag(sib, LV_OBJ_FLAG_HIDDEN)) *initials_shown = true;
            }
            const lv_img_dsc_t *d = lv_img_get_src(c);
            if (lv_img_get_zoom(c) != LV_IMG_ZOOM_NONE || !d || d->header.w > (uint32_t)lv_obj_get_width(o) ||
                d->header.h > (uint32_t)lv_obj_get_height(o))
                *zoomed = true;
        } else n += count_avatars(c, initials_shown, zoomed);
    }
    return n;
}

/* a round object of that side (an avatar's container, with or without a picture): the disc the UI painted */
static lv_obj_t *find_circle(lv_obj_t *o, lv_coord_t side) {
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_get_style_radius(c, 0) == LV_RADIUS_CIRCLE && lv_obj_get_width(c) == side &&
            lv_obj_get_height(c) == side)
            return c;
        lv_obj_t *found = find_circle(c, side);
        if (found) return found;
    }
    return NULL;
}
static uint32_t avatar_disc(lv_obj_t *circle) { return lv_color_to32(lv_obj_get_style_bg_color(circle, 0)); }

/* net/avatar.c keeps each account's picture next to hotaru.conf and moves its generation on when one
 * arrives or goes; ui/art.c decodes a picture once for every round avatar: a kept picture shows
 * without the network, a broken one leaves the initials, and signing out deletes it */
static void test_avatar(void) {
    const uint8_t kept[8] = { 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8 };
    const uint8_t broken[8] = { 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8 };
    const uint8_t none[8] = { 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8 };
    static const lv_coord_t sides[] = { ART_AVATAR_TILE, ART_AVATAR_TOPBAR, ART_AVATAR_ROW, ART_AVATAR_SUMMARY };
    char path[600], want[600];
    avatar_path(kept, path, sizeof(path));
    snprintf(want, sizeof(want), "%s/avatar-a1a2a3a4a5a6a7a8.png", g_config_dir);
    expect(!strcmp(path, want), "an account's picture is kept next to hotaru.conf, named by its account id");
    put_avatar(kept, sizeof(k_avatar_png));
    put_avatar(broken, 20); /* cut short */
    /* the picture is made at 66% of its circle, so the whole square fits inside without its corners cut */
    lv_coord_t fit_tile = (lv_coord_t)lroundf(ART_AVATAR_TILE * 0.66f);
    const art_avatar_t *av = art_avatar(kept, ART_AVATAR_TILE);
    const lv_img_dsc_t *img = av ? av->img : NULL;
    const uint8_t *px = img ? img->data : NULL;
    size_t low = img ? ((size_t)img->header.h - 1) * img->header.w * 4 : 0; /* the bottom-left pixel */
    expect(img && px && img->header.w == (uint32_t)fit_tile && img->header.h == (uint32_t)fit_tile && px[2] == 0xff &&
               px[0] == 0 && px[3] == 0xff && px[low] == 0xff && px[low + 2] == 0,
           "a kept avatar shows without the network, fitted inside its circle (LVGL's B, G, R, A: red on top, blue "
           "below)");
    bool each = true;
    for (size_t k = 0; k < sizeof(sides) / sizeof(sides[0]); k++) {
        const art_avatar_t *d = art_avatar(kept, sides[k]);
        lv_coord_t fit = (lv_coord_t)lroundf(sides[k] * 0.66f);
        each = each && d && d->img->header.w == (uint32_t)fit && d->img->header.h == (uint32_t)fit;
    }
    /* the last side asked for was the summary, so this still reads the tile's if results do not alias */
    expect(av && av->img->header.w == (uint32_t)fit_tile,
           "asking for the other sides leaves an avatar's picture alone");
    expect(each && art_avatar(kept, ART_AVATAR_TILE) == av && !art_avatar(kept, ART_AVATAR_TILE + 1),
           "the picture is scaled once to each round avatar's side, and to no other");
    expect(av && av->disc_top == 0x570057 && av->disc_bottom == 0x2e002e,
           "the disc takes the picture's colour (red and blue average to violet), in the theme's dark range");

    /* the disc rule's edges: no hue stays neutral, a fully transparent picture keeps the initials' blue */
    static const uint8_t grey[8] = { 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98 };
    static const uint8_t black[8] = { 0xa1, 0x0b, 0, 0, 0, 0, 0, 1 };
    static const uint8_t clear[8] = { 0xa2, 0x0c, 0, 0, 0, 0, 0, 2 };
    unsigned char enc[4096];
    size_t gl = avatar_png(enc, sizeof(enc), 0x80, 0x80, 0x80, 0xff);
    put_avatar_bytes(grey, enc, gl);
    size_t bl = avatar_png(enc, sizeof(enc), 0, 0, 0, 0xff);
    put_avatar_bytes(black, enc, bl);
    size_t cl = avatar_png(enc, sizeof(enc), 0x20, 0x40, 0x90, 0x00);
    put_avatar_bytes(clear, enc, cl);
    const art_avatar_t *ga = gl ? art_avatar(grey, ART_AVATAR_TILE) : NULL;
    const art_avatar_t *ba = bl ? art_avatar(black, ART_AVATAR_TILE) : NULL;
    const art_avatar_t *ca = cl ? art_avatar(clear, ART_AVATAR_TILE) : NULL;
    expect(ga && ba && ca && ga->disc_top == 0x575757 && ga->disc_bottom == 0x2e2e2e && ba->disc_top == 0x575757 &&
               ca->disc_top == COL_PSN && ca->disc_bottom == COL_PSN_DEEP,
           "a grey or black picture gets a neutral dark disc; a transparent one keeps the initials' blue");
    expect(!art_avatar(broken, ART_AVATAR_TILE) && !art_avatar(none, ART_AVATAR_TILE),
           "a broken or missing picture leaves the initials");

    /* an arrival and a sign-out move the generation on: the UI decodes again only what changed */
    unsigned gen = avatar_generation();
    int at = config_psn_add_id(kept); /* signed in: its arrival is kept */
    avatar_fetch(kept, "token");      /* without libcurl: the kept file arrives as a fetched one would */
    bool arrived = avatar_poll();
    expect(at >= 0 && arrived && avatar_generation() == gen + 1 && art_avatar(kept, ART_AVATAR_TILE) == av,
           "an arriving avatar moves the generation on, and the same picture is not decoded again");
    put_avatar(kept, sizeof(k_avatar_png)); /* a new picture */
    avatar_fetch(kept, "token");
    avatar_poll();
    const art_avatar_t *again = art_avatar(kept, ART_AVATAR_TILE);
    expect(again && again != av && avatar_generation() == gen + 2, "a new picture for the account is decoded again");
    config_psn_remove(at);
    avatar_forget(kept);
    expect(avatar_generation() == gen + 3 && !art_avatar(kept, ART_AVATAR_TILE) && access(path, F_OK) != 0,
           "signing out deletes the account's picture and moves the generation on: the UI drops it");

    /* a picture that arrives for an account signed out meanwhile is dropped with its file */
    char late[600];
    avatar_path(none, late, sizeof(late));
    put_avatar(none, sizeof(k_avatar_png));
    gen = avatar_generation();
    avatar_fetch(none, "token");
    expect(config_psn_find(none) < 0 && !avatar_poll() && access(late, F_OK) != 0 && avatar_generation() == gen,
           "an avatar that arrives after its account signed out is dropped with its file, the UI left as it is");

    /* the cache has no fixed size: more accounts than the app holds, one after another, all get a picture */
    int got = 0;
    for (int i = 0; i < 12; i++) {
        uint8_t id[8] = { 0xd0, (uint8_t)i, 0, 0, 0, 0, 0, 0 };
        put_avatar(id, sizeof(k_avatar_png));
        if (art_avatar(id, ART_AVATAR_ROW)) got++;
        avatar_forget(id);
    }
    expect(got == 12, "a signed-out account's picture makes room for the next one");
}

/* net/update.c: the latest release's tag (vMAJOR.MINOR) against the installed version (three numbers) */
static void test_update_versions(void) {
    expect(update_newer("v0.3", "0.2.0") && update_newer("v1.0", "0.9.0") && update_newer("0.2.1", "0.2.0") &&
               update_newer("v0.10", "0.9.0"),
           "a higher release is newer, part by part as numbers (the v is optional, a missing part is 0)");
    expect(!update_newer("v0.2", "0.2.0") && !update_newer("v0.1", "0.2.0"), "the same or a lower release is not");
    expect(!update_newer("v0.2", "0.2.57") && update_newer("v0.3", "0.2.57"),
           "a prerelease build (<base>.<run>) is newer than its base release, not the release after it");
    expect(!update_newer("nightly", "0.2.0") && !update_newer("", "0.2.0") && !update_newer(NULL, "0.2.0"),
           "a tag that is no version is never newer");
}

/* Use independent expectations for the video grid and the timing choices inside
 * each group. Off and Auto both store zero, but only Off bypasses the pacer. */
static int bench_expected_count(bench_mode_t mode) {
    switch (mode) {
        case BENCH_MODE_LATENCY: return 2;
        case BENCH_MODE_QUICK: return 10;
        case BENCH_MODE_FULL: return 80;
        case BENCH_MODE_EXTENDED: return 144;
        case BENCH_MODE_PRESET: return 6;
        case BENCH_MODE_REPEAT: return 18;
        default: return 0;
    }
}

static bool bench_matrix(bench_mode_t mode, const bench_row_t *actual) {
    static const struct {
        int limit;
        bool adaptive, improved;
    } timing[] = { { 0, false, false },  { 100, false, false }, { 100, false, true },
                   { 0, true, false },   { 0, true, true },     { 150, false, false },
                   { 150, false, true }, { 200, false, false }, { 200, false, true } };
    int count = bench_expected_count(mode);
    if (!count || count > BENCH_COUNT || bench_mode_count(mode) != count) return false;
    bool preset = mode == BENCH_MODE_PRESET || mode == BENCH_MODE_REPEAT;
    bool single = mode == BENCH_MODE_LATENCY || mode == BENCH_MODE_QUICK;
    int stride = single || preset ? count : count / 8;
    unsigned seen = 0, group = 0;
    for (int i = 0; i < count; ++i) {
        bench_row_t generated;
        if (!actual) bench_mode_profile(i, mode, &generated);
        const bench_row_t *r = actual ? &actual[i] : &generated;
        const stream_settings_t *v = &r->stream;
        bool hd = v->height == 1080;
        if ((v->codec != CODEC_H264 && v->codec != CODEC_H265) || v->hdr || v->fps != 60 || (!hd && v->height != 720) ||
            v->width != (hd ? 1920 : 1280) || (v->bitrate_kbps != 10000 && v->bitrate_kbps != 20000))
            return false;
        if (preset) {
            /* Rotate the first preset each pass, with Core first on pass two only. */
            int pass = i / 6, choice = (i % 6 / 2 + pass) % 3;
            if (hd != (choice != 0) || v->codec != (hd ? CODEC_H265 : CODEC_H264) ||
                v->bitrate_kbps != (choice == 2 ? 20000 : 10000) || !r->improved || r->adaptive ||
                v->smooth_ms != 100 || r->core != ((i % 2 != 0) != (pass == 1)))
                return false;
            continue;
        }
        int pair = (i % stride) / 2;
        if (v->smooth_ms != timing[pair].limit || r->adaptive != timing[pair].adaptive ||
            r->improved != timing[pair].improved || r->core != (i % 2 != 0))
            return false;
        unsigned code = 4 * (v->codec == CODEC_H265) + 2 * hd + (v->bitrate_kbps == 20000);
        if (i % stride == 0) {
            if (seen & (1u << code)) return false;
            seen |= 1u << code;
            group = code;
        } else if (code != group) return false;
    }
    return preset || seen == (single ? 0x80u : 0xffu);
}

/* Advance only the scheduler between key/tap/shot calls. Rendering every 5 ms of a
 * two-hour simulated test would obscure the boundary conditions and waste CPU. */
static void bench_advance(Uint32 ms) {
    g_now += ms;
    app_tick();
    ui_bench_tick();
}

static bool bench_sticks(int left, int right) {
    const session_pad_t *p = session_last_pad();
    return p && p->left_x == left && p->right_x == right && !p->left_y && !p->right_y && !p->buttons && !p->l2 &&
           !p->r2 && !p->touch_down && !p->touch2_down && !p->motion;
}

/* Preserve the right stick's periodic refresh even when the comparison
 * jumps between UI events. Fault injection still uses bench_advance. */
static void bench_play(Uint32 ms) {
    while (bench_pan_enabled() && ms > 50) {
        bench_advance(50);
        ms -= 50;
    }
    bench_advance(ms);
}

static bool bench_cycle(bool move, bool pan) {
    static const struct {
        Uint32 step;
        int x;
    } edges[] = { { 499, 0 }, { 1, -16384 }, { 1999, -16384 }, { 1, 0 },
                  { 499, 0 }, { 1, 16384 },  { 1999, 16384 },  { 1, 0 } };
    bool ok = bench_sticks(0, pan ? 26214 : 0);
    for (size_t i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i) {
        bench_play(edges[i].step);
        int x = edges[i].x;
        ok = bench_sticks(move ? x : 0, pan ? 26214 : 0) && ok;
    }
    return ok;
}

static bool bench_local(const char *address) {
    const config_host_t *h = session_active_host();
    return h && !strcmp(h->addr, address) && !h->via_psn && !app_conn_over_psn() && !app_conn_fallback() &&
           !app_psn_offer() && !app_lan_retry_pending();
}

static void bench_shot(const char *name) {
    shot(name);
    overflow_check(lv_layer_top());
    rings_fit(lv_layer_top());
}

/* Use the same Back edges as main.c. Repeats must neither restart the clock
 * nor step out of the results that replace the progress strip. */
static void bench_hold_back(void) {
    ui_bench_remote_back(true, false);
    bench_advance(600);
    ui_bench_remote_back(true, true);
    bench_advance(599);
    expect(app_bench_running(), "Back still needs one millisecond after 1199 ms");
    bench_advance(1);
    expect(!app_bench_running(), "the original Back press cancels after 1200 ms despite key repeat");
    bool captured = ui_bench_remote_back(true, true);
    bool released = ui_bench_remote_back(false, false);
    expect(captured && released && !ui_bench_remote_back(true, false),
           "the results absorb the held key's tail but allow the next Back press");
}

static void bench_hold_touch(void) {
    tap(1660, 945);
    expect(app_bench_running(), "a short tap on Hold to cancel keeps the test running");
    contact(SDL_FINGERDOWN, 1660, 945, 1);
    bench_advance(550);
    contact(SDL_FINGERMOTION, 900, 945, 1);
    bench_advance(700);
    contact(SDL_FINGERUP, 900, 945, 1);
    expect(app_bench_running(), "dragging away disarms a pending hold");
    contact(SDL_FINGERDOWN, 1660, 945, 1);
    bench_advance(1199);
    expect(app_bench_running(), "a fresh touch starts its own 1200 ms timer");
    bench_advance(1);
    expect(!app_bench_running(), "holding Cancel for 1200 ms ends the test before finger release");
    contact(SDL_FINGERUP, 1660, 945, 1);
}

/* The same simulated evdev pad used in normal gameplay reaches the session.
 * Read the last submitted pad, not the raw controller cache. */
static void test_bench_manual(void) {
    const bench_state_t *s = app_bench_state();
    tap(500, 275); /* Quick, with both automatic movements enabled */
    tap(500, 660);
    tap(1370, 660);
    ui_bench_tap(280, 970);
    bench_advance(3000);
    Uint32 warm = g_now;
    pad_ev(EV_KEY, 0x131, 1); /* Cross */
    pad_ev(EV_ABS, ABS_X, 255);
    pad_ev(EV_ABS, ABS_Y, 0);
    pad_ev(EV_ABS, ABS_Z, 0);
    pad_ev(EV_ABS, ABS_RZ, 255);
    pump(80);
    const session_pad_t *pad = session_last_pad();
    expect(s->phase == BENCH_WARM && input_streaming() && pad->buttons == SESSION_PAD_BTN_CROSS &&
               pad->left_x > 30000 && pad->left_y < -30000 && pad->right_x < -30000 && pad->right_y > 30000,
           "Cross and both physical sticks control the console during warm-up");
    pad_ev(EV_KEY, 0x131, 0);
    pad_ev(EV_ABS, ABS_X, 128);
    pad_ev(EV_ABS, ABS_Y, 128);
    pad_ev(EV_ABS, ABS_Z, 128);
    pad_ev(EV_ABS, ABS_RZ, 128);
    pump(80);
    expect(bench_sticks(0, 0), "releasing the controls returns to neutral before automatic movement starts");
    bench_advance(10000 - (g_now - warm));
    Uint32 measure = g_now;
    bench_play(500);
    expect(s->phase == BENCH_MEASURE && bench_sticks(-16384, 26214), "Move and Pan start on schedule");
    pad_ev(EV_ABS, ABS_Z, 0);
    pad_ev(EV_KEY, 0x131, 1);
    pump(100);
    pad = session_last_pad();
    expect(pad->left_x == -16384 && pad->right_x < -30000 && pad->buttons == SESSION_PAD_BTN_CROSS,
           "manual camera control overrides Pan alone and still passes Cross");
    unsigned right, left, next_right, next_left;
    bench_pan_elapsed(&right, &left);
    pump(600); /* exceed the automatic sweep's 500 ms timing tolerance */
    bench_pan_elapsed(&next_right, &next_left);
    expect(right >= 500 && right == next_right && !left && !next_left,
           "neither the interrupted Pan nor a manual turn contributes automatic movement time");
    pad_ev(EV_KEY, 0x131, 0);
    pad_ev(EV_ABS, ABS_Z, 128);
    pad_ev(EV_ABS, ABS_X, 255);
    pump(100);
    pad = session_last_pad();
    expect(pad->left_x > 30000 && pad->right_x == 26214 && !pad->buttons,
           "centring the right stick restores Pan while the left stick overrides Move");
    pad_ev(EV_ABS, ABS_X, 128);
    pump(100);
    expect(bench_sticks(-16384, 26214), "releasing both sticks restores the original movement timeline");
    pad_ev(EV_KEY, 0x132, 1); /* Circle */
    pump(100);
    bool withheld = !(session_last_pad()->buttons & SESSION_PAD_BTN_CIRCLE);
    pad_ev(EV_KEY, 0x132, 0);
    pump(20);
    bool pulse = (session_last_pad()->buttons & SESSION_PAD_BTN_CIRCLE) != 0;
    pump(100);
    expect(withheld && pulse && app_bench_running() && bench_sticks(-16384, 26214),
           "a short Circle reaches the game on release and clears without cancelling");
    bench_play(30000 - (g_now - measure));
    const bench_row_t *first = &s->row[0];
    expect(s->phase == BENCH_PAUSE && s->passed == 1 && first->manual_override && first->right_ms < 14500 &&
               first->left_ms >= 14500 && first->pan_interruptions && bench_sticks(0, 0),
           "a player takeover is marked without failing an otherwise healthy measurement");
    bench_advance(BENCH_PAUSE_MS);
    bench_advance(3000);
    bench_advance(10000);
    expect(s->phase == BENCH_MEASURE && s->index == 1 && !s->row[1].manual_override && bench_sticks(0, 26214),
           "the next engine starts a fresh sweep with no carried-over player input");
    pad_ev(EV_KEY, 0x132, 1);
    input_tick();
    bench_advance(0);
    bench_advance(1199);
    expect(app_bench_running() && !(session_last_pad()->buttons & SESSION_PAD_BTN_CIRCLE),
           "holding Circle keeps the button out of the game before cancellation");
    bench_advance(1);
    expect(!app_bench_running(), "Circle cancels at 1200 ms without waiting for release");
    pad_ev(EV_KEY, 0x132, 0);
    pump(100);
    expect(s->phase == BENCH_END && !input_streaming() && bench_sticks(0, 0) && !session_active_host() &&
               s->row[1].result == BENCH_CANCELLED && find_visible_part(lv_layer_top(), "Comparison incomplete"),
           "holding Circle for 1200 ms releases all input and leaves the results open");
    tap(980, 970);
    expect(find_visible_text(lv_layer_top(), "Manual override") &&
               find_visible_part(lv_layer_top(), "Leave both sticks centred"),
           "Motion details explains how to avoid a manual override on the next sweep");
    bench_shot("lab-bench-manual");
    tap(690, 970);
    expect(find_visible_text(lv_layer_top(), "1M") && find_visible_text(lv_layer_top(), "2*"),
           "Run metrics distinguishes a completed manual takeover from a cancelled run");
    key(SDLK_ESCAPE);
    tap(1695, 970);
}

/* No manual reconnects. The scheduler owns every session from the first Start to the results. */
static void bench_complete(bench_mode_t mode, const config_t *saved) {
    const bench_state_t *s = app_bench_state();
    int count = bench_expected_count(mode);
    bool sticks = mode == BENCH_MODE_QUICK;
    bool ok = s->mode == mode && s->count == count && bench_matrix(mode, s->row);
    for (int i = 0; i < count && ok; ++i) {
        const bench_row_t *r = &s->row[i];
        bool off = !r->adaptive && r->stream.smooth_ms == 0;
        ok = s->index == i && s->done == i && s->phase == BENCH_CONNECT && bench_local("192.0.2.55") &&
             app_conn_state() == CONN_CONNECTING && bench_sticks(0, 0);
        bench_advance(3000);
        ok = ok && s->phase == BENCH_WARM && app_conn_state() == CONN_STREAMING && input_streaming() &&
             !session_sleep() && bench_sticks(0, 0);
        bench_advance(5000);
        ok = ok && s->phase == BENCH_WARM && !r->windows && bench_sticks(0, 0);
        bench_advance(5000);
        ok = ok && s->phase == BENCH_MEASURE && input_streaming() && !r->windows && !r->sample_ms &&
             !memcmp(config_get(), saved, sizeof(*saved));
        /* The first cycle starts afresh on every round. Only this Quick test enables the sticks. */
        ok = bench_cycle(sticks, sticks) && ok;
        bench_play(5000);
        ok = ok && r->windows == 1 && r->sample_ms == 10000 && s->phase == BENCH_MEASURE;
        bench_window_t w, again;
        ok = ok && session_bench_window(&w) && w.id == 2 && w.wait_frames == 600 &&
             w.wait_frames == w.accepted + w.rejects && session_bench_window(&again) && again.wait_ms == w.wait_ms &&
             again.wait_frames == w.wait_frames && fabs(r->wait_avg_ms - (double)w.wait_ms / w.wait_frames) < 0.0001;
        Uint32 midpoint = g_now + 5000;
        if (sticks && !i) {
            bench_shot("lab-bench-run");
            bench_advance(0); /* flush the refresh at the screenshot's final time */
            expect(find_visible_part(lv_layer_top(), "Measuring") &&
                       find_visible_part(lv_layer_top(), "Move + Pan right 80%"),
                   "the live strip names the measurement phase and enabled sticks");
            expect(find_visible_text(lv_layer_top(), "Hold to cancel") &&
                       find_visible_part(lv_layer_top(), "1.2 s / Back or Circle"),
                   "the live strip gives the cancel action, duration and physical controls");
        }
        bench_play(midpoint - g_now); /* screenshots also advance the simulated clock */
        bench_play(5000);
        ok = ok && r->windows == 2 && r->sample_ms == 20000 && s->phase == BENCH_MEASURE;
        bench_play(5000);
        bench_play(4000);
        ok = ok && bench_sticks(sticks ? 16384 : 0, sticks ? -26214 : 0);
        bench_play(1000);
        ok = ok && s->done == i + 1 && s->passed == s->done && r->result == BENCH_OK && r->windows == 3 &&
             r->sample_ms == 30000 && r->fps == 60 && r->accepted_fps == 60 &&
             r->mbps == r->stream.bitrate_kbps / 1000 && r->delay_ms == (r->adaptive ? 150 : r->stream.smooth_ms) &&
             (off ? r->wait_avg_ms == 0 : r->wait_avg_ms > 0 && r->wait_avg_ms < 30) &&
             (!(i % 2) || r->wait_avg_ms == s->row[i - 1].wait_avg_ms) && r->cpu_avg > 0 && r->cpu_avg <= r->cpu_peak &&
             r->rss_avg_mib > 0 && r->rss_avg_mib <= r->rss_peak_mib && r->right_ms == (sticks ? 15000u : 0u) &&
             r->left_ms == (sticks ? 15000u : 0u) && r->pan_peak == (sticks ? 26214u : 0u) &&
             r->pan_switches == (sticks ? 1u : 0u) && (sticks ? r->pan_updates > 0 : r->pan_updates == 0) && !r->gaps &&
             !r->rejects && !r->skips && !r->restarts && !session_active_host() && app_conn_state() == CONN_IDLE &&
             !r->manual_override && bench_sticks(0, 0);
        if (i + 1 < count) {
            bench_advance(BENCH_PAUSE_MS - 1);
            ok = ok && s->phase == BENCH_PAUSE && !session_active_host() && bench_sticks(0, 0);
            bench_advance(1);
        }
        if (!ok)
            printf("Benchmark mismatch mode %d round %d phase %d windows %u wait %.3f CPU %.2f RSS %.2f Pan %u\n", mode,
                   i + 1, s->phase, r->windows, r->wait_avg_ms, r->cpu_avg, r->rss_avg_mib, r->pan_updates);
    }
    expect(bench_comparison_ready(s), "only the complete paired matrix is ready for comparison");
    bench_state_t invalid = *s;
    invalid.row[1] = invalid.row[0];
    expect(!bench_comparison_ready(&invalid), "a duplicate profile cannot replace a missing engine");
    expect(ok && s->phase == BENCH_END && s->passed == count && !app_bench_running() && !bench_move_enabled() &&
               !bench_pan_enabled() && !memcmp(config_get(), saved, sizeof(*saved)),
           mode == BENCH_MODE_QUICK  ? "Quick completes ten LAN profiles with both sticks and a 12 s reconnect delay"
           : mode == BENCH_MODE_FULL ? "Full completes 80 profiles without movement or settings changes"
           : mode == BENCH_MODE_EXTENDED
               ? "Extended measures 144 profiles, including the 150 and 200 ms caps"
               : "Latency measures both engines with zero pacing wait and no settings change");
    if (app_bench_running()) app_bench_cancel();
    pump(750);
    char page[32];
    snprintf(page, sizeof(page), "Page 1 / %d", (count + 7) / 8);
    expect(ui_bench_visible() && find_visible_part(lv_layer_top(), "Benchmark results") &&
               find_visible_part(lv_layer_top(), "BEST MEASURED") && find_visible_text(lv_layer_top(), page) &&
               app_host(app_selected()) && app_host(app_selected())->state == HOST_READY,
           "results appear automatically and disconnect leaves the simulated PS5 awake");
    bench_shot(mode == BENCH_MODE_QUICK      ? "lab-bench-result"
               : mode == BENCH_MODE_FULL     ? "lab-bench-full"
               : mode == BENCH_MODE_EXTENDED ? "lab-bench-extended"
                                             : "lab-bench-latency");
}

/* Change only the measurements in a completed Quick matrix. Buffering is the
 * actual wait per submission, independent of the configured cap or delay estimate. */
static void test_buffer_ranking(const bench_state_t *s) {
    bench_state_t test = *s;
    for (int i = 0; i < test.count; ++i) test.row[i].wait_avg_ms = -1;
    expect(bench_recommend(&test, BENCH_GOAL_BUFFER) < 0 && bench_recommend(&test, BENCH_PERFORMANCE) >= 0,
           "missing wait samples disable only the buffering recommendation");
    test.row[2].wait_avg_ms = 12; /* Manual 100 ms */
    test.row[6].wait_avg_ms = 8;  /* Auto */
    expect(bench_recommend(&test, BENCH_GOAL_BUFFER) == 6,
           "a lower measured wait beats a lower manual cap and skips missing readings");
    test.row[6].wait_avg_ms = NAN;
    expect(bench_recommend(&test, BENCH_GOAL_BUFFER) == 2, "non-finite wait readings cannot win");
    test.row[0].wait_avg_ms = 0;
    expect(bench_recommend(&test, BENCH_GOAL_BUFFER) == 0, "a measured zero is a valid buffering result");
    test.row[0].audio_missing = true;
    expect(bench_recommend(&test, BENCH_GOAL_BUFFER) == 2, "complete audio takes priority over a shorter wait");
    test.row[0].audio_missing = false;
    test.row[0].audio_over_limit = true;
    expect(bench_recommend(&test, BENCH_GOAL_BUFFER) == 2, "a zero wait cannot rescue rejected audio");

    /* Only the two Off profiles share a zero wait. Put them ahead on cadence
     * so the remaining eight profiles cannot disturb the resource tie-breaks. */
    test = *s;
    for (int i = 2; i < test.count; ++i) test.row[i].p99_ms = 35;
    bench_row_t *a = &test.row[0], *b = &test.row[1];
    a->cpu_peak = b->cpu_peak = a->rss_peak_mib = b->rss_peak_mib = 100;
    a->cpu_avg = 60;
    b->cpu_avg = 25;
    a->rss_avg_mib = b->rss_avg_mib = 70;
    expect(bench_recommend(&test, BENCH_PERFORMANCE) == 1, "lower CPU use breaks a performance tie");
    a->cpu_avg = b->cpu_avg;
    b->rss_avg_mib = 40;
    expect(bench_recommend(&test, BENCH_PERFORMANCE) == 1, "lower resident memory breaks a CPU tie");
    b->rss_avg_mib = b->rss_peak_mib = -1;
    expect(bench_recommend(&test, BENCH_PERFORMANCE) == 0, "missing memory data cannot count as zero MiB");
    a->cpu_avg = a->cpu_peak = -1;
    expect(bench_recommend(&test, BENCH_PERFORMANCE) == 1, "missing CPU data cannot count as zero CPU use");
}

static void test_extra_bench_modes(void) {
    const bench_state_t *s = app_bench_state();
    config_t saved = *config_get();
    ui_bench_open();
    tap(1370, 400);
    expect(find_visible_text(lv_layer_top(), "Start Extended"), "touch selects Extended on the second row");
    ui_bench_tap(280, 970);
    bench_complete(BENCH_MODE_EXTENDED, &saved);
    tap(510, 970);
    bool pages = true;
    for (int page = 2; page <= 18; ++page) {
        if (page > 2) key(SDLK_RIGHT);
        char text[32];
        snprintf(text, sizeof(text), "Page %d / 18", page);
        pages = pages && find_visible_text(lv_layer_top(), text);
    }
    key(SDLK_RIGHT);
    expect(pages && find_visible_text(lv_layer_top(), "#144") && find_visible_text(lv_layer_top(), "Page 18 / 18"),
           "Extended pages through all 144 ranks and stops at the final page");
    tap(690, 970);
    expect(find_visible_text(lv_layer_top(), "Wait ms") && find_visible_text(lv_layer_top(), "144") &&
               find_visible_text(lv_layer_top(), "200 ms / On") && find_visible_text(lv_layer_top(), "200 ms / Off") &&
               find_visible_text(lv_layer_top(), "Page 18 / 18"),
           "Run metrics reaches the final 200 ms profile in test order");
    bench_shot("lab-bench-extended-metrics");
    key(SDLK_ESCAPE);
    key(SDLK_ESCAPE);
    tap(500, 400);
    expect(find_visible_text(lv_layer_top(), "Start Latency") && find_visible_text(lv_layer_top(), "Off (0 ms)"),
           "Latency offers only the two unbuffered engines");
    ui_bench_tap(280, 970);
    bench_complete(BENCH_MODE_LATENCY, &saved);
    int best = bench_recommend(s, BENCH_GOAL_BUFFER);
    tap(1650, 100);
    expect(best >= 0 && best < 2 && s->row[best].wait_avg_ms == 0 &&
               find_visible_text(lv_layer_top(), "Mean wait (ms)") &&
               find_visible_part(lv_layer_top(), "Smoothing off"),
           "Lowest buffering names a measured zero without claiming end-to-end latency");
    bench_shot("lab-bench-buffer");
    tap(1420, 970);
    expect(find_visible_text(lv_layer_top(), "Apply settings?") &&
               find_visible_part(lv_layer_top(), "Smoothing off (0 ms)") &&
               !memcmp(config_get(), &saved, sizeof(saved)),
           "the zero-wait preview leaves saved settings untouched");
    tap(1230, 725);
    expect(best >= 0 && best < 2 && config_get()->stream.smooth_ms == 0 && !config_get()->lab.adaptive &&
               !config_get()->lab.improved && config_get()->lab.core == s->row[best].core &&
               config_get()->lab.route == saved.lab.route && config_host(0) && config_host(0)->prefer_psn &&
               find_visible_part(lv_layer_top(), "Lowest buffering saved."),
           "saving the buffering choice turns off Auto and #49 without changing the paired route");
    key(SDLK_ESCAPE);
    key(SDLK_ESCAPE);
}

static void test_startup_trace(void) {
    startup_trace_t t = { 0 };
    startup_second_t z;
    uint32_t start = UINT32_MAX - 799;
    startup_receive(&t, start - 8, 8000000);
    expect(!startup_take(&t, start - 2, CAPTURE_READY, &z), "a handshake cannot create startup samples");
    startup_begin(&t, start);
    startup_receive(&t, start + 25, 25000);
    startup_submit(&t, start + 990, true);
    startup_begin(&t, start + 999); /* duplicate connected event */
    expect(!startup_take(&t, start + 999, CAPTURE_WAIT_KEYS, &z), "first second stays open across clock wrap");
    startup_receive(&t, start + 1000, 1250000);
    startup_submit(&t, start + 1040, false);
    startup_submit(&t, start + 1090, true);
    expect(startup_take(&t, start + 3100, CAPTURE_READY, &z) == 1 && z.capture == CAPTURE_WAIT_KEYS && z.frames == 1 &&
               z.bytes == 25000 && z.accepted == 1 && !z.rejects && z.gap_ms == -1,
           "a late poll preserves the first second (0.2 Mbps), with no invented gap");
    expect(startup_take(&t, start + 3100, CAPTURE_READY, &z) == 2 && z.capture == -1 && z.frames == 1 &&
               z.bytes == 1250000 && z.accepted == 1 && z.rejects == 1 && z.gap_ms == 100,
           "startup puts the cross-second gap in the second sample, missing pad state stays unknown");
    expect(startup_take(&t, start + 3100, CAPTURE_READY, &z) == 3 && z.frames == 0 && z.accepted == 0 &&
               z.gap_ms == -1 && z.capture == -1 && !startup_take(&t, start + 3101, CAPTURE_READY, &z),
           "a second without arrivals is distinct from a missing poll");
    startup_receive(&t, start + 59999, 2048);
    startup_receive(&t, start + 60000, 512);
    bool once = true;
    for (unsigned sec = 4; sec <= 60; ++sec) once = once && startup_take(&t, start + 60000, CAPTURE_READY, &z) == sec;
    expect(once && z.frames == 1 && z.bytes == 2048 && !startup_take(&t, start + 62000, CAPTURE_READY, &z),
           "the startup trace emits 60 seconds once, excluding the end boundary");
}

static void test_bench_faults(void) {
    const bench_state_t *s = app_bench_state();
    ui_bench_open();
    tap(1180, 275);
    tap(1370, 660);
    ui_bench_key(LV_KEY_DOWN);
    SDL_Event event = { .type = SDL_WINDOWEVENT };
    event.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
    ui_bench_lifecycle(&event);
    ui_bench_key(LV_KEY_ENTER);
    ui_bench_tap(280, 970);
    expect(!app_bench_running() && !bench_pan_enabled(), "focus loss disarms a queued Start and later taps");
    event.window.event = SDL_WINDOWEVENT_FOCUS_GAINED;
    ui_bench_lifecycle(&event);
    tap(1370, 660);
    ui_bench_tap(280, 970);
    bench_advance(3000);
    bench_advance(10000);
    bool turning = bench_sticks(0, 26214);
    event.type = SDL_APP_WILLENTERBACKGROUND;
    ui_bench_lifecycle(&event);
    expect(turning && !app_bench_running() && bench_sticks(0, 0) && !bench_pan_enabled(),
           "backgrounding releases a live Pan and ends the test");
    event.type = SDL_APP_DIDENTERFOREGROUND;
    ui_bench_lifecycle(&event);
    ui_bench_back();
    /* A manual-only test has no automatic stick state to release. It still
     * needs to clear the last player input immediately on loss of focus. */
    ui_bench_tap(280, 970);
    bench_advance(3000);
    bench_advance(10000);
    pad_ev(EV_KEY, 0x131, 1);
    pad_ev(EV_ABS, ABS_Z, 255);
    pump(80);
    expect(s->phase == BENCH_MEASURE && !bench_move_enabled() && !bench_pan_enabled() &&
               session_last_pad()->buttons == SESSION_PAD_BTN_CROSS && session_last_pad()->right_x > 30000,
           "the controller also reaches the game with Move and Pan switched off");
    event.type = SDL_WINDOWEVENT;
    event.window.event = SDL_WINDOWEVENT_FOCUS_LOST;
    ui_bench_lifecycle(&event);
    expect(!app_bench_running() && !session_active_host() && bench_sticks(0, 0),
           "losing focus immediately releases physical input without waiting for a cancel hold");
    pad_ev(EV_KEY, 0x131, 0);
    pad_ev(EV_ABS, ABS_Z, 128);
    pump(50);
    event.window.event = SDL_WINDOWEVENT_FOCUS_GAINED;
    ui_bench_lifecycle(&event);
    ui_bench_back();
    ui_bench_back();
    const char *faults[] = { "stale", "mid", "tail" };
    for (int i = 0; i < 3; i++) {
        setenv("HOTARU_SIM_BENCH_FAULT", faults[i], 1);
        bench_pan_set(i != 2);
        bool ok = app_bench_start_mode(BENCH_MODE_PRESET);
        bench_advance(3000);
        bench_advance(10000);
        if (i == 1) {
            bench_advance(1500);
            ok = ok && bench_sticks(0, 26214);
            bench_advance(1);
        }
        if (i == 2)
            for (int w = 0; w < 3; w++) bench_advance(10000);
        expect(ok && s->phase == BENCH_PAUSE && s->done == 1 && !s->passed &&
                   s->row[0].motion == BENCH_MOTION_STALLED && s->row[0].result == BENCH_FAILED && bench_sticks(0, 0) &&
                   !session_active_host() && !session_bench_video_fresh(500),
               i == 0   ? "a stale warm-up never starts Pan"
               : i == 1 ? "Pan releases 501 ms after the last submission"
                        : "nine seconds of final rejections cannot win even without Pan");
        app_bench_cancel();
        expect(!app_bench_apply(BENCH_PERFORMANCE), "partial results cannot be applied");
    }
    unsetenv("HOTARU_SIM_BENCH_FAULT");
}

/* Inspect the pad requests across every 50 ms refresh, including the old
 * short-sweep edges. Independent constants catch an accidental strength edit. */
static void test_pan_timeline(void) {
    const bench_state_t *s = app_bench_state();
    for (int mode = 0; mode < BENCH_MODE_COUNT; ++mode) {
        for (int with_move = 0; with_move < 2; ++with_move) {
            session_set_pad(&(session_pad_t){ .right_x = -10000, .left_x = 8000, .buttons = 1 });
            bench_pan_set(true);
            bench_move_set(with_move);
            bool ok = app_bench_start_mode((bench_mode_t)mode);
            bench_advance(3000);
            ok = ok && s->phase == BENCH_WARM && bench_sticks(0, 0);
            bench_advance(10000);
            for (int ms = 0; ms < 30000; ms += 50) {
                int move = with_move && ms % 2500 >= 500 ? ((ms / 2500) % 2 ? 16384 : -16384) : 0;
                ok = ok && s->phase == BENCH_MEASURE && bench_sticks(move, ms < 15000 ? 26214 : -26214);
                bench_advance(50);
            }
            expect(ok && s->phase == BENCH_PAUSE && s->row[0].result == BENCH_OK && s->row[0].right_ms == 15000 &&
                       s->row[0].left_ms == 15000 && s->row[0].left_mbps > 0 && s->row[0].right_mbps > 0 &&
                       s->row[0].pan_peak == 26214 && s->row[0].pan_min == -26214 && s->row[0].pan_max == 26214 &&
                       s->row[0].pan_switches == 1 && !s->row[0].pan_interruptions && s->row[0].pan_updates == 600 &&
                       bench_sticks(0, 0),
                   with_move ? "Move never interrupts Pan at 80% across both 15-second turns"
                             : "Pan holds 80% right then left for every 50 ms command in this mode");
            app_bench_cancel();
        }
    }
    setenv("HOTARU_SIM_BENCH_FAULT", "blip", 1);
    bench_pan_set(true);
    bool started = app_bench_start_mode(BENCH_MODE_QUICK);
    bench_advance(3000);
    bench_advance(10000);
    bench_advance(1600);
    expect(started && s->phase == BENCH_PAUSE && s->row[0].motion == BENCH_MOTION_STALLED && bench_sticks(0, 0),
           "a recovered 600 ms video gap still releases Pan on the next control tick");
    app_bench_cancel();
    setenv("HOTARU_SIM_BENCH_FAULT", "partial-warm", 1);
    bench_pan_set(true);
    started = app_bench_start_mode(BENCH_MODE_QUICK);
    bench_advance(3000);
    bench_advance(10000);
    for (int i = 0; i < 6; ++i) bench_advance(5000);
    expect(started && s->phase == BENCH_PAUSE && s->row[0].result == BENCH_OK &&
               s->row[0].motion == BENCH_MOTION_UNKNOWN,
           "a sparse warm-up cannot establish a camera movement baseline");
    app_bench_cancel();
    unsetenv("HOTARU_SIM_BENCH_FAULT");
}

static void test_audio_health(void) {
    const bench_state_t *s = app_bench_state();
    for (int missing = 0; missing < 2; ++missing) {
        setenv("HOTARU_SIM_BENCH_FAULT", missing ? "noaudio" : "audio", 1);
        ui_bench_open();
        tap(1180, 275);
        ui_bench_tap(280, 970);
        for (int i = 0; i < 6 && app_bench_running(); i++) {
            bench_advance(3000);
            bench_advance(10000);
            for (int j = 0; j < 6; j++) bench_advance(5000);
            if (i < 5) bench_advance(BENCH_PAUSE_MS);
        }
        pump(550);
        bool complete = s->phase == BENCH_END && s->passed == 6 && s->count == 6;
        if (missing) {
            expect(complete && bench_profile_audio(s, 0) == BENCH_AUDIO_UNKNOWN &&
                       bench_recommend(s, BENCH_PERFORMANCE) >= 0 && find_visible_part(lv_layer_top(), "Audio unknown"),
                   "missing audio measurements allow a clearly labelled video-only comparison");
        } else {
            expect(complete && s->row[0].audio_rejects == 3000 && !bench_comparison_ready(s) &&
                       bench_recommend(s, BENCH_PERFORMANCE) < 0 && !app_bench_apply(BENCH_PERFORMANCE) &&
                       find_visible_part(lv_layer_top(), "No profile met the audio limit"),
                   "no recommendation or Apply when every audio submission fails");
        }
        bench_shot(missing ? "lab-bench-audio-unknown" : "lab-bench-audio-rejected");
        ui_bench_back();
        ui_bench_back();
        pump(550);
    }
    unsetenv("HOTARU_SIM_BENCH_FAULT");
}

static void test_preset_report(void) {
    const bench_state_t *s = app_bench_state();
    config_t before = *config_get();
    ui_bench_open();
    for (int repeat = 0; repeat <= 1; repeat++) {
        int n = repeat ? 18 : 6;
        if (!repeat) setenv("HOTARU_SIM_BENCH_FAULT", "quiet", 1);
        else setenv("HOTARU_SIM_BENCH_FAULT", "motion", 1);
        tap(repeat ? 1617 : 1180, 275);
        tap(1370, 660);
        bench_shot(repeat ? "lab-bench-repeat" : "lab-bench-preset");
        ui_bench_tap(280, 970);
        bool ok = s->count == n && app_bench_running() &&
                  bench_matrix(repeat ? BENCH_MODE_REPEAT : BENCH_MODE_PRESET, s->row);
        for (int i = 0; i < n && ok; i++) {
            bench_advance(3000);
            bench_advance(10000);
            ok = bench_sticks(0, 26214);
            for (int h = 1; h <= 6; h++) {
                bench_advance(5000);
                ok = ok && bench_sticks(0, h < 3 ? 26214 : h < 6 ? -26214 : 0);
            }
            const bench_row_t *r = &s->row[i];
            ok = ok && r->right_ms == 15000 && r->left_ms == 15000 && r->min_fps == 60 && r->p95_ms == 17 &&
                 r->p99_ms == 17 && r->motion == (repeat ? BENCH_MOTION_LIKELY : BENCH_MOTION_LOW) &&
                 r->low_ms == (repeat ? 0u : 30000u) && r->warm_mbps == (repeat ? 2.0 : 0.5) &&
                 r->right_mbps == (repeat ? 4.0 : 0.5) && r->right_mbps == r->left_mbps && r->improved &&
                 !r->adaptive && r->stream.smooth_ms == 100;
            if (i + 1 < n) bench_advance(BENCH_PAUSE_MS);
        }
        pump(550);
        expect(ok && bench_comparison_ready(s) && !memcmp(&before, config_get(), sizeof(before)),
               repeat ? "18 interleaved runs leave settings unchanged"
                      : "six preset comparisons count quiet traffic and 15 s per turn");
        if (!ok || !bench_comparison_ready(s)) {
            app_bench_cancel();
            unsetenv("HOTARU_SIM_BENCH_FAULT");
            return;
        }
        int balanced = bench_recommend(s, BENCH_BALANCED), quality = bench_recommend(s, BENCH_QUALITY);
        expect(balanced >= 0 && quality >= 0 && s->row[balanced].stream.height == 1080 &&
                   s->row[balanced].stream.bitrate_kbps == 10000 && s->row[quality].stream.bitrate_kbps == 20000 &&
                   s->row[quality].stream.height == 1080,
               "goal preferences break performance ties without changing settings");
        bench_state_t copy = *s;
        copy.row[0].audio_attempts = 1000;
        copy.row[0].audio_rejects = 10;
        expect(bench_profile_audio(&copy, 0) == BENCH_AUDIO_MEASURED, "the audio rejection limit includes exactly 1%");
        copy.row[0].audio_rejects++;
        expect(bench_profile_audio(&copy, 0) == BENCH_AUDIO_EXCLUDED && bench_comparison_ready(&copy) &&
                   bench_recommend(&copy, BENCH_PERFORMANCE) > 0,
               "one profile over the audio limit cannot win or invalidate healthy alternatives");
        copy = *s;
        copy.row[0].audio_over_limit = true;
        int excluded = 0;
        for (int j = 0; j < n; j++) excluded += bench_profile_audio(&copy, j) == BENCH_AUDIO_EXCLUDED;
        expect(excluded == (repeat ? 3 : 1), "one bad window cannot be hidden by a median or a run average");
        copy = *s;
        copy.row[0].min_fps = 42;
        expect(bench_recommend(&copy, BENCH_PERFORMANCE) < 0, "a low minimum invalidates the comparison");
        copy = *s;
        copy.row[0].rejects = 540;
        expect(!bench_comparison_ready(&copy), "excess decoder rejections prevent a recommendation");
        copy = *s;
        copy.row[0].accepted_fps = NAN;
        expect(!bench_comparison_ready(&copy), "non-finite measurements cannot be recommended");
        if (repeat) {
            expect(find_visible_text(lv_layer_top(), "FPS range") && bench_spread(s, 0) == 0,
                   "Repeat shows the three-run spread and median table");
            bench_shot("lab-bench-medians");
            tap(1200, 970);
            expect(find_visible_text(lv_layer_top(), "Page 1 / 3"), "All runs expands to 18 measurements");
            tap(1200, 970);
            copy = *s;
            int repetitions = 0;
            for (int j = 0; j < 18; j++)
                if (copy.row[j].stream.bitrate_kbps == 20000 && !copy.row[j].core)
                    copy.row[j].accepted_fps = 60 - repetitions++;
            expect(repetitions == 3 && bench_spread(&copy, 4) == 2 && bench_recommend(&copy, BENCH_QUALITY) >= 0 &&
                       copy.row[bench_recommend(&copy, BENCH_QUALITY)].core,
                   "the median run prevents one lucky result winning");
        }
        tap(980, 970);
        expect(find_visible_text(lv_layer_top(), "Motion details") &&
                   find_visible_text(lv_layer_top(), repeat ? "Likely motion" : "Low variation"),
               "motion details distinguishes a rise in payload from a flat scene");
        bench_shot(repeat ? "lab-bench-motion-repeat" : "lab-bench-motion");
        key(SDLK_ESCAPE);
        tap(1360, 100);
        bench_shot(repeat ? "lab-bench-quality" : "lab-bench-preset-results");
        contact(SDL_FINGERDOWN, 1230, 725, 1);
        ui_bench_tap(1420, 970);
        contact(SDL_FINGERUP, 1230, 725, 1);
        pump(300);
        expect(!memcmp(config_get(), &before, sizeof(before)) && find_visible_text(lv_layer_top(), "Apply settings?"),
               "a finger already down cannot confirm a new Apply prompt");
        bench_shot("lab-bench-confirm");
        key(SDLK_RETURN);
        expect(!memcmp(config_get(), &before, sizeof(before)) && !find_visible_text(lv_layer_top(), "Apply settings?"),
               "Cancel is the default on the confirmation page");
        if (!repeat) {
            tap(1695, 970);
            continue;
        }
        tap(1420, 970);
        char tmp[640];
        bool blocked = block_save(tmp, sizeof(tmp));
        if (blocked) {
            tap(1230, 725);
            expect(!memcmp(config_get(), &before, sizeof(before)) &&
                       find_visible_part(lv_layer_top(), "Could not save"),
                   "failed Apply rolls back the entire selection");
            bench_shot("lab-bench-save-error");
            expect(rmdir(tmp) == 0, "unblock test settings");
        } else expect(false, "the isolated settings path can be blocked");
        key(SDLK_RIGHT);
        key(SDLK_RETURN);
        expect(config_get()->stream.bitrate_kbps == 20000 && config_get()->stream.height == 1080 &&
                   config_get()->lab.core == s->row[quality].core && config_get()->lab.route == before.lab.route &&
                   config_host(0) && config_host(0)->prefer_psn && find_visible_part(lv_layer_top(), "Quality saved."),
               "confirmed Quality updates engine, pacing and video only");
        key(SDLK_ESCAPE);
        key(SDLK_ESCAPE);
    }
}

static void test_save_retry(void) {
    char tmp[640];
    config_select_stream_preset(PRESET_BALANCED, false);
    config_get()->lab.core = false;
    expect(config_save(), "seed settings before transient write failure");
    bool blocked = block_save(tmp, sizeof(tmp));
    if (!blocked) {
        expect(false, "isolate transient failure");
        return;
    }
    config_select_stream_preset(PRESET_HIGH, false);
    config_get()->lab.core = true;
    config_get()->lab.ui_mode = UI_LITE;
    config_get()->lab.ui_monitor = true;
    config_get()->lab.single_framebuffer = true;
    config_get()->lab.adaptive_menu = true;
    config_get()->lab.idle_sleep = true;
    config_get()->lab.improved_schedule = true;
    config_get()->lab.extended_stats = true;
    app_settings_changed();
    pump(1200);
    expect(rmdir(tmp) == 0, "test storage recovered");
    pump(4000);
    expect(config_load() && config_stream_preset(false) == PRESET_HIGH && config_get()->lab.core &&
               config_get()->lab.ui_mode == UI_LITE && config_get()->lab.ui_monitor && config_host(0) &&
               config_host(0)->prefer_psn,
           "retry persists High quality, Core and UI preferences without losing the pairing");
    const lab_settings_t *saved = &config_get()->lab;
    expect(saved->single_framebuffer && saved->adaptive_menu && saved->idle_sleep && saved->improved_schedule &&
               saved->extended_stats,
           "performance experiments round-trip through the saved configuration");
    config_reset_lab();
    expect(!saved->single_framebuffer && !saved->adaptive_menu && !saved->idle_sleep && !saved->improved_schedule &&
               !saved->extended_stats,
           "reset turns off all performance experiments");
    expect(config_load(), "reload the last saved preferences after the in-memory reset");
    if (!block_save(tmp, sizeof(tmp))) {
        expect(false, "isolate persistent failure");
        return;
    }
    config_select_stream_preset(PRESET_BALANCED, false);
    app_settings_changed();
    pump(8500);
    expect(app_settings_unsaved(), "persistent failure is reported after three bounded retries");
    expect(rmdir(tmp) == 0, "restore test storage before exit");
    app_quit();
    expect(config_load() && config_stream_preset(false) == PRESET_BALANCED && !app_settings_unsaved(),
           "quitting retries a pending edit even after the timer budget was exhausted");
}

static void test_benchmark(void) {
    test_startup_trace();
    /* Independent test data. No codec or engine gets a built-in advantage. */
    bench_state_t ranked = { .count = 8 };
    int order[BENCH_COUNT];
    for (int i = 1; i < 8; ++i) {
        bench_profile(i, false, &ranked.row[i]);
        ranked.row[i].result = BENCH_OK;
        ranked.row[i].gaps = 1;
        ranked.row[i].gaps_min = 2;
        ranked.row[i].accepted_fps = 59.5;
        ranked.row[i].max_gap_ms = 72;
    }
    ranked.row[1].result = BENCH_FAILED;
    ranked.row[1].gaps_min = 0;
    ranked.row[2].gaps = 2;
    ranked.row[2].gaps_min = 4;
    ranked.row[2].accepted_fps = 60;
    ranked.row[3].stream.height = 720;
    ranked.row[4].accepted_fps = 58;
    ranked.row[5].max_gap_ms = 95;
    int expected[] = { 6, 7, 5, 3, 4, 2, 1 };
    expect(bench_rank_rows(&ranked, order) == 7 && !memcmp(order, expected, sizeof(expected)),
           "the result page sorts by gaps, decoder input, resolution and longest gap, keeping ties stable and failures "
           "last");
    ranked.row[7].gaps = 0;
    ranked.row[7].gaps_min = 0;
    ranked.row[6].result = BENCH_CANCELLED;
    expect(bench_rank_rows(&ranked, order) == 7 && order[0] == 7 && order[5] == 1 && order[6] == 6,
           "a new lowest gap rate changes the top recommendation, cancelled attempts are excluded");
    expect(BENCH_COUNT == 144 && bench_matrix(BENCH_MODE_EXTENDED, NULL),
           "Extended pairs both engines across eight video targets and nine timing options");
    expect(bench_matrix(BENCH_MODE_FULL, NULL), "Full pairs all eight video targets with five timing options");
    expect(bench_matrix(BENCH_MODE_QUICK, NULL), "Quick covers ten 1080p60 H.265 20 Mbps combinations");
    expect(bench_matrix(BENCH_MODE_LATENCY, NULL), "Latency tests only the first two unbuffered Quick profiles");
    bench_state_t near = { .count = 2 };
    for (int i = 0; i < 2; i++) {
        bench_row_t *r = &near.row[i];
        r->result = BENCH_OK;
        r->stream.height = i ? 1080 : 720;
        r->sample_ms = i ? 30013 : 30009;
        r->accepted_fps = 1804000.0 / r->sample_ms;
        r->min_fps = 59.95;
        r->max_gap_ms = 20;
    }
    expect(bench_rank_rows(&near, order) == 2 && order[0] == 1,
           "a four ms window difference cannot put 720p above an equally stable 1080p");
    near.row[1].restarts = 100;
    expect(bench_rank_rows(&near, order) == 2 && order[0] == 1, "a pacer re-anchor does not count as a stall");
    near.row[1].p99_ms = 42;
    expect(bench_rank_rows(&near, order) == 2 && order[0] == 0, "successful submission intervals break stability ties");
    near.row[0].p99_ms = near.row[1].p99_ms = 17;
    near.row[0].gaps = near.row[1].gaps = 1;
    near.row[0].stall_ms = 80;
    near.row[1].stall_ms = 120;
    near.row[0].gaps_min = 2.0;
    near.row[1].gaps_min = 1.99967;
    expect(bench_rank_rows(&near, order) == 2 && order[0] == 0,
           "stall duration decides equal gap counts before rounded rates");
    /* Run last, after the empty-list tests, so large clock jumps cannot expire their discovery fixtures. */
    config_psn_t account = { .linked = true, .account_id = { 0xd3, 0x55 }, .access_token = "simulated" };
    config_host_t local = { .nickname = "Test PS5",
                            .addr = "192.0.2.55",
                            .is_ps5 = true,
                            .server_mac = { 2, 0, 0, 0, 0, 55 },
                            .rp_regist_key = { 1 },
                            .rp_key = { 2 },
                            .via_psn = true,
                            .psn_uid = { 3 },
                            .psn_account_id = { 0xd3, 0x55 },
                            .prefer_psn = true };
    config_host_t offline = local;
    snprintf(offline.nickname, sizeof(offline.nickname), "Offline PS5");
    snprintf(offline.addr, sizeof(offline.addr), "192.0.2.98");
    offline.psn_uid[0] = offline.server_mac[5] = 98;
    offline.prefer_psn = false;
    config_host_t remote = {
        .nickname = "Remote PS5", .is_ps5 = true, .via_psn = true, .psn_uid = { 4 }, .psn_account_id = { 0xd3, 0x55 }
    };
    bool seeded = !config_host_count() && config_psn_add(&account) >= 0 && config_host_add(&local) &&
                  config_host_add(&offline) && config_host_add(&remote);
    expect(seeded, "benchmark fixtures include a PSN-only console and two LAN consoles with a PSN route");
    if (!seeded) return;
    config_get()->lab.route = LAB_AUTO;
    config_get()->lab.core = false;
    config_get()->session.sleep_on_disconnect = true;
    const session_pad_t neutral = { 0 };
    session_set_pad(&neutral); /* discard the previous simulation's last pad sample */
    config_t saved;
    memcpy(&saved, config_get(), sizeof(saved));
    struct stat before, after;
    bool saved_file = !stat(config_path(), &before);
    app_init(ui_app_changed);
    ui_app_changed(APP_CHANGED_HOSTS);
    pump(800);
    app_select(find_host(false, true));
    expect(app_bench_unavailable() && !app_bench_start(false) && !session_active_host(),
           "PSN-only consoles cannot start a LAN test");
    app_select(0);
    expect(!app_bench_unavailable() && app_host(0) && app_host(0)->route == ROUTE_PSN,
           "a saved PSN preference does not hide a valid LAN pairing");
    tap(365, 75);
    for (int i = 0; i < 5; ++i) key(SDLK_RIGHT);
    for (int i = 0; i < 8; ++i) key(SDLK_DOWN);
    expect(home_index() == SET_LAB && home_item() == 14, "Down from Logging reaches Stream benchmark");
    key(SDLK_RETURN);
    expect(ui_bench_visible() && !app_bench_running() && !bench_move_enabled() && !bench_pan_enabled(),
           "opening the benchmark starts neither a session nor controller movement");
    if (!ui_bench_visible()) return;
    expect(find_visible_part(lv_layer_top(), "safe single-player scene") &&
               find_visible_part(lv_layer_top(), "stick to take over") &&
               find_visible_part(lv_layer_top(), "1.2 s to stop"),
           "setup warns that controls affect gameplay and explains takeover and cancellation");
    bench_shot("lab-bench-setup");
    key(SDLK_DOWN); /* cross the second row without selecting another test */
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    expect(bench_move_enabled() && !bench_pan_enabled(), "OK toggles the left stick alone");
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    expect(bench_pan_enabled() && bench_move_enabled(), "the right stick can run with the left stick");
    expect(find_visible_part(lv_layer_top(), "right for 15 s, then left for 15 s at 80%"),
           "Quick explains the independent 80% pan even with both sticks enabled");
    bench_shot("lab-bench-pan-setup");
    key(SDLK_DOWN);
    /* Stop pumping as soon as Start is dispatched. A full key() pump can
     * advance the session clock an extra refresh before warm-up starts. */
    input_remote_key(SDLK_RETURN, KMOD_NONE);
    for (int i = 0; i < 20 && !app_bench_running(); ++i) pump(5);
    bench_complete(BENCH_MODE_QUICK, &saved);
    test_buffer_ranking(app_bench_state());
    key(SDLK_DOWN);
    key(SDLK_LEFT);
    key(SDLK_RETURN);
    expect(find_visible_text(lv_layer_top(), "Wait ms") && find_visible_text(lv_layer_top(), "CPU %") &&
               find_visible_text(lv_layer_top(), "RSS MiB") && find_visible_text(lv_layer_top(), "0.00") &&
               find_visible_text(lv_layer_top(), "15.000 s") && find_visible_text(lv_layer_top(), "80%"),
           "the remote opens Run metrics with measured waits and independent right-stick timings");
    bench_shot("lab-bench-run-metrics");
    key(SDLK_ESCAPE);
    key(SDLK_ESCAPE);
    key(SDLK_ESCAPE);
    expect(!ui_bench_visible(), "Back returns through setup to Lab");
    tap(510, 998);
    expect(ui_bench_visible(), "the Lab benchmark is also reachable by touch");
    key(SDLK_RIGHT);
    bench_shot("lab-bench-selected");
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    bench_complete(BENCH_MODE_FULL, &saved);
    key(SDLK_RIGHT);
    expect(find_visible_text(lv_layer_top(), "Page 2 / 10") && find_visible_text(lv_layer_top(), "#9"),
           "Right opens the second page of ranked runs");
    bench_shot("lab-bench-next");
    tap(225, 970);
    expect(find_visible_text(lv_layer_top(), "Page 1 / 10") && find_visible_text(lv_layer_top(), "#1"),
           "Previous by touch returns to the top-ranked profile");
    tap(1695, 970);

    const bench_state_t *s = app_bench_state();
    tap(745, 275);          /* Full */
    tap(1370, 660);         /* Pan only */
    ui_bench_tap(280, 970); /* Avoid the tap helper's 600 ms clock advance. */
    bench_advance(3000);
    bool sweep = s->count == 80 && s->phase == BENCH_WARM && bench_sticks(0, 0);
    bench_advance(10000);
    sweep = sweep && s->phase == BENCH_MEASURE && bench_sticks(0, 26214);
    bench_advance(10000);
    bench_advance(4999);
    sweep = sweep && bench_sticks(0, 26214);
    bench_advance(1);
    sweep = sweep && bench_sticks(0, -26214) && find_visible_part(lv_layer_top(), "Pan left 80%");
    bench_advance(5000);
    bench_advance(9999);
    sweep = sweep && bench_sticks(0, -26214);
    bench_advance(1);
    expect(sweep && s->done == 1 && s->phase == BENCH_PAUSE && bench_sticks(0, 0),
           "Full Pan alone holds right for 15 s, left for 15 s, then centres");
    bench_advance(BENCH_PAUSE_MS);
    bench_advance(3000);
    bench_advance(10000);
    sweep = s->index == 1 && s->phase == BENCH_MEASURE && bench_sticks(0, 26214);
    key(SDLK_ESCAPE);
    ui_bench_remote_back(true, false);
    bench_advance(500);
    ui_bench_remote_back(false, false);
    bench_advance(750);
    expect(app_bench_running() && bench_sticks(0, 26214),
           "a queued Escape and a released Back press cannot cancel a live sweep");
    bench_hold_back();
    expect(sweep && s->phase == BENCH_END && !bench_pan_enabled() && bench_sticks(0, 0) &&
               !memcmp(config_get(), &saved, sizeof(saved)),
           "a new Full round starts right and holding Back releases Pan without saving");
    tap(1695, 970);
    for (int side = 0; side < 2; ++side) {
        tap(500, 275);
        tap(side ? 1370 : 500, 660);
        expect(bench_move_enabled() == !side && bench_pan_enabled() == !!side, "touch enables only the chosen stick");
        tap(280, 970);
        bench_advance(3000);
        bool idle = s->phase == BENCH_WARM && bench_sticks(0, 0);
        bench_advance(10000);
        expect(idle && s->phase == BENCH_MEASURE && bench_cycle(!side, side), "only the chosen X axis moves");
        bench_advance(500);
        bool moved = bench_sticks(side ? 0 : -16384, side ? 26214 : 0);
        if (side) bench_hold_touch();
        else bench_hold_back();
        expect(moved && s->phase == BENCH_END && !s->done && s->row[0].result == BENCH_CANCELLED &&
                   find_visible_text(lv_layer_top(), "No completed run to recommend") && !bench_move_enabled() &&
                   !bench_pan_enabled() && bench_sticks(0, 0) && !session_active_host(),
               side ? "holding Cancel by touch releases the right stick" : "holding Back releases the left stick");
        expect(s->row[0].pan_interruptions == (unsigned)side,
               "an early return to centre counts only if the right stick was active");
        if (!side) bench_shot("lab-bench-cancel");
        tap(1695, 970);
    }
    test_bench_manual();
    /* Inject the console's explicit busy event on the simulated LAN backend. */
    tap(500, 275);
    setenv("HOTARU_SIM_BENCH_BUSY", "1", 1);
    tap(280, 970);
    bench_advance(1000);
    expect(s->phase == BENCH_PAUSE && !s->done && s->retry == 1 && s->pause_ms == 12000 && !session_active_host() &&
               bench_sticks(0, 0) && find_visible_part(lv_layer_top(), "Retry 1 of 2"),
           "a busy PS5 delays the same profile 12 seconds without a result");
    Uint32 retry_start = g_now;
    bench_shot("lab-bench-busy");
    bench_advance(11999 - (g_now - retry_start)); /* shot_ex advances the clock */
    expect(s->phase == BENCH_PAUSE && !s->index, "no early retry");
    bench_advance(1);
    expect(s->phase == BENCH_CONNECT && s->retry == 1 && !s->index && bench_local("192.0.2.55"),
           "retry stays on the paired PS5 using the same LAN profile");
    bench_advance(1000);
    expect(s->phase == BENCH_PAUSE && !s->done && s->retry == 2 && s->pause_ms == 24000 &&
               find_visible_part(lv_layer_top(), "Retry 2 of 2"),
           "a second busy response doubles the wait to 24 seconds");
    unsetenv("HOTARU_SIM_BENCH_BUSY");
    bench_advance(23999);
    expect(s->phase == BENCH_PAUSE && !session_active_host(), "second retry waits the full interval");
    bench_advance(1);
    bench_advance(3000);
    for (int i = 0; i < 4; ++i) bench_advance(10000);
    expect(s->done == 1 && s->passed == 1 && s->row[0].result == BENCH_OK && s->phase == BENCH_PAUSE && !s->retry &&
               s->pause_ms == 12000,
           "a successful retry warms up again and scores once");
    setenv("HOTARU_SIM_BENCH_BUSY", "1", 1);
    bench_advance(BENCH_PAUSE_MS);
    for (int i = 0; i < 3; ++i) {
        bench_advance(1000);
        if (i != 2) bench_advance(i == 0 ? 12000 : 24000);
    }
    expect(s->done == 2 && s->passed == 1 && s->row[1].result == BENCH_FAILED && !s->retry && s->row[1].reason &&
               strstr(s->row[1].reason, "busy") && !app_psn_offer(),
           "three busy attempts count once and preserve the previous engine's result");
    bench_advance(BENCH_PAUSE_MS);
    bench_advance(1000);
    unsetenv("HOTARU_SIM_BENCH_BUSY");
    bench_hold_back();
    pump(400);
    expect(s->phase == BENCH_END && s->done == 2 && s->passed == 1 && !bench_comparison_ready(s) &&
               s->row[2].result == BENCH_CANCELLED && !session_active_host() &&
               find_visible_part(lv_layer_top(), "Comparison incomplete") &&
               !find_visible_part(lv_layer_top(), "BEST MEASURED"),
           "cancel during busy wait keeps partial measurements without naming a winner");
    bench_shot("lab-bench-incomplete");
    tap(1695, 970);
    key(SDLK_ESCAPE);
    pump(800);
    expect(!ui_bench_visible() && app_host(0) && app_host(0)->state == HOST_READY && app_host(0)->route == ROUTE_PSN,
           "cancellation keeps the PS5 awake and the saved PSN preference intact");

    app_select(1);
    bool local_only = app_host(1) && app_host(1)->psn && app_host(1)->lan && app_bench_start(false);
    for (int i = 0; i < 3 && local_only; ++i) {
        local_only = s->phase == BENCH_CONNECT && bench_local("192.0.2.98");
        bench_advance(1000);
        local_only = local_only && s->row[i].result == BENCH_FAILED && !session_active_host() && !app_psn_offer();
        if (i < 2) bench_advance(BENCH_PAUSE_MS);
    }
    expect(local_only && s->phase == BENCH_END && s->done == 3 && !s->passed && app_conn_state() == CONN_IDLE,
           "three unreachable LAN sessions stop the test without PSN fallback or a permission prompt");
    expect(saved_file && !stat(config_path(), &after) && before.st_ino == after.st_ino &&
               before.st_dev == after.st_dev && !memcmp(&saved, config_get(), sizeof(saved)) && config_host(0) &&
               config_host(0)->prefer_psn,
           "benchmarks preserve the settings, route and saved configuration file");
}

int main(int argc, char **argv) {
    struct http_buf reply = { 0 };
    char *piece = malloc(PSN_REPLY_LIMIT);
    if (!piece) return 1;
    memset(piece, 'a', PSN_REPLY_LIMIT);
    expect(http_write_cb(piece, 1, 3, &reply) == 3 &&
               http_write_cb(piece, 1, PSN_REPLY_LIMIT - 3, &reply) == PSN_REPLY_LIMIT - 3 &&
               reply.len == PSN_REPLY_LIMIT && reply.data[PSN_REPLY_LIMIT] == 0,
           "PSN reply accepts exactly the cap and terminates the result");
    expect(!http_write_cb(piece, 1, 1, &reply) && reply.len == PSN_REPLY_LIMIT,
           "oversize PSN reply stops before growing the buffer");
    http_buf_free(&reply);
    expect(!reply.data && !reply.len && !http_write_cb(piece, SIZE_MAX, 2, &reply),
           "cleared PSN buffer and oversized callback are safe");
    free(piece);
    expect(psn_profile_origin("https://asm.np.community.playstation.net/asm/") &&
               psn_profile_origin("https://m.np.playstation.com/api/") &&
               !psn_profile_origin("http://m.np.playstation.com/api/") &&
               !psn_profile_origin("https://m.np.playstation.com.example.org/") &&
               !psn_profile_origin("https://example.org@m.np.playstation.com/") &&
               !psn_profile_origin("https://example.org/?m.np.playstation.com"),
           "account headers are reserved for HTTPS PlayStation profile hosts");
    lab_reset(true);
    expect(!lab_recovery_due(5000), "Lab never requests a keyframe before the first video submission");
    lab_video(false, 1, 10);
    lab_video(false, 2, 20);
    expect(!lab_recovery_due(30), "Lab tolerates two rejected submissions");
    lab_video(false, 3, 40);
    expect(lab_recovery_pending(40) && lab_recovery_pending(41), "A busy sender does not spend a recovery attempt");
    expect(lab_recovery_due(41) == 1 && !lab_recovery_due(2040) && lab_recovery_due(2041) == 2 &&
               !lab_recovery_due(4050),
           "Lab recovery respects cooldown and stall limit");
    lab_video(true, 0, 6000);
    lab_idr_sent(7700);
    expect(!lab_recovery_due(7900) && lab_recovery_due(9700) == 2, "FEC IDR suppresses a simultaneous extra request");
    lab_reset(true);
    lab_idr_sent(100);
    for (int k = 0; k < 3; k++) lab_video(false, 1, 300 + k);
    lab_video(true, 0, 1900);
    expect(!lab_recovery_pending(2100) && !lab_recovery_due(2100),
           "successful submission cancels a queued rejection during cooldown");
    for (int k = 0; k < 3; k++) lab_video(false, 1, 2200 + k);
    expect(lab_recovery_due(2203) == 1, "a new rejection burst can still trigger recovery");
    lab_reset(true);
    lab_submit_window(-1, 0, 2, 300);
    lab_snapshot_t samples;
    lab_snapshot(&samples);
    expect(samples.has_submit && samples.submit_gap_ms < 0 && samples.audio_skips == 2,
           "no measured interval stays distinct from a zero gap");
    lab_submit_window(63, 4, 1, 10300);
    lab_snapshot(&samples);
    expect(samples.submit_gap_ms == 63 && samples.long_gaps == 4 && samples.audio_skips == 1 &&
               samples.submit_at == 10300,
           "NDL submission and deliberate audio skips match one window");
    lab_reset(true);
    lab_snapshot(&samples);
    expect(!samples.has_submit && samples.long_gaps == 0 && samples.audio_skips == 0,
           "a new session cannot inherit playback gaps");
    lab_video(true, 0, UINT32_MAX - 100);
    expect(!lab_recovery_due(UINT32_MAX - 102) && lab_recovery_due(1700) == 2, "Lab clock race and wrap");
    lab_reset(false);
    for (int k = 0; k < 10; ++k) lab_video(false, 0, k);
    expect(!lab_recovery_due(5000), "Lab recovery off ignores both rejection and stalling");
    bool v1_settings = argc > 1 && !strcmp(argv[1], "v1-settings");
    log_init("/dev/stdout");
    SDL_Init(SDL_INIT_TIMER);
    lv_init();
    fb = calloc((size_t)W * H, 4);
    static lv_disp_draw_buf_t db;
    lv_color_t *draw = malloc((size_t)W * H * sizeof(lv_color_t));
    poison(draw, (size_t)W * H);
    lv_disp_draw_buf_init(&db, draw, NULL, W * H);
    static lv_disp_drv_t drv;
    lv_disp_drv_init(&drv);
    drv.draw_buf = &db;
    drv.flush_cb = flush_cb;
    drv.hor_res = W;
    drv.ver_res = H;
    lv_disp_t *disp = lv_disp_drv_register(&drv);

    init_test_dirs();
    rm_rf(g_input_dir);
    rm_rf(g_sys_input_dir);
    rm_rf(g_config_dir);
    mkpath(g_shots_dir);
    setenv("HOTARU_CONFIG_DIR", g_config_dir, 1); /* never the developer's own settings */
    setenv("HOTARU_INPUT_DIR", g_input_dir, 1);
    setenv("HOTARU_SYS_INPUT_DIR", g_sys_input_dir, 1);
    if (v1_settings) setenv("HOTARU_SIM_H264_ONLY", "1", 1); /* the panel is built once: this pass builds it as v1 */
    pad_plug("event9");
    fake_sysfs();
    theme_init(disp);
    if (!v1_settings) {
        test_persistence();
        test_batt_warn();
        test_tv_identity();
        test_haptic();
        test_dstrigger();
        test_host_identity();
        test_psn_account_id();
        test_avatar();
        test_feeder();
        test_pacer();
        test_update_versions();
        /* No demo consoles any more: seed three registered ones (not saved) so the Hosts list, the
         * D-pad focus and the connect test below have something to act on. */
        static const struct {
            const char *name, *addr;
            bool ps5;
        } seed[] = {
            { "Living-room PS5", "192.168.1.40", true },
            { "Bedroom PS5", "192.168.1.41", true },
            { "Study PS4 Pro", "192.168.1.52", false },
        };
        for (int i = 0; i < 3; i++) {
            config_host_t h = { .is_ps5 = seed[i].ps5, .server_mac = { 0x02, 0, 0, 0, 0, (uint8_t)(i + 1) } };
            snprintf(h.nickname, sizeof(h.nickname), "%s", seed[i].name);
            snprintf(h.addr, sizeof(h.addr), "%s", seed[i].addr);
            config_host_add(&h);
        }
    }
    app_init(ui_app_changed);
    ui_create();
    /* a second, short pass (`tests/host/run.sh` runs it with the argument) builds the Stream panel on a v1
     * media TV, which cannot happen in the main pass because the panel is built once and that pass is v2 */
    if (v1_settings) {
        expect(app_stream_h264_only() && home_settings_codec_options() == 1,
               "a v1 media TV's Stream panel offers H.264 alone");
        expect(find_btn(lv_scr_act(), "H.264 only with this TV's media API") != NULL, "... and its caption says why");
        expect(find_btn(lv_scr_act(), "H.264" BULLET "SDR" BULLET "10 Mbps") != NULL,
               "... and the summary says H.264 SDR at the saved bitrate");
        stream_settings_t *st = &config_get()->stream;
        int row = 2; /* Codec */
        expect(home_settings_key(SET_STREAM, &row, LV_KEY_ENTER) && st->codec == CODEC_H265 && !st->hdr,
               "... and Cross on the one-choice row changes nothing, the saved H.265 stays");
        row = 0;
        expect(home_settings_key(SET_STREAM, &row, LV_KEY_RIGHT) && st->codec == CODEC_H264 && !st->hdr &&
                   st->bitrate_kbps == 20000 && config_stream_preset(true) == PRESET_HIGH,
               "High quality uses SDR H.264 on an H.264-only TV");
        printf("== %d failure(s)\n", g_fail);
        return g_fail ? 1 : 0;
    }
    const input_hooks_t hooks = { ui_tab_step, app_quit,          test_pad_changed, ui_scroll_fallback,
                                  ui_pad_back, ui_overlay_toggle, ui_pad_shift };
    input_init(ui_group(), &hooks);
    expect(input_pad_state() == PAD_ONLINE, "startup grabs the pad");
    int pct = -1;
    expect(input_pad_battery(&pct) && pct == 60, "the DualShock 4's level comes from its uhid power_supply node");
    expect(!input_pad_charging(), "a pad with no power_supply status is not charging");
    fake_sysfs_supply("event9", "status", "Charging");
    expect(input_pad_charging(), "a pad whose power_supply status says Charging is on a charger");
    fake_sysfs_supply("event9", "status", "Discharging");
    expect(!input_pad_charging(), "... and Discharging is not");
    expect(strcmp(home_pad_battery(), "Battery 60%") == 0, "Home's controller card shows the battery level");
    pump(900); /* the entrance animations */

    /* Home is focus driven: no pointer device at all, one key sink that takes the arrows itself */
    lv_obj_t *sink = lv_group_get_focused(ui_group());
    bool pointer_indev = false;
    for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in))
        if (lv_indev_get_type(in) == LV_INDEV_TYPE_POINTER) pointer_indev = true;
    expect(sink && lv_obj_has_flag(sink, INPUT_FLAG_ARROWS) && !pointer_indev,
           "Home is focus driven: no pointer, the key sink holds the focus");
    expect(home_section() == HOME_CONSOLES && home_zone() == HOME_ROW && app_host_count() == 3 &&
               home_index() == app_selected(),
           "Home opens on the consoles row, on the selected console");

    /* layout: every zone and every settings panel fits 1080p and its focus rings are not clipped */
    int fails0 = g_fail;
    touch_home_tests();
    home_check("home");
    home_show(false, false);
    pump(100);
    home_show(true, true); /* fades in, as after a stream */
    int fading = 0;
    for (int i = 0; i < 6; i++) {
        pump(40);
        fading += unpainted();
    }
    expect(fading == 0, "Home fading in paints what is behind it: no stale buffer shows through");
    pump(400);
    key(SDLK_DOWN);
    expect(home_zone() == HOME_ACTIONS && home_item() == HOME_ACT_PLAY, "DOWN from the row: Start Remote Play");
    home_check("home-actions");
    key(SDLK_DOWN);
    expect(home_zone() == HOME_CARDS && home_item() == 0, "DOWN again: the quick cards");
    home_check("home-cards");
    key(SDLK_UP);
    key(SDLK_UP);
    key(SDLK_UP);
    expect(home_zone() == HOME_TOP, "UP from the row: the Consoles | Settings switch");
    home_check("home-top");
    bool full = true;
    for (int i = 0; i < 32; ++i) full = input_remote_key(SDLK_RIGHT, KMOD_NONE) && full;
    bool rejected = !input_remote_key(SDLK_RETURN, KMOD_NONE) && !input_remote_key(SDLK_DOWN, KMOD_NONE);
    pump(150);
    expect(full && rejected && home_zone() == HOME_TOP && home_section() == HOME_CONSOLES,
           "a 32-key batch plus Enter cannot replay a confirmation or leak a trailing key");
    expect(!input_remote_key(SDLK_UNKNOWN, KMOD_NONE), "unmapped keys do not start a timing sample");
    key(SDLK_RIGHT);
    expect(home_section() == HOME_SETTINGS, "the first input after overflow recovery works");
    key(SDLK_DOWN);
    expect(home_section() == HOME_SETTINGS && home_zone() == HOME_ROW && home_index() == 0,
           "RIGHT on the switch shows Settings, DOWN enters its row");
    static const char *const panels[] = { "settings-stream", "settings-controller", "settings-account", "settings-log",
                                          "settings-about" };
    bool enters = true;
    char name[64];
    for (int p = 0; p < 5; p++) {
        if (p) key(SDLK_RIGHT);
        home_check(panels[p]);
        if (p == 4) break; /* About has nothing to focus */
        key(SDLK_DOWN);
        enters = enters && home_zone() == HOME_PANEL && home_item() == 0;
        snprintf(name, sizeof(name), "%s-row", panels[p]);
        home_check(name);
        pad_btn(0x132); /* Circle: back to the row */
    }
    expect(enters && home_zone() == HOME_ROW, "DOWN enters each settings panel, Circle leaves it");
    lv_obj_t *srow = home_row(HOME_SETTINGS);
    lv_area_t peek;
    lv_obj_get_coords(lv_obj_get_child(srow, 3), &peek);
    expect(lv_obj_get_style_opa(lv_obj_get_child(srow, 3), 0) == LV_OPA_50 && peek.x2 > 0 &&
               lv_obj_get_style_opa(lv_obj_get_child(srow, 2), 0) == LV_OPA_TRANSP,
           "the tile before the focus peeks in at the left edge: the row goes on that way");
    expect(g_fail == fails0, "no overflow on Home (consoles zones, every settings panel)");
    printf("  %d focus rings checked\n", g_rings);
    expect(g_rings >= 10 && g_rings_clipped == 0, "no focus ring clipped on Home");
    key(SDLK_LEFT);
    expect(home_index() == 3, "LEFT walks the settings row");

    /* L1/R1 switch the sections, L2/R2 do nothing, Back steps out one level at a time */
    pad_btn(0x134);
    pump(400);
    expect(home_section() == HOME_CONSOLES && home_zone() == HOME_ROW, "L1 goes to Consoles");
    pad_btn(0x135);
    pump(400);
    expect(home_section() == HOME_SETTINGS, "R1 goes to Settings");
    pad_btn(0x136);
    pad_btn(0x137);
    expect(home_section() == HOME_SETTINGS, "L2/R2 clicks do nothing");
    expect(ui_back() && home_section() == HOME_CONSOLES, "Back on the settings row returns to Consoles");
    pump(400);
    expect(!ui_back(), "Back on the consoles row has nothing to go back to (the remote's Back exits)");

    /* the D-pad and the left stick move along the row; a console tile selects that console */
    int sel0 = app_selected();
    dpad(ABS_HAT0X, 1);
    pump(300);
    expect(home_index() == sel0 + 1 && app_selected() == sel0 + 1,
           "D-pad RIGHT moves to the next console and selects it");
    shot("home-next");
    pad_ev(EV_ABS, ABS_X, 0);
    pump(120);
    pad_ev(EV_ABS, ABS_X, 128);
    pump(200);
    expect(home_index() == sel0 && app_selected() == sel0, "the left stick steps like the D-pad");
    pad_ev(EV_ABS, ABS_X, 255);
    pump(800);
    pad_ev(EV_ABS, ABS_X, 128);
    pump(200);
    expect(home_index() == app_host_count() && app_selected() == app_host_count() - 1,
           "holding the stick repeats, up to the Add tile at the end of the row");
    shot("home-add");
    key(SDLK_DOWN);
    expect(home_zone() == HOME_ROW && home_index() == app_host_count(),
           "the Add tile has no buttons or stream cards under it: DOWN stays on the tile");
    for (int i = 0; i < app_host_count(); i++) key(SDLK_LEFT);
    expect(home_index() == 0, "LEFT walks back to the first console");

    /* the touchpad is the console's: in the UI it does nothing */
    int idx0 = home_index();
    home_zone_t zone0 = home_zone();
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 0);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 80);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 80);
    pump(40);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 300);
    pump(40);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(40);
    expect(home_index() == idx0 && home_zone() == zone0, "on Home the touchpad does nothing");

    /* a quick card jumps to its setting; settings change in place and are saved */
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    pump(400);
    expect(home_section() == HOME_SETTINGS && home_index() == 0 && home_zone() == HOME_PANEL && home_item() == 4,
           "the Smooth playback card jumps to its row in Stream settings");
    stream_settings_t *st = &config_get()->stream;
    expect(st->smooth_ms == 100 && config_stream_preset(false) == PRESET_BALANCED,
           "Balanced starts with 100 ms smoothing and improved pacing");
    key(SDLK_RIGHT);
    expect(st->smooth_ms == 150 && config_stream_preset(false) == PRESET_CUSTOM && home_stream_row_visible(3),
           "RIGHT on Smooth playback raises the limit and exposes manual controls");
    key(SDLK_LEFT);
    key(SDLK_UP); /* Codec: the fine rows Quality and Bitrate are Custom-only */
    expect(home_item() == 2 && !home_stream_row_visible(1) && !home_stream_row_visible(3),
           "the default preset (Balanced) shows Preset, Codec and Smooth playback only");
    int codec0 = (int)st->codec;
    key(SDLK_RIGHT);
    bool to_hdr = st->codec == CODEC_H265_HDR && st->hdr;
    key(SDLK_RIGHT);
    bool stays = st->codec == CODEC_H265_HDR;
    key(SDLK_LEFT);
    key(SDLK_LEFT);
    bool to_h264 = st->codec == CODEC_H264 && !st->hdr;
    expect(codec0 == CODEC_H265 && to_hdr && stays && to_h264,
           "the codec row steps H.264 / H.265 / HDR with LEFT/RIGHT (HDR = the H.265 HDR profile)");
    key(SDLK_RIGHT); /* back to H.265 */
    key(SDLK_UP);
    expect(home_item() == 0, "UP from Codec reaches the Preset row, the hidden Quality row is skipped");
    key(SDLK_RIGHT); /* Balanced -> High quality */
    expect(st->height == 1080 && st->fps == 60 && st->bitrate_kbps == 20000 && !st->custom,
           "RIGHT on Preset picks High quality at 1080p60 and 20 Mbps");
    home_check("lab-preset-high");
    expect(find_btn(lv_scr_act(), "High quality" BULLET "1080p60" BULLET "20 Mbps") != NULL,
           "High quality shows the complete resolution and bitrate on the Stream tile");
    key(SDLK_RIGHT); /* -> Custom */
    expect(st->custom && home_stream_row_visible(1) && home_stream_row_visible(3),
           "RIGHT again reaches Custom, which shows Quality and Bitrate");
    for (int j = 0; j < 3; ++j) key(SDLK_DOWN);
    key(SDLK_LEFT);
    expect(home_item() == 1 && st->fps == 30 && st->height == 1080, "LEFT on Quality drops to 1080p30");
    key(SDLK_RIGHT);
    key(SDLK_DOWN);
    key(SDLK_LEFT);
    for (int i = 0; i < 25 && st->bitrate_kbps != 19000; i++) pump(20); /* a loaded runner drains the key late */
    expect(st->codec == CODEC_H265 && st->bitrate_kbps == 19000, "LEFT on the bitrate bar lowers it by 1 Mbps");
    key(SDLK_RIGHT);
    pump(500);
    for (int i = 0; i < 14; i++) key(SDLK_RIGHT); /* held: the remote repeats faster than 400 ms */
    for (int i = 0; i < 25 && st->bitrate_kbps != 50000; i++) pump(20);
    int held_up = st->bitrate_kbps;
    pump(500);
    for (int i = 0; i < 12; i++) key(SDLK_LEFT);
    for (int i = 0; i < 25 && st->bitrate_kbps != 25000; i++) pump(20);
    expect(held_up == 50000 && st->bitrate_kbps == 25000,
           "a held key speeds the bitrate up (1, then 2, then 5 Mbps a step), both ways");
    shot("settings-custom");
    home_check("lab-preset-custom");
    key(SDLK_UP);
    key(SDLK_UP);
    key(SDLK_UP);
    key(SDLK_UP);
    key(SDLK_LEFT); /* Custom -> High quality: the fine rows go away again */
    expect(st->height == 1080 && st->fps == 60 && st->bitrate_kbps == 20000 && !st->custom &&
               !home_stream_row_visible(1) && !home_stream_row_visible(3),
           "a preset picked again hides Quality and Bitrate");
    pad_btn(0x131); /* Cross on Preset cycles to Custom ... */
    bool custom_again = st->custom && home_stream_row_visible(3);
    pad_btn(0x131); /* ... and on to 720p60 */
    expect(custom_again && st->width == 1280 && st->height == 720 && st->fps == 60 && st->bitrate_kbps == 10000 &&
               st->codec == CODEC_H264 && !home_stream_row_visible(1),
           "Cross cycles from Custom to 720p60 H.264 at 10 Mbps");
    home_check("lab-preset-720");
    key(SDLK_RIGHT);
    expect(!st->custom && st->width == 1920 && st->height == 1080 && st->bitrate_kbps == 10000 &&
               st->codec == CODEC_H265,
           "RIGHT from 720p60 lands on Balanced again");
    home_check("lab-preset-balanced");
    shot("settings-edited");
    pump(1000); /* the debounced save */
    config_load();
    expect(config_get()->stream.smooth_ms == 100 && config_get()->stream.codec == CODEC_H265 &&
               !config_get()->stream.custom && config_get()->stream.bitrate_kbps == 10000,
           "settings edited on Home are saved");
    pad_btn(0x132);
    key(SDLK_RIGHT);
    key(SDLK_DOWN);
    bool r0 = config_get()->input.rumble;
    config_get()->input.rumble = !r0; /* the stream menu has changed it */
    home_settings_refresh();
    key(r0 ? SDLK_RIGHT : SDLK_LEFT);
    expect(config_get()->input.rumble == r0, "one key changes Feedback after a stream menu edit");
    pad_btn(0x131);
    bool flipped = config_get()->input.rumble == !r0;
    key(SDLK_LEFT);
    bool off = !config_get()->input.rumble;
    key(SDLK_RIGHT);
    expect(home_index() == 1 && flipped && off && config_get()->input.rumble,
           "Controller: Cross flips Rumble, LEFT/RIGHT set it off/on");
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    expect(home_item() == 2 && config_get()->input.touchpad && config_get()->input.touch_mode == PAD_TOUCH_PRESS,
           "Controller defaults to On press");
    home_check("lab-controller-tap-guard");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 23);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 720);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 330);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pump(120);
    expect(find_visible_text(home_root(), "Touching") && find_visible_text(home_root(), "Released") &&
               find_visible_text(home_root(), "Ignored") && !session_active_host(),
           "the Controller check separates finger contact from the button without a console session");
    home_check("lab-controller-touch");
    pad_ev(EV_KEY, 0x13d, 1);
    pump(100);
    expect(find_visible_text(home_root(), "Pressed") && find_visible_text(home_root(), "Click + touch") &&
               find_visible_text(home_root(), "Left press"),
           "the Controller check shows a physical click with its contact");
    home_check("lab-controller-click");
    pad_ev(EV_KEY, 0x13d, 0);
    pump(100);
    expect(find_visible_text(home_root(), "Released") && find_visible_text(home_root(), "Ignored"),
           "releasing the click while still resting stops both the click and contact");
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1860);
    pump(100);
    expect(find_visible_text(home_root(), "Ignored") && find_visible_text(home_root(), "Released"),
           "On press ignores long swipes after physical release");
    pad_btn(0x131);
    expect(config_get()->input.touch_mode == PAD_TOUCH_CLICK_ONLY && !config_get()->input.touchpad,
           "Cross chooses Click only without enabling positions");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(80);
    tap(840, 718);
    pump(400);
    expect(config_get()->input.touch_mode == PAD_TOUCH_SMART && config_get()->input.touchpad,
           "the second segment selects Smart and allows deliberate swipes");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 24);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1730);
    pump(90);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 765);
    pump(100);
    expect(find_visible_text(home_root(), "Touch only") && find_visible_text(home_root(), "Released") &&
               find_visible_text(home_root(), "Swipe left"),
           "the Controller check reports a swipe separately from a click");
    home_check("lab-controller-smart");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(100);
    pump(400);
    tap(680, 718);
    pump(400);
    expect(config_get()->input.touch_mode == PAD_TOUCH_NATIVE && config_get()->input.touchpad,
           "a direct tap on Native selects it");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 25);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 320);
    pad_ev(EV_ABS, ABS_MT_SLOT, 1);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 26);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1600);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 460);
    pump(100);
    expect(find_visible_text(home_root(), "2 touches") && find_visible_text(home_root(), "Two fingers"),
           "Native preview reports both independent contacts");
    home_check("lab-controller-native");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_ABS, ABS_MT_SLOT, 0);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(80);
    key(SDLK_RIGHT);
    expect(config_get()->input.touch_mode == PAD_TOUCH_SMART, "Right steps from Native to Smart");
    tap(1000, 718);
    pump(400);
    expect(config_get()->input.touch_mode == PAD_TOUCH_PRESS && config_get()->input.touchpad,
           "the third segment restores On press");

    /* the right stick scrolls the log on its panel (enough lines to scroll through first) */
    for (int i = 0; i < 60; i++) log_event(LOG_INFO, "TEST", "line %d of a long log", i);
    pad_btn(0x132);
    key(SDLK_RIGHT);
    key(SDLK_RIGHT);
    pump(300);
    lv_obj_t *log = ui_scroll_fallback();
    expect(home_index() == 3 && log != NULL, "the Log panel's console is what the right stick scrolls");
    if (log) {
        lv_obj_scroll_to_y(log, LV_COORD_MAX, LV_ANIM_OFF);
        pump(50);
        lv_obj_t *text = lv_obj_get_child(log, 0);
        int big = lv_font_get_line_height(lv_obj_get_style_text_font(text, 0));
        shot("lab-log-large");
        tap(1680, 498);
        pump(200);
        int small = lv_font_get_line_height(lv_obj_get_style_text_font(text, 0));
        expect(small < big && lv_obj_get_scroll_bottom(log) <= 1 && home_zone() == HOME_PANEL,
               "tapping the Log size control fits more lines and follows the latest event");
        shot("lab-log-compact");
        pad_btn(0x131);
        pump(200);
        expect(lv_font_get_line_height(lv_obj_get_style_text_font(text, 0)) == big &&
                   lv_obj_get_scroll_bottom(log) <= 1,
               "Cross restores larger Log text without losing the newest event");
        lv_coord_t y0 = lv_obj_get_scroll_y(log);
        pad_ev(EV_ABS, ABS_RZ, 0);
        pump(600);
        pad_ev(EV_ABS, ABS_RZ, 128);
        pump(100);
        expect(lv_obj_get_scroll_y(log) < y0 - 300, "right stick scrolls the log");
        shot("log-scrolled");
        lv_obj_scroll_to_y(log, LV_COORD_MAX, LV_ANIM_OFF);
        pump(100);
        lv_coord_t start = lv_obj_get_scroll_y(log);
        slide(500, 540, 500, 820);
        lv_coord_t older = lv_obj_get_scroll_y(log);
        expect(older < start, "drag down to scroll to older Log lines");
        log_event(LOG_INFO, "TEST", "new event while reading older lines");
        pump(500);
        expect(lv_obj_get_scroll_y(log) == older, "a new event does not pull the Log away from the reader");
        slide(500, 820, 500, 540);
        expect(lv_obj_get_scroll_y(log) > older, "drag up to return to newer Log lines");
        if (home_zone() != HOME_ROW) home_back();
        pump(300);
    }

    /* About: the Diagnostics switch (the focus skips the info rows) turns probe mode on and off */
    key(SDLK_RIGHT);
    pump(300);
    if (log) {
        lv_obj_t *label = lv_obj_get_child(log, 0);
        for (int i = 0; i < 250; i++) log_event(LOG_INFO, "TEST", "ring entry %03d", i);
        pump(300);
        expect(!strstr(lv_label_get_text(label), "ring entry"), "hidden Log defers label layout");
        key(SDLK_LEFT);
        pump(300);
        const char *lines = lv_label_get_text(label);
        const char *first = strstr(lines, "ring entry 010"), *last = strstr(lines, "ring entry 249");
        expect(first && last && first < last && !strstr(lines, "ring entry 009"),
               "opening Log shows the latest 240 queued lines in order");
        int h =
            lv_font_get_line_height(lv_obj_get_style_text_font(label, 0)) + lv_obj_get_style_text_line_space(label, 0);
        lv_obj_scroll_to_y(log, 90 * h, LV_ANIM_OFF);
        pump(250);
        int read_y = lv_obj_get_scroll_y(log);
        tap(1680, 498);
        pump(200);
        int compact_h =
            lv_font_get_line_height(lv_obj_get_style_text_font(label, 0)) + lv_obj_get_style_text_line_space(label, 0);
        expect(compact_h < h && lv_obj_get_scroll_y(log) == 90 * compact_h,
               "the compact Log keeps the same entry at the top");
        key(SDLK_RETURN);
        pump(200);
        expect(lv_obj_get_scroll_y(log) == read_y, "OK restores the larger Log at the original entry");
        for (int j = 250; j < 255; ++j) log_event(LOG_INFO, "TEST", "ring entry %03d", j);
        pump(300);
        expect(lv_obj_get_scroll_y(log) == read_y - 5 * h,
               "a full log keeps the same entry in view after five evictions");
        lv_obj_scroll_to_y(log, LV_COORD_MAX, LV_ANIM_OFF);
        for (int i = 0; i < 18; ++i)
            log_event(LOG_INFO, "TEST",
                      "Sample %02d. Check that a long event remains readable when the text wraps and the "
                      "log changes size. End %02d.",
                      i, i);
        log_event(LOG_WARN, "TEST", "Example warning. Check your network connection and try again.");
        log_event(LOG_OK, "TEST", "Sample complete.");
        pump(350);
        expect(strstr(lv_label_get_text(label), "End 17.") && lv_obj_get_scroll_bottom(log) <= 1,
               "long Log messages retain their ending and follow the latest entry");
        shot("lab-log-example");
        lv_obj_scroll_to_y(log, lv_obj_get_scroll_y(log) - 8 * h, LV_ANIM_OFF);
        pump(220);
        int wrapped_y = lv_obj_get_scroll_y(log);
        tap(1680, 498);
        pump(150);
        tap(1680, 498);
        pump(150);
        expect(abs(lv_obj_get_scroll_y(log) - wrapped_y) <= h && lv_obj_get_scroll_bottom(log) > 0,
               "resizing wrapped Log text keeps the current entry within one line");
        if (home_zone() != HOME_ROW) home_back();
        key(SDLK_RIGHT);
        pump(300);
    }
    key(SDLK_DOWN);
    pad_btn(0x131);
    expect(home_index() == 4 && home_item() == 4 && log_probe_on() && config_get()->debug.probe,
           "About: Diagnostics is where the focus enters, Cross turns probe mode on");
    expect(find_btn(home_root(), "Hotaru Lab X2 " HOTARU_VERSION) != NULL,
           "About identifies the version from appinfo.json");
    shot("settings-about");
    shot("lab-log-about");
    key(SDLK_UP);
    bool left = home_zone() != HOME_PANEL; /* only info rows above it: UP leaves the panel */
    key(SDLK_DOWN);
    pad_btn(0x131);
    expect(left && home_item() == 4 && !log_probe_on() && !config_get()->debug.probe,
           "UP leaves the panel (only info rows above); back on Diagnostics, Cross turns it off again");
    pad_btn(0x132);
    {
        stream_settings_t saved = config_get()->stream;
        lab_settings_t *lab = &config_get()->lab;
        key(SDLK_RIGHT);
        key(SDLK_DOWN);
        pump(650);
        home_check("lab-settings");
        expect(home_index() == 5 && home_item() == 0 && lab->route == LAB_AUTO && lab->feedback && lab->audio_fec &&
                   lab->recovery && !lab->reorder_ms && !lab->overlay && lab->logging,
               "One Lab tile opens on the engine with the saved defaults");
        expect(!lab->core && lab->improved && !lab->adaptive && lab->udp_exact && lab->compact && lab->transparent,
               "Existing users keep Lab X with compact, transparent Health when enabled");
        expect(find_visible_text(lv_scr_act(), "Streaming engine") && find_visible_text(lv_scr_act(), "Connection") &&
                   find_visible_text(lv_scr_act(), "Stream Health") &&
                   find_visible_text(lv_scr_act(), "Restore Lab defaults"),
               "Both columns are visible without scrolling");
        key(SDLK_LEFT);
        expect(home_item() == 0 && !lab->core, "Left edge does not edit the engine");
        pad_btn(0x131);
        /* Exercise every edge and help panel without changing any preference. */
        lab_settings_t unchanged = *lab;
        bool reachable = true;
        for (int i = 0; i < 7; ++i) {
            if (i) key(SDLK_DOWN);
            overflow_check(lv_scr_act());
            reachable = reachable && home_item() == i;
            key(SDLK_RIGHT);
            overflow_check(lv_scr_act());
            reachable = reachable && home_item() == i + 7;
            key(SDLK_LEFT);
        }
        expect(reachable && !memcmp(&unchanged, lab, sizeof(unchanged)),
               "All 14 Lab controls are reachable without edits");
        for (int i = 0; i < 6; ++i) key(SDLK_UP);
        home_check("lab-engine");
        expect(lab->core && find_visible_text(lv_scr_act(), "Saved for Lab X"), "Core explains when LAN options apply");
        key(SDLK_RIGHT);
        key(SDLK_RIGHT);
        bool experiments = home_item() == 17;
        for (int n = 18; n <= 21; ++n) {
            key(SDLK_DOWN);
            overflow_check(lv_scr_act());
            experiments = experiments && home_item() == n;
        }
        expect(experiments && !memcmp(&unchanged, lab, sizeof(unchanged)),
               "all new Lab controls are reachable without edits");
        for (int n = 21; n > 17; --n) key(SDLK_UP);
        key(SDLK_LEFT);
        expect(home_item() == 7 && lab->route == LAB_AUTO, "Arrows move to Connection without changing it");
        key(SDLK_UP);
        expect(home_zone() == HOME_ROW, "Up leaves the second column at the top");
        key(SDLK_RIGHT);
        expect(home_index() == 5, "Lab is the last settings tile");
        home_check("lab-overview");
        key(SDLK_DOWN);
        key(SDLK_DOWN);
        key(SDLK_DOWN);
        key(SDLK_RETURN);
        key(SDLK_DOWN);
        key(SDLK_RETURN);
        home_check("lab-grid");
        key(SDLK_RETURN);
        key(SDLK_UP);
        key(SDLK_RETURN);
        pad_btn(0x132);
        expect(!lab->adaptive && !lab->overlay && lab->core, "Remote OK changes and restores only the selected switch");
        key(SDLK_DOWN);
        key(SDLK_RIGHT);
        for (int i = 0; i < 5; ++i) key(SDLK_RETURN);
        expect(lab->route == LAB_LAN_ONLY && lab->core, "OK cycles all four routes and retains the selected engine");
        key(SDLK_DOWN);
        for (int i = 0; i < 6; ++i) pad_btn(0x131);
        home_check("lab-network");
        expect(lab->reorder_ms == 8 && lab->route == LAB_LAN_ONLY, "Cross cycles reordering from Auto through 32 ms");
        for (int i = 0; i < 4; ++i) {
            key(SDLK_DOWN);
            pad_btn(0x131);
            overflow_check(lv_scr_act());
        }
        expect(!lab->feedback && !lab->audio_fec && !lab->recovery && !lab->udp_exact && lab->core,
               "Lab X switches are independent and editable with Core selected");
        key(SDLK_LEFT);
        expect(home_item() == 5, "Left keeps the same grid row");
        pad_btn(0x131);
        key(SDLK_UP);
        pad_btn(0x131);
        expect(!lab->compact && !lab->transparent && !lab->overlay, "Presentation toggles do not enable Stream Health");
        key(SDLK_UP);
        pad_btn(0x131);
        home_check("lab-health");
        key(SDLK_UP);
        pad_btn(0x131);
        home_check("lab-playback");
        key(SDLK_UP);
        pad_btn(0x131);
        expect(!lab->improved && lab->adaptive && config_get()->stream.smooth_ms == saved.smooth_ms,
               "Auto leaves manual timing intact with improved pacing disabled");
        for (int i = 0; i < 5; i++) key(SDLK_DOWN);
        pad_btn(0x131);
        home_check("lab-logging");
        key(SDLK_RIGHT);
        key(SDLK_DOWN);
        expect(home_item() == 15 && lab->overlay && !lab->logging, "Down from Restore selects UI performance");
        key(SDLK_RIGHT);
        expect(home_item() == 16, "Right selects UI monitor");
        key(SDLK_UP);
        expect(home_item() == 13, "Up returns to Restore without changing settings");
        home_check("lab-defaults");
        pad_btn(0x131);
        pump(550);
        shot("lab-restore");
        pad_btn(0x132);
        pump(500);
        expect(lab->overlay && !lab->logging && !lab->feedback, "Cancel keeps custom Lab choices");
        pad_btn(0x131);
        pump(550);
        key(SDLK_RIGHT);
        pad_btn(0x131);
        pump(550);
        expect(!lab->core && !lab->adaptive && lab->improved && lab->udp_exact && lab->compact && lab->transparent,
               "Restore resets engine, monitoring and playback extensions");
        expect(!lab->overlay && lab->logging && lab->feedback && lab->audio_fec && lab->recovery &&
                   lab->route == LAB_AUTO && !lab->reorder_ms && !memcmp(&saved, &config_get()->stream, sizeof(saved)),
               "Confirm restores only Lab settings");
        expect(find_visible_text(lv_scr_act(), "Lab X only") != NULL, "Restore refreshes the Lab X status");
        pad_btn(0x132);
        key(SDLK_LEFT);
        key(SDLK_LEFT);
        expect(home_index() == 3 && !find_visible_text(lv_scr_act(), "Streaming engine"),
               "Back leaves Lab and removes its help card");
    }
    pad_btn(0x134);
    pump(400);

    pad_unplug();
    pump(100);
    expect(input_pad_state() == PAD_OFFLINE, "unplug -> offline");
    shot("pad-offline");
    pad_plug("event12");
    expect(sticks_delay_grab(ABS_Z, ABS_RZ), "uhid waits for both ends of both sticks before grabbing");
    setenv("SHIM_PAD_AXIS", "16", 1); /* ABS_HAT0X */
    setenv("SHIM_PAD_VALUE", "-1", 1);
    expect(!gamepad_try_acquire() && input_pad_capture() == CAPTURE_WAIT_KEYS, "a held D-pad delays capture");
    unsetenv("SHIM_PAD_AXIS");
    unsetenv("SHIM_PAD_VALUE");
    pump(240);
    expect(input_pad_state() == PAD_ONLINE && input_pad_capture() == CAPTURE_READY,
           "D-pad release captured within 240 ms");

    /* the low-battery pill's tick: the first reading 3 s into a stream, the pill up for 6 s, every 2 minutes
     * from 10% down, nothing while the pad charges, a fresh start per stream and per controller */
    {
        char last[96] = "";
        fake_sysfs_supply("event12", "capacity", "20");
        int n0 = batt_pump(2900, true, last, sizeof(last));
        int n1 = batt_pump(200, true, last, sizeof(last));
        expect(n0 == 0 && n1 == 1 && strcmp(strstr(last, "Controller"), "Controller battery 20%") == 0,
               "the first reading comes 3 s into the stream; at 20% the pill shows the level, and only that");
        batt_pump(5800, true, last, sizeof(last));
        bool up = batt_notice_visible();
        batt_pump(200, true, last, sizeof(last));
        expect(up && !batt_notice_visible(), "the pill stays up for 6 s");
        fake_sysfs_supply("event12", "capacity", "10");
        int n10 = batt_pump(24000, true, last, sizeof(last));
        expect(n10 == 1 && strstr(last, "Controller battery 10%"), "the next reading, 30 s on, warns at 10%");
        int rep = batt_pump(120000, true, last, sizeof(last));
        expect(rep == 1, "at 10% the pill comes back 2 minutes later");
        fake_sysfs_supply("event12", "status", "Charging");
        int chg = batt_pump(150000, true, last, sizeof(last));
        fake_sysfs_supply("event12", "status", "Discharging");
        int off = batt_pump(31000, true, last, sizeof(last));
        expect(chg == 0 && off == 1, "nothing while the pad charges; off the charger, 10% warns again");
        batt_notice_tick(false);
        bool gone = !batt_notice_visible();
        int again = batt_pump(3100, true, last, sizeof(last));
        expect(gone && again == 1, "the pill goes with the stream, and the next stream warns afresh");
        /* another controller during the stream, at 20%: the warnings at 10% were the last pad's */
        expect(batt_notice_visible(), "the outgoing controller still has a visible low battery warning");
        fake_sysfs_supply("event9", "capacity", "20");
        unsigned serial = input_pad_serial();
        pad_unplug();
        pump(100);
        pad_plug("event9");
        pump(1800);
        batt_notice_tick(true);
        expect(!batt_notice_visible(), "a controller change immediately dismisses the previous battery warning");
        int swap = batt_pump(3100, true, last, sizeof(last));
        expect(input_pad_serial() != serial && swap == 1 && strstr(last, "Controller battery 20%"),
               "a controller grabbed during the stream starts afresh: 20% warns for it");
        batt_notice_tick(false);
        fake_sysfs_supply("event9", "capacity", "60");
        fake_sysfs_supply("event12", "capacity", "60");
        pad_unplug();
        pump(100);
        pad_plug("event12");
        pump(1800);
        expect(input_pad_state() == PAD_ONLINE && !batt_notice_visible(), "... and the pad is back, the pill gone");
    }

    /* adaptive triggers through the pad's hidraw node: over Bluetooth only on hid-playstation (on webOS 6's
     * hid-generic a few output reports stop the pad's input), over USB on either; an effect again after
     * the pad was switched off and on */
    {
        char hr_dir[600];
        snprintf(hr_dir, sizeof(hr_dir), "%s/hidraw-dev", g_config_dir);
        setenv("HOTARU_HIDRAW_DIR", hr_dir, 1);
        setenv("SHIM_PAD_NAME", "DualSense Wireless Controller", 1);
        signal(SIGPIPE, SIG_IGN); /* a write to a FIFO with no reader is how a gone node fails here */
        uint8_t eff[11] = { 0x21, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 }, off[11] = { DS_TRIGGER_OFF };
        uint8_t buf[256];
        pad_unplug();
        pump(100);

        int rd;
        const char *bad_bus[] = { "missing", "0", "6" };
        for (size_t i = 0; i < sizeof(bad_bus) / sizeof(bad_bus[0]); i++) {
            setenv("SHIM_PAD_BUS", bad_bus[i], 1);
            rd = fake_sysfs_hid("event14", "playstation", hr_dir);
            pad_plug("event14");
            pump(1800);
            input_set_streaming(true);
            pad_ev(EV_KEY, 0x131, 1);
            pump(60);
            input_pad_t current;
            bool cross = input_pad_get(&current) && current.buttons == PAD_BTN_CROSS;
            input_triggers(eff, eff);
            expect(cross && rd >= 0 && hidraw_read(rd, buf, sizeof(buf)) == 0,
                   "unknown bus keeps input working without writing a USB trigger report");
            input_triggers_off();
            pad_ev(EV_KEY, 0x131, 0);
            pump(60);
            input_set_streaming(false);
            pad_unplug();
            pump(100);
            close(rd);
        }
        unsetenv("SHIM_PAD_BUS");
        rd = fake_sysfs_hid("event14", "hid-generic", hr_dir);
        pad_plug("event14");
        pump(1800);
        input_triggers(eff, eff);
        ssize_t n_gen = hidraw_read(rd, buf, sizeof(buf));
        expect(input_pad_state() == PAD_ONLINE && rd >= 0 && n_gen == 0,
               "a DualSense over Bluetooth on hid-generic (webOS 6): nothing goes to its hidraw node");
        input_triggers_off();
        pad_unplug();
        pump(100);
        close(rd);

        rd = fake_sysfs_hid("event14", "playstation", hr_dir);
        pad_plug("event14");
        pump(1800);
        input_triggers(off, eff);
        ssize_t n_bt = hidraw_read(rd, buf, sizeof(buf));
        bool bt_ok = n_bt == 78 && buf[0] == 0x31 && buf[13] == 0x21 && buf[24] == DS_TRIGGER_OFF;
        input_triggers(off, eff);
        ssize_t n_same = hidraw_read(rd, buf, sizeof(buf));
        expect(bt_ok && n_same == 0,
               "on hid-playstation over Bluetooth the effect goes out as one 78-byte 0x31 report, and only once");
        close(rd); /* the node goes: the off write when the pad leaves fails */
        pad_unplug();
        pump(100);
        rd = fake_sysfs_hid("event14", "playstation", hr_dir);
        pad_plug("event14");
        pump(1800);
        ssize_t n_back = hidraw_read(rd, buf, sizeof(buf));
        bool back = n_back == 78 && buf[13] == 0x21;
        input_triggers(off, eff);
        ssize_t n_again = hidraw_read(rd, buf, sizeof(buf));
        expect(
            back && n_again == 0,
            "a pad switched off and on gets the last effect again when its node opens, without the game resending it");
        input_triggers_off();
        ssize_t n_off = hidraw_read(rd, buf, sizeof(buf));
        expect(n_off == 78 && buf[13] == DS_TRIGGER_OFF && buf[24] == DS_TRIGGER_OFF, "... and off frees both");
        /* the console's trigger effect intensity: Off frees the triggers and drops effects, a strength comes
         * back with the last effect */
        input_triggers(off, eff);
        (void)hidraw_read(rd, buf, sizeof(buf));
        input_triggers_power(TRIG_POWER_OFF);
        ssize_t n_poff = hidraw_read(rd, buf, sizeof(buf));
        bool freed = n_poff == 78 && buf[13] == DS_TRIGGER_OFF;
        input_triggers(off, eff);
        ssize_t n_drop = hidraw_read(rd, buf, sizeof(buf));
        expect(freed && n_drop == 0,
               "with the console's trigger intensity Off the triggers go free and effects are dropped");
        input_triggers_power(TRIG_POWER_MEDIUM);
        ssize_t n_med = hidraw_read(rd, buf, sizeof(buf));
        expect(n_med == 78 && buf[13] == 0x21 && buf[3 + 36] == DS_POWER_MEDIUM,
               "at Medium the last effect comes back, with Medium's strength in the report");
        input_triggers_power(TRIG_POWER_STRONG);
        (void)hidraw_read(rd, buf, sizeof(buf));
        input_triggers_off();
        (void)hidraw_read(rd, buf, sizeof(buf));
        pad_unplug();
        pump(100);
        close(rd);

        setenv("SHIM_PAD_BUS", "3", 1);
        rd = fake_sysfs_hid("event14", "hid-generic", hr_dir);
        pad_plug("event14");
        pump(1800);
        input_triggers(off, eff);
        ssize_t n_usb = hidraw_read(rd, buf, sizeof(buf));
        expect(n_usb == 48 && buf[0] == 0x02 && buf[11] == 0x21,
               "over USB the driver does not matter: a 48-byte 0x02 report");
        input_triggers_off();
        pad_unplug();
        pump(100);
        close(rd);
        unsetenv("SHIM_PAD_BUS");
        unsetenv("SHIM_PAD_NAME");
        unsetenv("HOTARU_HIDRAW_DIR");
        signal(SIGPIPE, SIG_DFL);
        pad_plug("event12");
        pump(1800);
        expect(input_pad_state() == PAD_ONLINE, "... and the DualShock 4 is back");
    }
    pad_unplug();
    pump(100);
    setenv("SHIM_PAD_NAME", "DualSense Wireless Controller", 1);
    pad_plug("event13");
    pump(1800);
    bool ds = input_pad_state() == PAD_ONLINE && strstr(input_pad_name(), "DualSense") && !input_pad_rumbles() &&
              !input_pad_touches();
    expect(!input_pad_battery(&pct) && !home_pad_battery()[0],
           "a DualSense reports no battery (hid-generic: no power_supply), so the card hides it");
    pad_unplug();
    pump(100);
    /* webOS 11's virtual "Smart Remote RCU Input" is the TV's own and passes the bitmap check on the TV (keys
     * 0x100..0x153, ABS_X/Y): the scan skips it by name, before the check, and grabs nothing */
    setenv("SHIM_PAD_NAME", "Smart Remote RCU Input", 1);
    pad_plug("event13");
    pump(1800);
    bool rcu = input_pad_state() != PAD_ONLINE;
    pad_unplug();
    pump(100);
    expect(rcu, "LG's Smart Remote RCU Input is the TV's own: not grabbed as a gamepad");
    unsetenv("SHIM_PAD_NAME");
    pad_plug("event12");
    pump(1800);
    expect(ds && input_pad_rumbles() && input_pad_touches(),
           "a DualSense on webOS 6 cannot rumble and its touchpad only clicks; a DualShock 4 does both");

    /* A DualSense on webOS 11 binds hid-playstation: the standard Linux layout. BTN_THUMBR without
     * BTN_C / BTN_Z at grab tells it apart; every code is normalised to LG's uhid order before the
     * tables */
    pad_unplug();
    pump(100);
    setenv("SHIM_PAD_NAME", "DualSense Wireless Controller", 1);
    setenv("SHIM_PAD_LAYOUT", "linux", 1);
    pad_plug("event13");
    expect(sticks_delay_grab(ABS_RX, ABS_RY), "Linux waits for both ends of both sticks before grabbing");
    expect(evdev_name_lengths(g_pad_r, "DualSense Wireless Controller"), "evdev respects the requested pad name size");
    pump(1800);
    input_set_streaming(true); /* the presses below stay out of Home */
    expect(evdev_overruns(g_pad_w), "inject two overrun markers before the standard input tests");
    pump(60);
    input_pad_t neutral;
    expect(input_pad_get(&neutral) && !neutral.buttons && !neutral.l2 && !neutral.r2,
           "the overrun counters do not inject a button or trigger");
    expect(input_pad_rumbles() && !input_pad_touches(),
           "standard layout: rumble reaches the app, the touchpad is not on the pad's own node");
    static const struct {
        int code;
        uint32_t btn;
    } std_btns[] = { { 0x130, PAD_BTN_CROSS },  { 0x131, PAD_BTN_CIRCLE }, { 0x133, PAD_BTN_TRIANGLE },
                     { 0x134, PAD_BTN_SQUARE }, { 0x136, PAD_BTN_L1 },     { 0x137, PAD_BTN_R1 },
                     { 0x13c, PAD_BTN_PS },     { 0x13d, PAD_BTN_L3 },     { 0x13e, PAD_BTN_R3 } };
    bool std_ok = input_pad_state() == PAD_ONLINE;
    input_pad_t p;
    for (size_t i = 0; i < sizeof(std_btns) / sizeof(std_btns[0]); i++) {
        pad_ev(EV_KEY, std_btns[i].code, 1);
        pump(60);
        bool got = input_pad_get(&p) && p.buttons == std_btns[i].btn;
        if (!got) printf("  0x%x -> 0x%x, want 0x%x\n", std_btns[i].code, p.buttons, std_btns[i].btn);
        std_ok = std_ok && got;
        pad_ev(EV_KEY, std_btns[i].code, 0);
        pump(60);
    }
    expect(std_ok, "standard layout: Cross, Circle, Triangle, Square, L1, R1, PS, L3, R3 read as themselves");
    /* each held past PAD_CHORD_MS: the trigger clicks are no buttons (LG's order has Create /
     * Options there), Create and Options (the menu chord) are themselves */
    static const struct {
        int code;
        uint32_t btn;
    } std_menu[] = { { 0x138, 0 }, { 0x139, 0 }, { 0x13a, PAD_BTN_SHARE }, { 0x13b, PAD_BTN_OPTIONS } };
    bool menu = true;
    for (size_t i = 0; i < sizeof(std_menu) / sizeof(std_menu[0]); i++) {
        pad_ev(EV_KEY, std_menu[i].code, 1);
        pump(200);
        bool got = input_pad_get(&p) && p.buttons == std_menu[i].btn;
        if (!got) printf("  0x%x -> 0x%x, want 0x%x\n", std_menu[i].code, p.buttons, std_menu[i].btn);
        menu = menu && got;
        pad_ev(EV_KEY, std_menu[i].code, 0);
        pump(60);
    }
    expect(menu, "standard layout: the L2 / R2 clicks are not Create / Options, which read as themselves");
    pad_ev(EV_ABS, ABS_Z, 255); /* triggers on Z / RZ, right stick on RX / RY (up is the minimum) */
    pad_ev(EV_ABS, ABS_RZ, 128);
    pad_ev(EV_ABS, ABS_RX, 255);
    pad_ev(EV_ABS, ABS_RY, 0);
    pump(60);
    bool axes = input_pad_get(&p) && p.l2 == 255 && p.r2 > 120 && p.r2 < 136 && p.right_x > 30000 && p.right_y < -30000;
    pad_ev(EV_ABS, ABS_Z, 0);
    pad_ev(EV_ABS, ABS_RZ, 0);
    pad_ev(EV_ABS, ABS_RX, 128);
    pad_ev(EV_ABS, ABS_RY, 128);
    pump(60);
    axes = axes && input_pad_get(&p) && p.l2 == 0 && p.r2 == 0 && p.right_x > -300 && p.right_x < 300;
    expect(axes, "standard layout: L2 / R2 on ABS_Z / RZ, the right stick on ABS_RX / RY");
    pad_unplug();
    pump(100);

    /* webOS 11 puts the DualSense's touchpad on a node of its own ("<name> Touchpad", the same
     * uniq): it is opened next to the pad, its click is the Touchpad button and its touches go
     * out in a PS5's 1919 x 1079 */
    char touch_node[640];
    snprintf(touch_node, sizeof(touch_node), "%s/event15", g_input_dir);
    unlink(touch_node);
    mkfifo(touch_node, 0600);
    int touch_r = open(touch_node, O_RDONLY | O_NONBLOCK), touch_w = open(touch_node, O_WRONLY | O_NONBLOCK);
    setenv("SHIM_TOUCH_NODE", touch_node, 1);
    pad_plug("event13");
    pump(1800);
    expect(evdev_name_lengths(touch_r, "DualSense Wireless Controller Touchpad"),
           "evdev respects the requested touchpad name size");
    expect(evdev_overruns(touch_w), "inject touch overrun markers before testing click and touch");
    bool touch_ok = input_pad_state() == PAD_ONLINE && input_pad_touches();
    struct input_event tev[3];
    memset(tev, 0, sizeof(tev));
    tev[0] = (struct input_event){ .type = EV_KEY, .code = BTN_LEFT, .value = 1 };
    if (write(touch_w, tev, sizeof(tev[0])) != (ssize_t)sizeof(tev[0])) printf("touch write failed\n");
    pump(200);
    bool click = input_pad_get(&p) && p.buttons == PAD_BTN_TOUCHPAD;
    tev[0].value = 0;
    if (write(touch_w, tev, sizeof(tev[0])) != (ssize_t)sizeof(tev[0])) printf("touch write failed\n");
    pump(60);
    click = click && input_pad_get(&p) && p.buttons == 0;
    tev[0] = (struct input_event){ .type = EV_ABS, .code = ABS_MT_TRACKING_ID, .value = 7 };
    tev[1] = (struct input_event){ .type = EV_ABS, .code = ABS_MT_POSITION_X, .value = 1919 };
    tev[2] = (struct input_event){ .type = EV_ABS, .code = ABS_MT_POSITION_Y, .value = 1079 };
    if (write(touch_w, tev, sizeof(tev)) != (ssize_t)sizeof(tev)) printf("touch write failed\n");
    pump(60);
    bool touched = input_pad_get(&p) && p.touch_down && p.touch_x == 1919 && p.touch_y == 1079;
    struct input_event finger = { .type = EV_KEY, .code = 0x14a, .value = 1 }; /* BTN_TOUCH */
    expect(write(touch_w, &finger, sizeof(finger)) == (ssize_t)sizeof(finger), "send finger presence");
    pump(40);
    const input_settings_t press_mode = { .touchpad = true, .touch_mode = PAD_TOUCH_PRESS };
    expect(input_pad_for_stream(&p, &press_mode) && !p.touch_down && !p.buttons,
           "standard layout: a resting finger and BTN_TOUCH are not a physical click");
    struct input_event drag = { .type = EV_ABS, .code = ABS_MT_POSITION_X, .value = 5 };
    bool silent_drag = write(touch_w, &drag, sizeof(drag)) == (ssize_t)sizeof(drag);
    pump(40);
    silent_drag &= input_pad_for_stream(&p, &press_mode) && !p.touch_down && !p.touch_x && !p.touch_y && !p.buttons;
    drag.value = 1919;
    silent_drag &= write(touch_w, &drag, sizeof(drag)) == (ssize_t)sizeof(drag);
    pump(40);
    expect(silent_drag && input_pad_for_stream(&p, &press_mode) && !p.touch_down && !p.buttons,
           "standard layout: full-width swipes are silent in both directions without a physical click");
    finger.code = BTN_LEFT;
    expect(write(touch_w, &finger, sizeof(finger)) == (ssize_t)sizeof(finger), "press touchpad");
    pump(40);
    expect(input_pad_for_stream(&p, &press_mode) && p.touch_down && p.touch_x == 1919 && p.touch_y == 1079 &&
               p.buttons == PAD_BTN_TOUCHPAD,
           "standard layout: a stationary physical click includes the contact position");
    finger.value = 0;
    expect(write(touch_w, &finger, sizeof(finger)) == (ssize_t)sizeof(finger), "release touchpad");
    pump(40);
    expect(input_pad_for_stream(&p, &press_mode) && !p.buttons && !p.touch_down && !p.touch_x && !p.touch_y,
           "standard layout: click releases before finger lift");
    tev[0].value = -1;
    if (write(touch_w, tev, sizeof(tev[0])) != (ssize_t)sizeof(tev[0])) printf("touch write failed\n");
    pump(60);
    touched = touched && input_pad_get(&p) && !p.touch_down;
    expect(touch_ok && click, "webOS 11 DualSense: its Touchpad node is opened, the click is the Touchpad button");
    expect(touched, "webOS 11 DualSense: a touch reaches the session in a PS5's 1919 x 1079");
    close(touch_w);
    close(touch_r);
    unlink(touch_node);
    pump(1800);
    expect(input_pad_state() == PAD_ONLINE && !input_pad_touches(),
           "losing the Touchpad node keeps the pad, without touches");
    unsetenv("SHIM_TOUCH_NODE");
    pad_unplug();
    pump(100);

    /* and its motion sensors on one more ("<name> Motion Sensors", the same uniq): opened next to the
     * pad, each report turned into rad/s and g with the node's resolutions, with its own timestamp */
    char motion_node[640];
    snprintf(motion_node, sizeof(motion_node), "%s/event18", g_input_dir);
    unlink(motion_node);
    mkfifo(motion_node, 0600);
    int motion_r = open(motion_node, O_RDONLY | O_NONBLOCK), motion_w = open(motion_node, O_WRONLY | O_NONBLOCK);
    setenv("SHIM_MOTION_NODE", motion_node, 1);
    pad_plug("event13");
    pump(1800);
    expect(evdev_name_lengths(motion_r, "DualSense Wireless Controller Motion Sensors"),
           "evdev respects the requested motion sensor name size");
    expect(evdev_overruns(motion_w), "inject motion overrun markers before the first sample");
    pump(60);
    bool still = input_pad_get(&p) && !p.motion; /* nothing before its first report */
    struct input_event mev[5];
    memset(mev, 0, sizeof(mev));
    mev[0] = (struct input_event){ .type = EV_ABS, .code = ABS_Y, .value = 8192 };        /* 1 g down */
    mev[1] = (struct input_event){ .type = EV_ABS, .code = ABS_RX, .value = 90 * 1024 };  /* 90 degree/s */
    mev[2] = (struct input_event){ .type = EV_ABS, .code = ABS_RZ, .value = -45 * 1024 }; /* -45 degree/s */
    mev[3] = (struct input_event){ .type = EV_MSC, .code = MSC_TIMESTAMP, .value = 123456 };
    mev[4] = (struct input_event){ .type = EV_SYN, .code = SYN_REPORT, .value = 0 };
    if (write(motion_w, mev, sizeof(mev)) != (ssize_t)sizeof(mev)) printf("motion write failed\n");
    pump(60);
    bool first = input_pad_get(&p) && p.motion;
    uint32_t seq1 = p.motion_seq;
    bool values = first && fabsf(p.accel_y - 1.0f) < 0.001f && fabsf(p.accel_x) < 0.001f &&
                  fabsf(p.gyro_x - 1.5708f) < 0.001f && fabsf(p.gyro_z + 0.7854f) < 0.001f && p.motion_ts == 123456;
    mev[3].value = 127456;
    if (write(motion_w, &mev[3], 2 * sizeof(mev[0])) != (ssize_t)(2 * sizeof(mev[0]))) printf("motion write failed\n");
    pump(60);
    bool next = input_pad_get(&p) && p.motion_seq == seq1 + 1 && p.motion_ts == 127456;
    expect(still && values, "webOS 11 DualSense: its Motion Sensors node is opened, a report arrives in rad/s and g");
    expect(next, "each motion report is a new one, with the sensor's own timestamp");
    close(motion_w);
    close(motion_r);
    unlink(motion_node);
    pump(1800);
    expect(input_pad_state() == PAD_ONLINE && input_pad_get(&p) && !p.motion,
           "losing the Motion Sensors node keeps the pad, without motion");
    pad_unplug();
    pump(100);

    /* a Motion Sensors node of another controller (its uniq differs) is not this pad's */
    mkfifo(motion_node, 0600);
    motion_r = open(motion_node, O_RDONLY | O_NONBLOCK);
    motion_w = open(motion_node, O_WRONLY | O_NONBLOCK);
    setenv("SHIM_MOTION_UNIQ", "02:11:22:33:44:55", 1);
    pad_plug("event13");
    pump(1800);
    mev[3].value = 1;
    if (write(motion_w, &mev[3], 2 * sizeof(mev[0])) != (ssize_t)(2 * sizeof(mev[0]))) printf("motion write failed\n");
    pump(60);
    expect(input_pad_get(&p) && !p.motion, "a Motion Sensors node with another controller's uniq is left alone");
    unsetenv("SHIM_MOTION_UNIQ");
    unsetenv("SHIM_MOTION_NODE");
    pad_unplug();
    close(motion_w);
    close(motion_r);
    unlink(motion_node);
    pump(100);

    /* a Touchpad node of another controller (its uniq differs) is not this pad's */
    mkfifo(touch_node, 0600);
    touch_r = open(touch_node, O_RDONLY | O_NONBLOCK);
    touch_w = open(touch_node, O_WRONLY | O_NONBLOCK);
    setenv("SHIM_TOUCH_NODE", touch_node, 1);
    setenv("SHIM_TOUCH_UNIQ", "02:11:22:33:44:55", 1);
    pad_plug("event13");
    pump(1800);
    expect(input_pad_state() == PAD_ONLINE && !input_pad_touches(),
           "a Touchpad node with another controller's uniq is left alone");
    unsetenv("SHIM_TOUCH_UNIQ");
    pad_unplug();
    close(touch_w);
    close(touch_r);
    unlink(touch_node);
    unsetenv("SHIM_TOUCH_NODE");
    pump(100);

    /* the node can come after the pad has been grabbed: it is found then; a click held as it goes
     * is released with it */
    pad_plug("event13");
    pump(1800);
    bool none_yet = input_pad_state() == PAD_ONLINE && !input_pad_touches();
    mkfifo(touch_node, 0600);
    touch_r = open(touch_node, O_RDONLY | O_NONBLOCK);
    touch_w = open(touch_node, O_WRONLY | O_NONBLOCK);
    setenv("SHIM_TOUCH_NODE", touch_node, 1);
    pump(1800);
    expect(none_yet && input_pad_touches(), "a Touchpad node that appears after the grab is opened");
    tev[0] = (struct input_event){ .type = EV_KEY, .code = BTN_LEFT, .value = 1 };
    if (write(touch_w, tev, sizeof(tev[0])) != (ssize_t)sizeof(tev[0])) printf("touch write failed\n");
    pump(60);
    bool held_click = input_pad_get(&p) && (p.buttons & PAD_BTN_TOUCHPAD);
    close(touch_w);
    close(touch_r);
    unlink(touch_node);
    pump(200);
    expect(held_click && input_pad_state() == PAD_ONLINE && input_pad_get(&p) && !(p.buttons & PAD_BTN_TOUCHPAD),
           "a touchpad click held as its node goes is released");
    unsetenv("SHIM_TOUCH_NODE");
    pad_unplug();
    pump(100);

    /* A pad on the generic driver in raw HID order sends all of 0x130..0x13e (Mute on 0x13e):
     * BTN_C and BTN_Z keep it on LG's tables */
    setenv("SHIM_PAD_LAYOUT", "hid", 1);
    pad_plug("event13");
    pump(1800);
    static const struct {
        int code;
        uint32_t btn;
    } hid_btns[] = {
        { 0x130, PAD_BTN_SQUARE }, { 0x131, PAD_BTN_CROSS }, { 0x132, PAD_BTN_CIRCLE }, { 0x135, PAD_BTN_R1 }
    };
    bool hid_ok = input_pad_state() == PAD_ONLINE;
    for (size_t i = 0; i < sizeof(hid_btns) / sizeof(hid_btns[0]); i++) {
        pad_ev(EV_KEY, hid_btns[i].code, 1);
        pump(60);
        bool got = input_pad_get(&p) && p.buttons == hid_btns[i].btn;
        if (!got) printf("  0x%x -> 0x%x, want 0x%x\n", hid_btns[i].code, p.buttons, hid_btns[i].btn);
        hid_ok = hid_ok && got;
        pad_ev(EV_KEY, hid_btns[i].code, 0);
        pump(60);
    }
    expect(hid_ok, "raw HID order (0x130..0x13e with BTN_C / BTN_Z) stays on LG's table");
    input_set_streaming(false);
    pad_unplug();
    pump(100);
    unsetenv("SHIM_PAD_LAYOUT");
    unsetenv("SHIM_PAD_NAME");
    pad_plug("event12");
    pump(1800);

    /* A DualShock 3 on hid-sony: the Sixaxis layout at 0x120 (its own bit order), the D-pad as four
     * buttons with no hat, the triggers as pressures on 0x30/0x31, no force feedback, and no
     * touchpad even though axes at 0x35.. are named ABS_MT_* (docs/ds3-map-observed.txt) */
    pad_unplug();
    pump(100);
    setenv("SHIM_PAD_NAME", "Sony PLAYSTATION(R)3 Controller", 1);
    setenv("SHIM_PAD_LAYOUT", "ds3", 1);
    pad_plug("event13");
    expect(sticks_delay_grab(ABS_Z, ABS_RZ),
           "Sixaxis waits for both sticks without mistaking pressure axes for sticks");
    pump(1800);
    bool ds3 = input_pad_state() == PAD_ONLINE && strcmp(input_pad_title(), "DualShock 3") == 0 &&
               !input_pad_rumbles() && !input_pad_touches();
    expect(ds3, "a DualShock 3 is named, grabbed, cannot rumble and its pressures are not a touchpad");
    input_set_streaming(true); /* the presses below stay out of Home */
    static const struct {
        int code;
        uint32_t btn;
    } ds3_btns[] = { { 0x12e, PAD_BTN_CROSS },    { 0x12d, PAD_BTN_CIRCLE }, { 0x12f, PAD_BTN_SQUARE },
                     { 0x12c, PAD_BTN_TRIANGLE }, { 0x12a, PAD_BTN_L1 },     { 0x12b, PAD_BTN_R1 },
                     { 0x121, PAD_BTN_L3 },       { 0x122, PAD_BTN_R3 },     { 0x2c0, PAD_BTN_PS } };
    bool ds3_ok = true;
    for (size_t i = 0; i < sizeof(ds3_btns) / sizeof(ds3_btns[0]); i++) {
        pad_ev(EV_KEY, ds3_btns[i].code, 1);
        pump(60);
        bool got = input_pad_get(&p) && p.buttons == ds3_btns[i].btn;
        if (!got) printf("  0x%x -> 0x%x, want 0x%x\n", ds3_btns[i].code, p.buttons, ds3_btns[i].btn);
        ds3_ok = ds3_ok && got;
        pad_ev(EV_KEY, ds3_btns[i].code, 0);
        pump(60);
    }
    expect(ds3_ok, "a DualShock 3's Cross, Circle, Square, Triangle, L1, R1, L3, R3 and PS read as themselves");
    /* Select and Start are the stream-menu chord, held past PAD_CHORD_MS like Share and Options */
    static const struct {
        int code;
        uint32_t btn;
    } ds3_menu[] = { { 0x120, PAD_BTN_SHARE }, { 0x123, PAD_BTN_OPTIONS } };
    bool ds3_chord = true;
    for (size_t i = 0; i < sizeof(ds3_menu) / sizeof(ds3_menu[0]); i++) {
        pad_ev(EV_KEY, ds3_menu[i].code, 1);
        pump(200);
        ds3_chord = ds3_chord && input_pad_get(&p) && p.buttons == ds3_menu[i].btn;
        pad_ev(EV_KEY, ds3_menu[i].code, 0);
        pump(60);
    }
    expect(ds3_chord, "a DualShock 3's Select and Start read as Share and Options");
    /* its D-pad buttons: the bits now, and the UI key when streaming stops */
    pad_ev(EV_KEY, 0x124, 1);
    pump(60);
    bool dpad = input_pad_get(&p) && p.buttons == PAD_BTN_DPAD_UP;
    pad_ev(EV_KEY, 0x124, 0);
    pad_ev(EV_KEY, 0x125, 1);
    pump(60);
    dpad = dpad && input_pad_get(&p) && p.buttons == PAD_BTN_DPAD_RIGHT;
    pad_ev(EV_KEY, 0x125, 0);
    pump(60);
    expect(dpad, "a DualShock 3's D-pad buttons become the hat switch's bits");
    /* the triggers: travel on 0x30 / 0x31, whose 0..100 range in the shim is what says the grab read
     * them there and not on the node's absent ABS_RX / ABS_RY (50 of 100 -> 127 of 255) */
    pad_ev(EV_ABS, 0x30, 50);
    pad_ev(EV_ABS, 0x31, 25);
    pump(60);
    bool trig = input_pad_get(&p) && p.l2 > 125 && p.l2 < 130 && p.r2 > 61 && p.r2 < 66;
    pad_ev(EV_ABS, 0x30, 0);
    pad_ev(EV_ABS, 0x31, 0);
    /* and the right stick on ABS_Z / ABS_RZ, as on LG's order */
    pad_ev(EV_ABS, ABS_Z, 255);
    pump(60);
    trig = trig && input_pad_get(&p) && p.l2 == 0 && p.r2 == 0 && p.right_x > 30000;
    pad_ev(EV_ABS, ABS_Z, 128);
    pump(60);
    expect(trig, "a DualShock 3's triggers are pressures on 0x30 / 0x31, its right stick on Z / RZ");
    /* the same axes carry ABS_MT_* names (0x35 is Circle's pressure): they are not touches */
    pad_ev(EV_ABS, 0x35, 200);
    pad_ev(EV_ABS, 0x39, 3);
    pump(60);
    bool no_touch = input_pad_get(&p) && !p.touch_down && p.touch_x == 0;
    pad_ev(EV_ABS, 0x35, 0);
    pad_ev(EV_ABS, 0x39, -1);
    pump(60);
    expect(no_touch && input_pad_get(&p) && !p.touch_down,
           "a DualShock 3's ABS_MT_* pressure bytes never read as touches");
    input_set_streaming(false);
    while (home_index() > 0) key(SDLK_LEFT);
    pump(200);
    int ds3_i0 = home_index();
    pad_btn(0x125); /* D-pad right: the same key path as a hat switch */
    pump(300);
    expect(home_index() == ds3_i0 + 1, "a DualShock 3's D-pad steps Home like the hat switch");
    /* an Xbox Wireless Controller (vendor 0x045e) does not count as a DualShock 4: the DualShock 3 keeps the console */
    {
        char xbox_node[600];
        snprintf(xbox_node, sizeof(xbox_node), "%s/event21", g_input_dir);
        unlink(xbox_node);
        mkfifo(xbox_node, 0600);
        struct stat xbox_st;
        bool have_xbox_st = stat(xbox_node, &xbox_st) == 0;
        int xbox_r = open(xbox_node, O_RDONLY | O_NONBLOCK), xbox_w = open(xbox_node, O_WRONLY | O_NONBLOCK);
        setenv("SHIM_PAD2_NODE", xbox_node, 1);
        setenv("SHIM_PAD2_NAME", "Xbox Wireless Controller", 1);
        setenv("SHIM_PAD2_LAYOUT", "linux", 1);
        pump(3500);
        expect(input_pad_kind() == PAD_KIND_DS3 && have_xbox_st && shim_grabbed(xbox_st.st_dev, xbox_st.st_ino),
               "an Xbox Wireless Controller does not outrank a DualShock 3 and is held grabbed");
        close(xbox_w);
        close(xbox_r);
        unlink(xbox_node);
        unsetenv("SHIM_PAD2_NODE");
        unsetenv("SHIM_PAD2_NAME");
        unsetenv("SHIM_PAD2_LAYOUT");
        pump(200);
        expect(have_xbox_st && !shim_grabbed(xbox_st.st_dev, xbox_st.st_ino),
               "the held Xbox Wireless Controller grab is released when it is gone");
    }
    /* a vendor 0x057e pad with a non-standard name still gets Switch Pro kind, title and art (one predicate) */
    pad_unplug();
    pump(100);
    setenv("SHIM_PAD_NAME", "Nintendo Gamepad", 1);
    setenv("SHIM_PAD_LAYOUT", "nintendo", 1);
    pad_plug("event14");
    expect(sticks_delay_grab(ABS_RX, ABS_RY), "Switch Pro waits for both sticks before grabbing");
    pump(1800);
    expect(input_pad_state() == PAD_ONLINE && input_pad_kind() == PAD_KIND_SWITCH_PRO &&
               strcmp(input_pad_title(), "Switch Pro Controller") == 0 && art_pad(input_pad_kind()) == ART_PAD,
           "a vendor 0x057e pad with another name still gets Switch Pro kind, title and art");
    pad_unplug();
    pump(100);
    unsetenv("SHIM_PAD_LAYOUT");
    unsetenv("SHIM_PAD_NAME");
    pad_plug("event12");
    pump(1800);

    /* Add a console: Cross on the Add tile opens the full-screen flow over Home. It is focus
     * driven (every key comes from the sink, no LVGL group of its own), Home stops drawing under
     * it, and every step fits 1080p with its focus rings unclipped */
    while (home_index() < app_host_count()) key(SDLK_RIGHT);
    pump(300);
    pad_btn(0x131);
    pump(500);
    lv_obj_t *reg = ui_register_root();
    expect(ui_register_active() && reg && lv_obj_get_parent(reg) == lv_layer_top() &&
               ui_register_step() == REG_METHOD && g_in.group == ui_group() &&
               lv_obj_has_flag(home_root(), LV_OBJ_FLAG_HIDDEN),
           "Cross on the Add tile opens Add a console over Home, driven by the key sink");
    fails0 = g_fail;
    g_rings = g_rings_clipped = 0;
    reg_check("add-method");
    key(SDLK_DOWN);
    expect(ui_register_focus() == 1, "DOWN moves to the PSN way in");
    reg_check("add-method-psn");
    key(SDLK_UP);
    lv_obj_t *qr = find_type(reg, &lv_canvas_class);
    const char *url = app_reg_psn_url();
    expect(qr && ui_qr_ok(lv_obj_get_parent(qr)) &&
               !strncmp(url, "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?", 66) &&
               strstr(url, config_device_uid()) && !strchr(url, ' '),
           "the PSN sign-in shows the authorize URL (with the device UID) as a QR code");

    /* the PIN path: the console, the PSN account (no ID stored yet), the address, the PIN */
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_KIND, "Cross on the PIN way in: which console");
    reg_check("add-kind");
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_ACCOUNT && config_psn_count() == 0,
           "with no PSN account ID stored, PIN pairing asks for it first");
    reg_check("add-account");
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    expect(ui_register_focus() == 2, "Type the account ID shows its field and moves onto it");
    key(SDLK_RETURN);
    lv_obj_t *kb = find_type(reg, &lv_keyboard_class);
    bool kb_up = wait_typing(true);
    pump(300); /* it slides up from the bottom */
    expect(kb_up && kb && visible(kb) && kb->coords.y2 >= H - 1,
           "Cross on the field brings the keyboard up from the bottom");
    key(SDLK_RETURN);        /* the highlighted key, q */
    input_remote_text("x!"); /* a USB keyboard types on meanwhile */
    bool typed = wait_text("qx!");
    reg_check("add-keyboard");
    expect(typed, "the D-pad types on the keyboard, a USB keyboard straight in");
    pad_btn(0x137); /* R2 */
    key(SDLK_RETURN);
    pad_btn(0x136); /* L2 */
    key(SDLK_RETURN);
    expect(!strcmp(ui_register_text(), "qx!Qq"), "L2 or R2 switches the keyboard between capitals and small letters");
    key(SDLK_BACKSPACE);
    key(SDLK_BACKSPACE);
    bool hinted = strstr(lv_btnmatrix_get_btn_text(kb, 34), "L2/R2") != NULL;
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_RETURN); /* Cross on the ABC key */
    bool upper = lv_keyboard_get_mode(kb) == LV_KEYBOARD_MODE_TEXT_UPPER;
    key(SDLK_RETURN);
    expect(hinted && upper && lv_keyboard_get_mode(kb) == LV_KEYBOARD_MODE_TEXT_LOWER &&
               !strcmp(ui_register_text(), "qx!"),
           "with a controller the ABC key also names L2/R2, greyed; Cross on it still switches the capitals");
    key(SDLK_UP);
    key(SDLK_UP);
    pad_btn(0x132);
    bool kb_away = wait_typing(false);
    expect(kb_away && ui_register_active() && ui_register_focus() == 2 && !strcmp(ui_register_text(), "qx!"),
           "Circle puts the keyboard away and types nothing");
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_ACCOUNT && config_psn_count() == 0, "an invalid account ID is refused");
    key(SDLK_LEFT);
    for (int i = 0; i < 4; i++) key(SDLK_BACKSPACE);
    input_remote_text("AQIDBAUGBwg=");
    bool id_typed = wait_text("AQIDBAUGBwg=");
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    expect(id_typed && ui_register_step() == REG_ADDR && config_psn_count() > 0 &&
               config_psn_at(0)->account_id[0] == 1 && !config_psn_at(0)->linked,
           "a valid account ID is stored, and the flow goes on to the address");
    expect(!strcmp(ui_register_text(), "192.168.1.240") && ui_register_focus() == 1,
           "the PS5 discovery found unpaired has its address filled in, Next focused");
    for (int i = 0; i < 12; i++) key(SDLK_BACKSPACE);
    input_remote_text("192.168.1.007");    /* the remote's digits and dot type straight in */
    bool zeros = wait_text("192.168.1.7"); /* a key a press and a release, so octets land one by one */
    expect(zeros, "an octet takes no leading zeros: 0 then 7 is 7");
    for (int i = 0; i < 1; i++) key(SDLK_BACKSPACE);
    input_remote_text("77");
    bool octets = wait_text("192.168.1.77");
    reg_check("add-address");
    expect(octets, "the address takes digits and dots, octet by octet");
    key(SDLK_LEFT);
    key(SDLK_LEFT);
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_PIN, "LEFT off the pad reaches Next, which goes on to the PIN");
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_RIGHT);
    key(SDLK_RETURN); /* 8, on the pad */
    input_remote_text("7654321");
    bool pin = wait_text("87654321");
    expect(pin && ui_register_focus() == 1,
           "the PIN: the pad and the digits type it, Pair takes the focus once it is complete");
    reg_check("add-pin");
    int hosts1 = app_host_count();
    char blocked_path[640];
    struct stat old_file = { 0 }, after_write;
    int pin_entries = config_host_count();
    bool blocked = block_save(blocked_path, sizeof(blocked_path));
    expect(blocked && stat(config_path(), &old_file) == 0, "block just the PIN save in the test directory");
    key(SDLK_RETURN);
    pump(400);
    expect(ui_register_step() == REG_PAIRING && app_reg_state() == APP_REG_RUNNING, "Pair starts the pairing");
    reg_check("add-pairing");
    pump(2600);
    expect(app_reg_state() == APP_REG_TEMPORARY && ui_register_step() == REG_DONE &&
               config_host_count() == pin_entries + 1 && app_host_count() == hosts1 + 1 &&
               find_visible_part(ui_register_root(), "not saved") &&
               find_visible_text(ui_register_root(), "Retry save"),
           "failed local PIN save warns on the paired screen with a retry instead of requesting a new PIN");
    reg_check("add-save-failed");
    shot("lab-pin-unsaved");
    if (app_reg_state() == APP_REG_TEMPORARY) key(SDLK_RETURN);
    expect(app_reg_state() == APP_REG_TEMPORARY && ui_register_step() == REG_DONE && app_conn_state() == CONN_IDLE &&
               config_host_count() == pin_entries + 1 && stat(config_path(), &after_write) == 0 &&
               old_file.st_ino == after_write.st_ino,
           "a failed retry leaves the old file and the one in-memory pairing intact");
    reg_check("add-save-retry-failed");
    if (blocked) expect(rmdir(blocked_path) == 0, "restore test writes for the PIN retry");
    tap_center(find_visible_text(ui_register_root(), "Retry save"));
    expect(app_reg_state() == APP_REG_SUCCESS && !app_reg_retry_save() && app_conn_state() == CONN_IDLE &&
               ui_register_focus() == 1 && config_host_count() == pin_entries + 1 &&
               stat(config_path(), &after_write) == 0 && (after_write.st_mode & 0777) == 0600 &&
               !find_visible_text(ui_register_root(), "Retry save") &&
               find_visible_text(ui_register_root(), "Start Remote Play"),
           "a tap retries the local save once, keeps the file private and does not start a session");
    expect(ui_register_step() == REG_DONE && app_host_count() == hosts1 + 1 && app_host(app_selected()) &&
               !strcmp(app_host(app_selected())->addr, "192.168.1.77"),
           "paired: the console is added and selected, the flow says it is ready");
    reg_check("add-done");
    expect(g_fail == fails0, "no overflow on any step of Add a console");
    printf("  %d focus rings checked\n", g_rings);
    expect(g_rings >= 5 && g_rings_clipped == 0, "no focus ring clipped on Add a console");
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    pump(500);
    expect(!ui_register_active() && !lv_obj_has_flag(home_root(), LV_OBJ_FLAG_HIDDEN) && home_index() == app_selected(),
           "Back to Home closes the flow on the new console");

    /* a wrong PIN (00000000 in the simulation): back on the PIN step with the reason */
    ui_register_open();
    pump(400);
    key(SDLK_RETURN);
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_ADDR, "with the account ID stored, the PIN path skips the account step");
    for (int i = 0; i < 12; i++) key(SDLK_BACKSPACE);
    input_remote_text("192.168.1.78");
    bool wrong_addr = wait_text("192.168.1.78");
    key(SDLK_LEFT);
    key(SDLK_LEFT);
    key(SDLK_RETURN);
    input_remote_text("00000000");
    bool wrong_pin = wait_text("00000000");
    key(SDLK_RETURN);
    pump(2800);
    expect(wrong_addr && wrong_pin && ui_register_step() == REG_PIN && app_reg_state() == APP_REG_FAILED &&
               app_reg_error()[0],
           "a refused PIN comes back to the PIN step with the reason");
    shot("add-pin-error");

    /* Circle steps back, and closes from the first step */
    pad_btn(0x132);
    pad_btn(0x132);
    pad_btn(0x132);
    expect(ui_register_step() == REG_METHOD, "Circle steps back to the first step");
    pad_btn(0x132);
    pump(300);
    expect(!ui_register_active() && !lv_obj_has_flag(home_root(), LV_OBJ_FLAG_HIDDEN), "... and closes from there");

    /* the manual PSN account id: bad base64 is rejected, a valid one is stored and used */
    while (config_psn_count()) config_psn_remove(0);
    app_reg_submit_pin("192.168.1.79", "12345678", true, -1);
    expect(app_reg_state() == APP_REG_FAILED && strstr(app_reg_error(), "PSN account"),
           "PIN pairing without a PSN account is refused");
    app_reg_cancel();
    const uint8_t manual[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    int manual_i = config_psn_add_id(manual);
    config_save();
    app_reg_submit_pin("192.168.1.79", "12345678", true, manual_i);
    expect(app_reg_state() == APP_REG_RUNNING && config_psn_count() == 1 && !config_psn_at(0)->linked &&
               config_psn_at(0)->account_id[0] == 1 && config_psn_at(0)->account_id[7] == 8,
           "a manual account ID pairs the console for that account");
    pump(2600);
    expect(app_reg_state() == APP_REG_SUCCESS, "registration with a manual account ID succeeds");
    app_reg_cancel();

    /* signing in for the account ID: the PSN sign-in, then straight on to the address. Signing in
     * brings the account's consoles too: its PS5 has the name of the PS5 paired above, so the two
     * are one console with two routes */
    while (config_psn_count()) config_psn_remove(0); /* start from none: the account step asks for one */
    config_save();
    ui_register_open();
    pump(400);
    key(SDLK_RETURN);
    key(SDLK_RETURN);
    key(SDLK_RETURN); /* Sign in with your phone */
    expect(ui_register_step() == REG_PSN, "the account step's sign-in opens the PSN sign-in");
    reg_check("add-psn");
    input_remote_text("SIM-CODE-123");
    bool code = wait_text("SIM-CODE-123");
    hosts1 = app_host_count();
    int entries1 = config_host_count();
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    pump(400);
    expect(code && ui_register_step() == REG_LINKING, "Link signs in");
    pump(3600);
    expect(ui_register_step() == REG_ADDR && app_psn_account_linked(0) && config_host_count() == entries1 + 2 &&
               app_host_count() == hosts1 + 2,
           "signed in, the flow goes on to the address; another account's consoles are new tiles");
    int via = 0;
    for (int i = 0; i < config_host_count(); i++)
        if (config_host(i)->via_psn) via++;
    expect(via == 2, "the PSN consoles are stored as via PSN");
    ui_register_close();
    pump(300);

    /* pairing a console for the account that was just linked: it joins that account's PSN console of
     * the same name, so the console has both routes (the PIN pairing is preferred) */
    int acc_b = app_psn_linked_account();
    app_reg_submit_pin("192.168.1.77", "12345678", true, acc_b);
    pump(2600);
    app_reg_cancel();

    /* the PSN way in: the code (a USB keyboard and the on-screen one), signing in, the consoles found */
    ui_register_open();
    pump(400);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_PSN, "the PSN way in opens the sign-in");
    input_remote_text("xX1ZwP");
    bool psn_typed = wait_text("xX1ZwP");
    key(SDLK_RETURN);
    key(SDLK_RETURN); /* q */
    pad_btn(0x132);
    bool kb_closed = wait_typing(false);
    bool psn_code = wait_text("xX1ZwPq");
    bool psn_ok = psn_typed && kb_closed && psn_code && !ui_register_typing() && ui_register_active();
    if (!psn_ok)
        printf("  [psn code] typed=%d closed=%d code=%d active=%d step=%d text='%s'\n", psn_typed, kb_closed, psn_code,
               ui_register_active(), (int)ui_register_step(), ui_register_text());
    expect(psn_ok, "the code types from a USB keyboard and the on-screen keys; Circle types nothing");
    shot("add-psn-typed");
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    pump(3600);
    expect(ui_register_step() == REG_FOUND && config_psn_count() >= 2 && app_psn_account_linked(1),
           "signed in, the flow lists the consoles found");
    shot("add-found");
    key(SDLK_RETURN);
    pump(300);
    expect(!ui_register_active(), "Done closes it");

    int both = find_host(true, true), psn_only = find_host(false, true);
    expect(both >= 0 && !strcmp(app_host(both)->addr, "192.168.1.77") && app_host(both)->route == ROUTE_LAN &&
               psn_only >= 0 && app_host(psn_only)->route == ROUTE_PSN && !app_host(psn_only)->ps5,
           "the grouped console has both routes and prefers the PIN pairing; the PSN-only PS4 goes over PSN");
    app_select(both);
    app_connect();
    expect(app_conn_state() == CONN_CONNECTING && session_active_host() &&
               !strcmp(session_active_host()->addr, "192.168.1.77"),
           "the grouped console connects on the local network by default");
    app_disconnect();
    pump(100);
    app_select(psn_only);
    app_connect();
    expect(app_conn_state() == CONN_CONNECTING && session_active_host() && session_active_host()->via_psn &&
               !session_active_host()->addr[0],
           "a PSN-only console starts Remote Play over PSN");
    pump(3300);
    expect(app_conn_state() == CONN_STREAMING, "the PSN console session reaches Streaming");
    app_disconnect();
    pump(600);

    /* on Home: the grouped console offers the route next to Start; picking PSN connects over PSN */
    app_select(both);
    pump(400);
    home_reset();
    expect(home_index() == both, "Home follows the selection");
    key(SDLK_DOWN);
    key(SDLK_RIGHT);
    expect(home_zone() == HOME_ACTIONS && home_item() == HOME_ACT_ROUTE, "the grouped console has a route button");
    key(SDLK_RETURN);
    pump(300);
    expect(home_menu_open(), "Cross on it opens the route menu");
    home_check("home-route-menu");
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(300);
    expect(!home_menu_open() && app_host(both)->route == ROUTE_PSN, "the route menu switches the console to PSN");
    shot("home-route-psn");
    int psn_entry = -1, psn_acc = -1;
    for (int i = 0; i < config_psn_count(); i++)
        if (i == app_host(both)->account) psn_acc = i;
    for (int i = 0; i < config_host_count(); i++)
        if (config_host(i)->via_psn && config_host(i)->is_ps5 && psn_acc >= 0 &&
            !memcmp(config_host(i)->psn_account_id, config_psn_at(psn_acc)->account_id, 8) &&
            !strcmp(config_host(i)->nickname, app_host(both)->name))
            psn_entry = i;
    config_load();
    app_init(ui_app_changed); /* as after a restart */
    expect(psn_entry >= 0 && config_host(psn_entry)->prefer_psn && app_host(both)->route == ROUTE_PSN,
           "the route choice is saved and comes back after a restart");
    config_host_t routeless = { .server_mac = { 0x02, 0xc0, 0xff, 0xee, 0, 0x01 } }; /* a MAC alone */
    int shown = app_host_count();
    bool kept = config_host_add(&routeless);
    app_init(ui_app_changed);
    expect(kept && app_host_count() == shown, "an entry with neither an address nor a PSN route is not shown");
    if (kept) config_host_remove(config_host_find(&routeless));
    app_init(ui_app_changed);

    key(SDLK_LEFT);
    key(SDLK_RETURN);
    pump(400);
    expect(app_conn_state() == CONN_CONNECTING && session_active_host() && session_active_host()->via_psn &&
               !session_active_host()->addr[0] && home_connecting(),
           "Start Remote Play goes over the chosen route, behind the connecting screen");
    lv_obj_t *menu_hint = find_btn(lv_scr_act(), "The menu during the game");
    expect(menu_hint && visible(menu_hint) && find_btn(menu_hint, "Share") && find_btn(menu_hint, "Options"),
           "the connecting screen says Share + Options opens the menu during the game");
    shot("home-connecting");
    pad_btn(0x132);
    pump(500);
    expect(app_conn_state() == CONN_IDLE && !home_connecting(), "Circle cancels connecting");
    app_set_route(ROUTE_LAN);
    config_load();
    app_init(ui_app_changed);
    expect(app_host(both)->route == ROUTE_LAN && !config_host(psn_entry)->prefer_psn,
           "the route switches back to the local network, saved");

    /* Settings > PSN account: one row per account, Cross opens its menu, Refresh syncs it */
    expect(app_psn_account_count() >= 2, "the linked accounts are listed side by side");
    home_reset();
    home_section_step(1);
    pump(300);
    for (int i = 0; i < 8 && home_index() != 2; i++) key(home_index() < 2 ? SDLK_RIGHT : SDLK_LEFT);
    key(SDLK_DOWN);
    pump(300);
    expect(home_section() == HOME_SETTINGS && home_zone() == HOME_PANEL && home_index() == 2 && home_item() == 0 &&
               find_visible_text(lv_scr_act(), app_psn_account_name(0)) != NULL,
           "the PSN account panel opens on the first account row");

    /* the account's picture arrives: its tiles, the top bar and its row here show it, initials hidden */
    {
        const uint8_t *aid = config_psn_at(0)->account_id;
        char ap[600];
        avatar_path(aid, ap, sizeof(ap));
        bool shown_before = false, zoomed = false;
        int before = count_avatars(lv_scr_act(), &shown_before, &zoomed);
        put_avatar(aid, sizeof(k_avatar_png));
        avatar_fetch(aid, "token"); /* without libcurl: the kept file arrives as a fetched one would */
        pump(200);
        bool initials_shown = false;
        int pics = count_avatars(lv_scr_act(), &initials_shown, &zoomed);
        bool row = false;
        lv_obj_t *name = find_visible_text(lv_scr_act(), app_psn_account_name(0));
        for (lv_obj_t *up = name; up && !row; up = lv_obj_get_parent(up)) {
            bool dummy = false;
            row = count_avatars(up, &dummy, &dummy) > 0 && up != lv_scr_act();
        }
        expect(before == 0 && pics >= 3 && !initials_shown && row,
               "an arriving avatar replaces the initials on the account's tiles, the top bar and its Settings row");
        expect(pics && !zoomed, "each round avatar shows a picture made for its circle, drawn without zoom");
        /* the summary card paints the disc from the picture; focusing an account without one takes the blue back */
        const art_avatar_t *uiav = art_avatar(aid, ART_AVATAR_SUMMARY);
        lv_obj_t *sum = find_circle(lv_scr_act(), ART_AVATAR_SUMMARY);
        bool tinted = sum && uiav && avatar_disc(sum) == lv_color_to32(lv_color_hex(uiav->disc_top)) &&
                      avatar_disc(sum) != lv_color_to32(lv_color_hex(COL_PSN));
        key(SDLK_DOWN); /* the next account has no picture */
        pump(300);
        lv_obj_t *sum2 = find_circle(lv_scr_act(), ART_AVATAR_SUMMARY);
        bool reset = sum2 && avatar_disc(sum2) == lv_color_to32(lv_color_hex(COL_PSN));
        key(SDLK_UP);
        pump(300);
        lv_obj_t *sum3 = find_circle(lv_scr_act(), ART_AVATAR_SUMMARY);
        bool back = sum3 && uiav && avatar_disc(sum3) == lv_color_to32(lv_color_hex(uiav->disc_top));
        expect(tinted && reset && back,
               "the summary paints the disc from its picture, and an account without one gets the initials' blue back");
        unlink(ap); /* the later steps run without it, as before */
    }
    key(SDLK_RETURN);
    pump(200);
    expect(home_settings_menu_open() && find_visible_text(lv_scr_act(), "Refresh consoles") != NULL &&
               find_visible_text(lv_scr_act(), "Sign out") != NULL,
           "Cross on an account opens Refresh consoles and Sign out");
    home_section_step(-1); /* L1 */
    pump(200);
    expect(!home_settings_menu_open() && home_section() == HOME_CONSOLES, "L1 closes the account menu");
    home_section_step(1);
    pump(200);
    for (int i = 0; i < 8 && home_index() != 2; i++) key(home_index() < 2 ? SDLK_RIGHT : SDLK_LEFT);
    key(SDLK_DOWN);
    pump(300);
    key(SDLK_RETURN); /* the first account's menu */
    pump(200);
    key(SDLK_RETURN); /* Refresh consoles */
    pump(200);
    expect(!home_settings_menu_open() && app_reg_state() == APP_REG_RUNNING, "Refresh consoles starts a PSN sync");
    pump(2200);
    expect(app_reg_state() == APP_REG_SUCCESS && app_reg_status()[0] &&
               find_visible_text(lv_scr_act(), app_reg_status()) != NULL,
           "... and its result is in the account's summary");
    key(SDLK_RETURN);
    pump(200);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(200);
    expect(ui_confirm_active() && find_visible_text(lv_layer_top(), "Sign out") != NULL,
           "Sign out asks first, naming the account");
    pad_btn(0x132); /* Cancel */
    pump(300);
    expect(!ui_confirm_active() && home_zone() == HOME_PANEL, "Cancel leaves the panel as it was");

    /* Add a PSN account opens straight at the phone sign-in, and Back closes it from there */
    for (int i = 0; i < app_psn_account_count(); i++) key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(400);
    expect(ui_register_active() && ui_register_step() == REG_PSN &&
               find_visible_text(ui_register_root(), "ADD A PSN ACCOUNT") != NULL,
           "Add a PSN account opens at the sign-in, under its own header");
    ui_register_back();
    pump(300);
    expect(!ui_register_active(), "Back on that step closes it");
    pad_btn(0x132);
    pad_btn(0x132);
    pump(300);

    /* typing an ID with the account picker shown: the keyboard's OK and Back land on the shifted controls */
    ui_register_open();
    pump(400);
    key(SDLK_RETURN); /* PIN */
    key(SDLK_RETURN); /* which console */
    key(SDLK_DOWN);   /* from the account segment to Add */
    key(SDLK_DOWN);   /* to Type the account ID */
    key(SDLK_RETURN);
    key(SDLK_RETURN); /* the field: the keyboard comes up */
    input_remote_text("AQIDBAUGBwg=");
    bool acc_typed = wait_text("AQIDBAUGBwg=");
    lv_obj_t *kb_acc = find_type(ui_register_root(), &lv_keyboard_class);
    if (kb_acc) lv_event_send(kb_acc, LV_EVENT_READY, NULL); /* the keyboard's OK */
    pump(400);
    expect(acc_typed && !ui_register_typing() && ui_register_focus() == 4,
           "the keyboard's OK leaves the focus on Next when the account picker is shown");
    key(SDLK_LEFT);
    key(SDLK_RETURN); /* the field again: the keyboard */
    key(SDLK_ESCAPE); /* the remote's Back: the keyboard goes away */
    pump(200);
    expect(!ui_register_typing() && ui_register_focus() == 3,
           "Back from the keyboard returns to the field, not the hidden option");
    ui_register_close();
    pump(300);

    /* with two accounts, pairing a console asks which one it is for */
    ui_register_open();
    pump(400);
    key(SDLK_RETURN); /* the PIN way in */
    key(SDLK_RETURN); /* which console */
    expect(ui_register_step() == REG_ACCOUNT, "with two accounts, Add a console asks which one to pair for");
    key(SDLK_RIGHT); /* the account segment */
    key(SDLK_RETURN);
    expect(ui_register_step() == REG_ADDR, "... and Cross on the chosen account goes on to the address");
    ui_register_close();
    pump(300);

    /* three and four accounts have the same row count: the panel must still rebuild, so row 3 is the
     * fourth account and not the Add row; the boundary is crossed one account at a time */
    const uint8_t more[2][8] = { { 0x81, 0, 0, 0, 0, 0, 0, 1 }, { 0x82, 0, 0, 0, 0, 0, 0, 2 } };
    config_psn_t extra = { .linked = true };
    memcpy(extra.account_id, more[0], 8);
    snprintf(extra.online_id, sizeof(extra.online_id), "Extra0");
    snprintf(extra.access_token, sizeof(extra.access_token), "token0");
    snprintf(extra.refresh_token, sizeof(extra.refresh_token), "refresh0");
    config_psn_add(&extra);
    home_reset();
    home_section_step(1);
    pump(300);
    for (int i = 0; i < 8 && home_index() != 2; i++) key(home_index() < 2 ? SDLK_RIGHT : SDLK_LEFT);
    key(SDLK_DOWN);
    pump(300);
    home_settings_refresh();
    pump(400);
    expect(app_psn_account_count() == 3, "three accounts are stored, with Add as the last row");
    config_psn_t extra2 = extra; /* the 4th account, added while the panel is on screen */
    memcpy(extra2.account_id, more[1], 8);
    snprintf(extra2.online_id, sizeof(extra2.online_id), "Extra1");
    config_psn_add(&extra2);
    home_settings_refresh();
    pump(400);
    expect(app_psn_account_count() == 4, "the fourth account is added");
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(200);
    expect(home_settings_menu_open() && find_visible_text(lv_scr_act(), "Refresh consoles") != NULL,
           "the fourth row is an account, with its menu, not Add");
    pad_btn(0x132);
    pump(200);
    config_psn_remove(3); /* back to three: the Add row must be back */
    home_settings_refresh();
    pump(400);
    expect(app_psn_account_count() == 3, "one account is signed out");
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(400);
    expect(ui_register_active() && ui_register_step() == REG_PSN, "back to three accounts, Add is the last row again");
    ui_register_close();
    pump(300);
    config_psn_remove(2); /* the extra account of this test */
    home_settings_refresh();
    pump(300);
    home_reset();

    /* signing out of one account keeps the consoles paired with a PIN and drops its PSN-only ones */
    int accs = app_psn_account_count(), psn_before = count_hosts(false, true), lan_before = count_hosts(true, false);
    bool out = app_psn_sign_out(1);
    expect(accs >= 2 && out && app_psn_account_count() == accs - 1 && count_hosts(false, true) < psn_before &&
               count_hosts(true, false) == lan_before,
           "signing out of an account drops its PSN-only consoles and keeps the PIN pairings");

    /* signing in again with an account that was signed out rejoins its PIN pairings */
    uint8_t b_id[8];
    char b_name[32];
    memcpy(b_id, config_psn_at(0)->account_id, 8);
    snprintf(b_name, sizeof(b_name), "%s", app_psn_account_name(0));
    expect(app_psn_sign_out(0), "the last account can be signed out");
    config_psn_t back = { .linked = true };
    memcpy(back.account_id, b_id, 8);
    snprintf(back.online_id, sizeof(back.online_id), "%s", b_name);
    snprintf(back.access_token, sizeof(back.access_token), "access");
    snprintf(back.refresh_token, sizeof(back.refresh_token), "refresh");
    expect(config_psn_add(&back) == 0, "signing in again stores the same account");
    config_save();
    app_init(ui_app_changed);
    app_psn_refresh(0);
    pump(2400);
    int rejoined = -1;
    for (int i = 0; i < app_host_count(); i++)
        if (app_host(i)->lan && app_host(i)->psn && app_host(i)->account == 0) rejoined = i;
    expect(rejoined >= 0 && !strcmp(app_host(rejoined)->addr, "192.168.1.77"),
           "signing in again rejoins the PIN pairing with its PSN device, one tile with two routes");

    /* a lone entry that carries both routes (a hand-edited file lands like this, with no MAC to
     * match on): pairing it again with a PIN keeps its PSN route, its uid and the route choice */
    config_host_t combined;
    memset(&combined, 0, sizeof(combined));
    snprintf(combined.nickname, sizeof(combined.nickname), "Attic PS5");
    snprintf(combined.addr, sizeof(combined.addr), "192.168.1.60");
    combined.is_ps5 = true;
    combined.via_psn = true;
    combined.prefer_psn = true;
    combined.psn_uid[0] = 0x5a;
    memcpy(combined.psn_account_id, config_psn_at(0)->account_id, sizeof(combined.psn_account_id));
    expect(config_host_add(&combined), "an entry with both routes and no MAC can be stored");
    app_init(ui_app_changed);
    int comb = -1, comb_entry = config_host_find(&combined);
    for (int i = 0; i < app_host_count(); i++)
        if (!strcmp(app_host(i)->addr, "192.168.1.60")) comb = i;
    expect(comb >= 0 && app_host(comb)->psn && app_host(comb)->route == ROUTE_PSN,
           "it shows as one console with both routes, over PSN as chosen");
    app_reg_submit_pin("192.168.1.60", "12345678", true, 0);
    pump(2600);
    expect(app_reg_state() == APP_REG_SUCCESS && config_host(comb_entry) && config_host(comb_entry)->server_mac[0] != 0,
           "the combined route check below follows an actual successful PIN renewal");
    app_reg_cancel();
    const config_host_t *after = config_host(comb_entry);
    expect(comb_entry >= 0 && after && after->via_psn && after->prefer_psn && after->psn_uid[0] == 0x5a &&
               app_host(comb)->psn && app_host(comb)->lan && app_host(comb)->route == ROUTE_PSN,
           "pairing it again with a PIN keeps its PSN route, its uid and the chosen route");
    if (comb_entry >= 0) config_host_remove(comb_entry);
    app_init(ui_app_changed);

    /* a console the local network does not reach (".98" in the simulation) goes on over PSN in the
     * same connect, when it has a PSN route; the saved route stays the local network */
    app_reg_submit_pin("192.168.1.98", "12345678", false, acc_b);
    pump(2600);
    app_reg_cancel();
    int ps4g = -1;
    for (int i = 0; i < app_host_count(); i++)
        if (app_host(i)->lan && app_host(i)->psn && !app_host(i)->ps5) ps4g = i;
    expect(ps4g >= 0 && !strcmp(app_host(ps4g)->addr, "192.168.1.98") && app_host(ps4g)->route == ROUTE_LAN,
           "a PIN-paired PS4 joins the PSN PS4 of the same name");
    app_select(ps4g);
    pump(300);
    app_connect();
    bool lan_first = app_conn_state() == CONN_CONNECTING && session_active_host() &&
                     !strcmp(session_active_host()->addr, "192.168.1.98") && !app_conn_over_psn();
    for (int i = 0; i < 30 && !app_conn_fallback(); i++) pump(100); /* the fallback starts under 60% */
    expect(lan_first && app_conn_state() == CONN_CONNECTING && session_active_host() &&
               session_active_host()->via_psn && !session_active_host()->addr[0] && app_conn_fallback() &&
               home_connecting(),
           "no answer on the local network: the same connect goes on over PSN");
    expect(find_visible_part(lv_scr_act(), "Local connection failed, trying over PSN") != NULL,
           "... and the Connecting screen says the local attempt failed, not that the console is away");
    shot("home-connecting-fallback");
    pump(3300);
    expect(app_conn_state() == CONN_STREAMING && app_conn_over_psn() && app_host(ps4g)->route == ROUTE_LAN,
           "the fallback session streams; the saved route stays the local network");
    /* touches arrive in a PS5's 1919 x 1079 whichever pad sent them; a PS4 gets its own 942 rows */
    config_get()->input.touch_mode = PAD_TOUCH_NATIVE;
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 3);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1919);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 941); /* the bottom of a DualShock 4's touchpad */
    pump(80);
    expect(session_last_pad()->touch_down && session_last_pad()->touch_x == 1919 && session_last_pad()->touch_y == 942,
           "a PS4 gets touches in its own 1920 x 942");
    config_get()->input.touch_mode = PAD_TOUCH_PRESS;
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(80);
    app_disconnect();
    pump(600);

    /* discovery: a paired console that answers is ready, with its firmware; ".98" has not answered
     * for a while, so it is offline and its next connect goes over PSN at once */
    pump(2400);
    int liv = -1;
    for (int i = 0; i < app_host_count(); i++)
        if (!strcmp(app_host(i)->name, "Living-room PS5")) liv = i;
    expect(liv >= 0 && app_host(liv)->state == HOST_READY && !strcmp(app_host(liv)->firmware, "9.40"),
           "discovery: a paired console that answers is ready, with its firmware");
    expect(app_host(ps4g)->state == HOST_OFFLINE, "one that has not answered for a while is offline");
    app_select(ps4g);
    pump(300);
    shot("home-offline");
    app_connect();
    expect(app_conn_state() == CONN_CONNECTING && app_conn_fallback() && app_conn_over_psn() && session_active_host() &&
               session_active_host()->via_psn,
           "an offline console with a PSN route connects over PSN at once");
    expect(!app_conn_local_tried() && find_visible_part(lv_scr_act(), "Not on this network, trying over PSN") != NULL,
           "... and the Connecting screen does not claim a local attempt failed");
    app_disconnect();
    pump(600);

    setenv("HOTARU_SIM_MEDIA_REFUSED", "1", 1);
    for (int media_route = 0; media_route < 2; ++media_route) {
        config_get()->lab.route = media_route ? LAB_PSN_ONLY : LAB_PREFER_LAN;
        unsigned before_error = app_conn_error_gen();
        app_connect();
        pump(3500);
        expect(app_conn_state() == CONN_IDLE && !app_conn_fallback() && !app_lan_retry_pending() && !app_psn_offer() &&
                   app_conn_error_gen() == before_error + 1 && !strcmp(app_conn_error_why(), SESSION_MEDIA_REFUSED_WHY),
               media_route ? "a local playback error ends the PSN attempt once"
                           : "a rejected TV player cannot trigger a LAN retry or PSN fallback");
    }
    config_get()->lab.route = LAB_AUTO;
    unsetenv("HOTARU_SIM_MEDIA_REFUSED");

    /* a console in rest mode (".97") is woken first; the session starts once it answers ready */
    app_reg_submit_pin("192.168.1.97", "12345678", true, 0);
    pump(2600);
    app_reg_cancel();
    int rest = app_selected();
    pump(800);
    expect(app_host(rest) && app_host(rest)->state == HOST_STANDBY && !strcmp(app_host(rest)->addr, "192.168.1.97"),
           "a console in rest mode is heard as such");
    key(SDLK_DOWN); /* the README still shows Start Remote Play focused */
    shot("home-rest-mode");
    app_connect();
    pump(300);
    expect(app_conn_state() == CONN_CONNECTING && app_conn_waking() && !session_active_host() && home_connecting(),
           "Start Remote Play on it wakes it up first");
    shot("home-waking");
    pump(3000);
    expect(!app_conn_waking() && app_host(rest)->state == HOST_READY && session_active_host() &&
               !strcmp(session_active_host()->addr, "192.168.1.97"),
           "once it answers ready, the session starts");
    pump(3500);
    expect(app_conn_state() == CONN_STREAMING, "... and streams");
    app_disconnect();
    pump(600);

    /* Discovery simulates only the first response at an IP. Give a different
     * paired PS5 the same saved address and ensure it cannot borrow that reply. */
    config_host_t stale_ps5 = { .is_ps5 = true,
                                .nickname = "Old PS5",
                                .addr = "192.168.1.97",
                                .server_mac = { 0x02, 0xff, 0xff, 0xff, 0xff, 0x97 },
                                .psn_account_id = { 0x55 } };
    int stale_entry = config_host_count();
    bool stale_added = config_host_add(&stale_ps5);
    app_init(ui_app_changed);
    pump(800);
    const app_host_t *old_ps5 = app_host(app_host_count() - 1);
    expect(stale_added && old_ps5 && !strcmp(old_ps5->name, "Old PS5") && !old_ps5->firmware[0] &&
               old_ps5->state != HOST_READY && old_ps5->state != HOST_STANDBY && app_host(rest) &&
               app_host(rest)->state == HOST_READY,
           "same kind and same IP never override a known, different MAC");
    memset(stale_ps5.server_mac, 0, sizeof(stale_ps5.server_mac));
    expect(stale_added && config_host_update(stale_entry, &stale_ps5), "simulate a legacy pairing with no MAC");
    app_init(ui_app_changed);
    pump(800);
    old_ps5 = app_host(app_host_count() - 1);
    expect(stale_added && old_ps5 && old_ps5->state == HOST_READY && old_ps5->firmware[0],
           "legacy entries still match the address and console kind");
    if (stale_added) config_host_remove(stale_entry);
    app_init(ui_app_changed);

    /* the unpaired PS5 is offered to Add a console; a paired console the router moved is followed
     * by its MAC (and then it is not offered any more) */
    bool offered = app_found_count() == 1 && !strcmp(app_found(0)->name, "PS5-240") &&
                   !strcmp(app_found(0)->addr, "192.168.1.240") && app_found(0)->ps5;
    config_host_t mv = { .is_ps5 = true, .server_mac = { 0x02, 0x00, 0x00, 0x00, 0x02, 0x40 } };
    snprintf(mv.nickname, sizeof(mv.nickname), "Attic PS5");
    snprintf(mv.addr, sizeof(mv.addr), "192.168.1.33");
    config_host_add(&mv);
    app_init(ui_app_changed); /* re-read the list, as after a registration */
    pump(800);
    int attic = -1;
    for (int i = 0; i < app_host_count(); i++)
        if (!strcmp(app_host(i)->name, "Attic PS5")) attic = i;
    expect(offered && attic >= 0 && !strcmp(app_host(attic)->addr, "192.168.1.240") &&
               app_host(attic)->state == HOST_READY && app_found_count() == 0,
           "a console found but not paired is offered; one the router moved is followed by its MAC");
    pump(100);
    config_load();
    bool saved = false;
    for (int i = 0; i < config_host_count(); i++)
        saved =
            saved || (!strcmp(config_host(i)->nickname, "Attic PS5") && !strcmp(config_host(i)->addr, "192.168.1.240"));
    expect(saved, "... and its new address is saved");
    app_init(ui_app_changed);
    for (int i = app_host_count() - 1; i >= 0; i--) /* the list as it was */
        if (!strcmp(app_host(i)->name, "Attic PS5") || !strcmp(app_host(i)->addr, "192.168.1.97")) {
            app_select(i);
            app_forget();
        }
    pump(300);

    /* a simulated PIN registration stores the console, selects it, and it is still there after a reload */
    int hosts0 = app_host_count(), entries0 = config_host_count();
    app_reg_submit_pin(" 192.168.1.60 ", "12345678", true, 0);
    expect(app_reg_state() == APP_REG_RUNNING, "PIN registration starts");
    pump(2600);
    expect(app_reg_state() == APP_REG_SUCCESS && app_host_count() == hosts0 + 1 && app_selected() == hosts0 &&
               !strcmp(app_host(hosts0)->addr, "192.168.1.60") && home_index() == hosts0,
           "simulated PIN registration adds and selects the console");
    shot("home-registered");
    config_load();
    expect(config_host_count() == entries0 + 1 && !strcmp(config_host(config_host_count() - 1)->addr, "192.168.1.60"),
           "the registered console is in the saved config");
    app_reg_cancel();

    /* a TV whose media library has neither NDL generation is refused before the network, with a
     * what and a why; the simulation answers through HOTARU_SIM_NO_MEDIA */
    setenv("HOTARU_SIM_NO_MEDIA", "1", 1);
    app_connect();
    expect(app_conn_state() == CONN_IDLE && !strcmp(app_conn_error_what(), "This TV cannot play video") &&
               !strcmp(app_conn_error_why(), SESSION_MEDIA_WHY) && !session_active_host(),
           "a TV with no NDL generation at all refuses a session before the network, with what and why");
    pump(600);
    expect(!strcmp(home_hero_state(), "This TV cannot play video") &&
               !strcmp(home_notice_text(), "This TV cannot play video"),
           "... and it is said twice: a state under the console's name and a notice above it");
    home_check("home-no-media"); /* the notice fits the title-safe area like every other step */
    unsigned gen = app_conn_error_gen();
    app_connect(); /* the same refusal again, outside play(): a second press must say it again */
    pump(400);
    expect(app_conn_error_gen() == gen + 1 && !strcmp(home_notice_text(), "This TV cannot play video"),
           "... and each refusal is a new failure, even while the last one is still up");
    unsetenv("HOTARU_SIM_NO_MEDIA");

    setenv("HOTARU_SIM_MEDIA_REFUSED", "1", 1);
    config_get()->lab.core = true;
    app_connect();
    pump(700);
    expect(app_conn_state() == CONN_IDLE && !session_active_host() &&
               !strcmp(app_conn_error_why(), SESSION_MEDIA_REFUSED_WHY) &&
               !strcmp(home_notice_text(), "TV playback could not start"),
           "Core surfaces the local TV refusal and returns to Home");
    home_check("lab-tv-refused");
    app_connect();
    app_disconnect();
    config_get()->lab.core = false;
    unsetenv("HOTARU_SIM_MEDIA_REFUSED");
    app_connect(); /* the same console, with the media API there */
    pump(400);
    expect(app_conn_state() == CONN_CONNECTING && !strcmp(home_notice_text(), "") &&
               strcmp(home_hero_state(), "This TV cannot play video") != 0,
           "... and a retry that starts clears the notice and the state line");
    app_disconnect();
    pump(400);

    /* a TV with only the v1 media API (webOS 4) plays H.264 SDR: the session and the settings are told so.
     * The panel is built once at startup, on a v2 TV in this pass; the v1 panel is the v1-settings pass. */
    setenv("HOTARU_SIM_H264_ONLY", "1", 1);
    expect(app_stream_h264_only(), "a v1 media TV is H.264 only, as the session and the settings are told");
    unsetenv("HOTARU_SIM_H264_ONLY");
    expect(!app_stream_h264_only() && home_settings_codec_options() == 3,
           "... and a v2 TV has the three codec choices the panel was built with");

    /* a console with one route: RIGHT from Start goes straight to its options */
    home_reset();
    key(SDLK_DOWN);
    key(SDLK_RIGHT);
    expect(home_item() == HOME_ACT_OPTIONS, "a console with one route has no route button");
    key(SDLK_LEFT);

    /* Start Remote Play on the console just registered: the session runs with that console */
    key(SDLK_RETURN);
    expect(app_conn_state() == CONN_CONNECTING && session_active_host() &&
               !strcmp(session_active_host()->addr, "192.168.1.60"),
           "Start Remote Play runs a session with the registered console");
    pump(3300);
    expect(app_conn_state() == CONN_STREAMING && app_conn_progress() == 100, "the session reaches Streaming");
    expect(lv_obj_has_flag(home_root(), LV_OBJ_FLAG_HIDDEN) && !home_connecting(), "Home goes away while streaming");

    /* while streaming the pad drives the console, not the UI: raw state is forwarded */
    int sel_streaming = app_selected();
    pad_ev(EV_KEY, 0x131, 1);      /* Cross */
    pad_ev(EV_KEY, 0x134, 1);      /* L1 */
    pad_ev(EV_ABS, ABS_X, 0);      /* left stick fully left */
    pad_ev(EV_ABS, ABS_RX, 200);   /* L2 pressed */
    pad_ev(EV_ABS, ABS_HAT0Y, -1); /* D-pad up */
    pump(80);
    const session_pad_t *sp = session_last_pad();
    expect(sp && (sp->buttons & SESSION_PAD_BTN_CROSS) && (sp->buttons & SESSION_PAD_BTN_L1) &&
               (sp->buttons & SESSION_PAD_BTN_DPAD_UP) && !(sp->buttons & SESSION_PAD_BTN_OPTIONS) && sp->l2 > 150 &&
               sp->left_x < -1000,
           "while streaming the raw pad state is forwarded to the console");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 8);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 400);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 300);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 408);
    pad_ev(EV_ABS, ABS_MT_SLOT, 1);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 9);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1400);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_ABS, ABS_MT_SLOT, 0);
    pump(100);
    expect(!session_last_pad()->touch_down && !session_last_pad()->touch2_down &&
               !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD) &&
               (session_last_pad()->buttons & SESSION_PAD_BTN_CROSS),
           "LG: minor movement and a second finger neither swipe nor click, Cross still works");
    /* Sample the actual session input across the entire gesture, including both reversals.
     * Checking only after lift would also pass if the console had received a short contact. */
    bool sweep_blocked = true, separate_click = true;
    config_get()->input.touch_debug = true;
    expect(ui_perf_tick(true) && find_visible_text(lv_layer_top(), "TOUCHPAD DEBUG"),
           "Touchpad Debug opens while the pad is streaming");
    for (int i = 0; i < 120; i++) {
        int x = i % 80 < 40 ? (i % 80) * 47 : (80 - i % 80) * 47;
        pad_ev(EV_ABS, ABS_MT_POSITION_X, x);
        pad_ev(EV_ABS, ABS_MT_POSITION_Y, x / 2);
        pad_ev(EV_SYN, SYN_REPORT, 0);
        pump(10);
        const session_pad_t *sweep = session_last_pad();
        ui_perf_tick(true);
        sweep_blocked &= !sweep->touch_down && !sweep->touch_x && !sweep->touch_y && !sweep->touch2_down &&
                         !sweep->touch2_x && !sweep->touch2_y;
        separate_click &= !(sweep->buttons & SESSION_PAD_BTN_TOUCHPAD) && (sweep->buttons & SESSION_PAD_BTN_CROSS);
    }
    expect(sweep_blocked, "On press: every sample of a long unpressed swipe is silent at the session boundary");
    expect(separate_click, "LG: long swipes never add a click or block Cross");
    expect(find_visible_text(lv_layer_top(), "Swipe right"), "debug labels the gesture despite filtered output");
    pump(55);
    ui_perf_tick(true);
    shot_ex("lab-debug-filtered", true);
    pad_ev(EV_KEY, 0x13d, 1);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1317);
    pump(10);
    expect(session_last_pad()->touch_down && session_last_pad()->touch_x == 1317 &&
               (session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "pressing midway through a swipe forwards the current location and the click together");
    pump(60);
    ui_perf_tick(true);
    pump(40);
    expect(find_visible_text(lv_layer_top(), "Right press"), "debug shows a physical right-side click");
    shot_ex("lab-debug-press", true);
    config_get()->input.touch_debug = false;
    ui_perf_tick(true);
    pump(30);
    expect(!find_visible_text(lv_layer_top(), "TOUCHPAD DEBUG"), "disabling debug hides the panel");
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 210);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 0);
    pad_ev(EV_ABS, ABS_MT_SLOT, 1);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 18);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1700);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 941);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pump(10);
    const session_pad_t *pressed_pair = session_last_pad();
    expect(pressed_pair->touch_down && pressed_pair->touch_x == 210 && pressed_pair->touch_y == 0 &&
               pressed_pair->touch2_down && pressed_pair->touch2_x == 1700 && pressed_pair->touch2_y == 1079 &&
               pressed_pair->touch_id != pressed_pair->touch2_id && (pressed_pair->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "On press: a held click tracks both current positions on the left and right");
    pad_ev(EV_KEY, 0x13d, 0);
    pad_ev(EV_ABS, ABS_MT_SLOT, 0);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 10);
    pump(10);
    expect(!session_last_pad()->touch_down && !session_last_pad()->touch_x && !session_last_pad()->touch_y &&
               !session_last_pad()->touch2_down && !session_last_pad()->touch2_x && !session_last_pad()->touch2_y &&
               !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "release blocks ongoing motion immediately, even before finger lift");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_ABS, ABS_MT_SLOT, 1);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_ABS, ABS_MT_SLOT, 0);
    pump(30);
    app_touch_mode_set(PAD_TOUCH_SMART);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 19);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 400);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 300);
    pump(40);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 450);
    pump(10);
    bool smart_quiet = !session_last_pad()->touch_down;
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 400);
    for (int i = 0; i < 4; ++i) {
        pump(10);
        smart_quiet &= !session_last_pad()->touch_down && !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD);
    }
    expect(smart_quiet, "Smart: a brief excursion back to the resting position never starts a swipe");
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 423);
    pump(40);
    expect(!session_last_pad()->touch_down, "Smart: sustained movement below 24 units stays silent");
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 424);
    pump(60);
    expect(session_last_pad()->touch_down && session_last_pad()->touch_x == 424 &&
               !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "Smart: a sustained 24-unit swipe reaches the game without a button press");
    pad_ev(EV_KEY, 0x13d, 1);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1350);
    pump(10);
    expect(session_last_pad()->touch_down && session_last_pad()->touch_x == 1350 &&
               (session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "Smart: a click takes the latest coordinate even during a swipe");
    pad_ev(EV_KEY, 0x13d, 0);
    pump(30);
    expect(!session_last_pad()->touch_down && !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "Smart: click release cancels the swipe while the finger rests");
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1100);
    pump(60);
    expect(session_last_pad()->touch_down && session_last_pad()->touch_x == 1100,
           "Smart: movement to the left can start a fresh swipe");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(40);
    expect(!session_last_pad()->touch_down, "lifting ends a swipe");
    app_touch_mode_set(PAD_TOUCH_PRESS);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 10);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 700);
    pump(80);
    expect(!session_last_pad()->touch_down, "a new stationary contact after a swipe is ignored");
    pad_ev(EV_KEY, 0x13d, 1);
    pump(40);
    expect(session_last_pad()->touch_down && session_last_pad()->touch_x == 700 &&
               (session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "LG: a stationary physical press sends a click and its position");
    pad_ev(EV_KEY, 0x13d, 0);
    pump(80);
    expect(!session_last_pad()->touch_down && !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "a resting finger cannot repeat a released click");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(40);
    app_touch_mode_set(PAD_TOUCH_NATIVE);
    /* All three reports arrive between two stream samples. Snapshot the session's
     * mutable last pad once per send (5 ms simulator ticks, 8 ms send threshold). */
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 300);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 400);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 300);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 700);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pump(10);
    session_pad_t fast_start = *session_last_pad();
    pump(10);
    session_pad_t fast_move = *session_last_pad();
    pump(10);
    session_pad_t fast_end = *session_last_pad();
    expect(fast_start.touch_down && fast_start.touch_x == 400 && fast_move.touch_down && fast_move.touch_x == 700 &&
               fast_move.touch_id == fast_start.touch_id && fast_move.touch_y == fast_start.touch_y &&
               !fast_end.touch_down &&
               !((fast_start.buttons | fast_move.buttons | fast_end.buttons) & SESSION_PAD_BTN_TOUCHPAD),
           "Native: a short contact, rightward movement and lift survive a single input tick without a click");

    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 301);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 120);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 941);
    pad_ev(EV_ABS, ABS_MT_SLOT, 1);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 302);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1800);
    pad_ev(EV_ABS, ABS_MT_POSITION_Y, 0);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pump(10);
    session_pad_t pair_start = *session_last_pad();
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 220);
    pad_ev(EV_ABS, ABS_MT_SLOT, 0);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1600);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pump(10);
    session_pad_t pair_cross = *session_last_pad();
    config_get()->input.touch_debug = true;
    ui_perf_tick(true);
    pump(65);
    ui_perf_tick(true);
    pump(25);
    expect(find_visible_text(lv_layer_top(), "Two fingers"), "Native debug sees both fingers during a crossing");
    shot_ex("lab-debug-dual", true);
    config_get()->input.touch_debug = false;
    ui_perf_tick(true);
    expect(pair_start.touch_down && pair_start.touch2_down && pair_start.touch_id < 128 && pair_start.touch2_id < 128 &&
               pair_start.touch_id != pair_start.touch2_id && pair_start.touch_x == 120 &&
               pair_start.touch2_x == 1800 && pair_cross.touch_down && pair_cross.touch2_down &&
               pair_cross.touch_x == 1600 && pair_cross.touch2_x == 220 && pair_cross.touch_y == 1079 &&
               pair_cross.touch2_y == 0 && pair_cross.touch_id == pair_start.touch_id &&
               pair_cross.touch2_id == pair_start.touch2_id &&
               !((pair_start.buttons | pair_cross.buttons) & SESSION_PAD_BTN_TOUCHPAD),
           "Native: two fingers crossing in opposite directions keep their own 7-bit IDs and coordinates");
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 303); /* reuse slot 0 without an explicit lift */
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 80);
    pad_ev(EV_SYN, SYN_REPORT, 0);
    pump(10);
    session_pad_t pair_gap = *session_last_pad();
    pump(10);
    session_pad_t pair_new = *session_last_pad();
    expect(!pair_gap.touch_down && pair_gap.touch2_down && pair_gap.touch2_id == pair_start.touch2_id &&
               pair_gap.touch2_x == 220 && pair_new.touch_down && pair_new.touch_x == 80 && pair_new.touch2_down &&
               pair_new.touch2_id == pair_start.touch2_id && pair_new.touch_id != pair_start.touch_id &&
               pair_new.touch_id != pair_new.touch2_id,
           "Native: replacing one finger sends a lift first and keeps the other finger in its original slot");
    pad_ev(EV_KEY, 0x13d, 1);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 90);
    pump(10);
    expect((session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD) && session_last_pad()->touch_x == 90 &&
               session_last_pad()->touch2_x == 220,
           "Native: a physical click uses both live positions");
    pad_ev(EV_KEY, 0x13d, 0);
    pump(10);
    expect(!(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD) && session_last_pad()->touch_down &&
               session_last_pad()->touch2_down,
           "Native: releasing the click leaves both resting fingers active");
    pad_ev(EV_KEY, 0x13d, 1);
    pump(10);
    bool pair_held = session_last_pad()->touch_down && session_last_pad()->touch2_down &&
                     (session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD);
    app_touch_mode_set(PAD_TOUCH_PRESS);
    bool held_cleared = !session_last_pad()->touch_down && !session_last_pad()->touch2_down &&
                        !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD);
    pump(30);
    held_cleared &= !session_last_pad()->touch_down && !session_last_pad()->touch2_down &&
                    !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD);
    app_touch_mode_set(PAD_TOUCH_NATIVE);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1100);
    pad_ev(EV_ABS, ABS_MT_SLOT, 1);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 1400);
    pump(40);
    expect(pair_held && held_cleared && !session_last_pad()->touch_down && !session_last_pad()->touch2_down &&
               !(session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD) &&
               (session_last_pad()->buttons & SESSION_PAD_BTN_CROSS),
           "switching modes clears both held contacts and the click until release, while Cross keeps working");
    pad_ev(EV_KEY, 0x13d, 0);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_ABS, ABS_MT_SLOT, 0);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(30);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 1);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 500);
    pump(80);
    bool touch_on = session_last_pad()->touch_down && session_last_pad()->touch_x == 500;
    app_touch_mode_set(PAD_TOUCH_CLICK_ONLY);
    pump(80);
    bool touch_off = !session_last_pad()->touch_down && !session_last_pad()->touch2_down;
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 304);
    pad_ev(EV_ABS, ABS_MT_POSITION_X, 940);
    pad_ev(EV_KEY, 0x13d, 1);
    pump(40);
    expect(!session_last_pad()->touch_down && !session_last_pad()->touch_x && !session_last_pad()->touch2_down &&
               (session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "Click only: a fresh contact sends the physical button without coordinates");
    pad_ev(EV_KEY, 0x13d, 0);
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    pump(80);
    app_touch_mode_set(PAD_TOUCH_PRESS);
    expect(touch_on && touch_off, "switching from Native to Click only ends the active contact");
    /* a pad lost mid-stream: libchiaki resends the last state, so what was held is released on the console */
    pad_ev(EV_ABS, ABS_MT_TRACKING_ID, 11);
    pad_ev(EV_KEY, 0x13d, 1);
    pump(40);
    expect(session_last_pad()->touch_down && (session_last_pad()->buttons & SESSION_PAD_BTN_TOUCHPAD),
           "a physical click is held before disconnect");
    pad_ev(EV_KEY, 0x131, 1); /* Cross */
    pump(80);
    bool held_before = session_last_pad()->buttons & SESSION_PAD_BTN_CROSS;
    pad_unplug();
    pump(80);
    const session_pad_t *gone = session_last_pad();
    expect(!gone->touch_down && !(gone->buttons & SESSION_PAD_BTN_TOUCHPAD), "disconnect releases contact and click");
    expect(held_before && gone->buttons == 0 && gone->l2 == 0 && gone->left_x == 0 && !gone->motion,
           "a pad lost mid-stream is sent released, so nothing stays held on the console");
    /* it comes back with Cross held: webOS has that press, so a grab now would keep the release from it
     * and webOS would repeat the key for good; the grab waits until nothing is held */
    setenv("SHIM_PAD_DOWN", "1", 1);
    pad_plug("event9");
    for (int i = 0; i < 40; i++) pump(100);
    bool grab_waited = input_pad_state() != PAD_ONLINE && input_pad_capture() == CAPTURE_WAIT_KEYS;
    lab_settings_t old_panel = config_get()->lab;
    config_get()->lab.overlay = true;
    config_get()->lab.compact = true;
    expect(ui_perf_tick(true) && find_visible_part(lv_layer_top(), "Release all pad buttons"),
           "Stream Health explains how to finish a pending grab");
    shot_ex("lab-pad-wait", true);
    config_get()->lab = old_panel;
    ui_perf_tick(false);
    unsetenv("SHIM_PAD_DOWN");
    pump(240);
    expect(grab_waited, "a controller with a button down is not grabbed, so webOS gets that release");
    expect(input_pad_state() == PAD_ONLINE, "the pad comes back after it was lost mid-stream, once nothing is held");
    expect(input_streaming() && !ui_overlay_open() && app_selected() == sel_streaming &&
               app_conn_state() == CONN_STREAMING,
           "streaming: the pad's keys do not reach the UI");

    input_rumble(200, 100); /* forwarded to the pad; a no-op on the host, must not crash */
    pump(40);
    input_rumble(0, 0);
    pad_ev(EV_KEY, 0x131, 0);
    pad_ev(EV_KEY, 0x134, 0);
    pad_ev(EV_ABS, ABS_X, 128);
    pad_ev(EV_ABS, ABS_RX, 0);
    pad_ev(EV_ABS, ABS_HAT0Y, 0);
    pump(60);

    /* a second controller while streaming: a Switch Pro Controller is held (its input dropped)
     * behind the PlayStation pad, stands in for it when that one goes and gives it back when it
     * returns. webOS keeps its event nodes in /dev/input with no device behind them, so the pad
     * comes back on the same node, seen only in /sys/class/input */
    {
        char pro_node[600], ps_name[64], ps_sys[600];
        snprintf(pro_node, sizeof(pro_node), "%s/event20", g_input_dir);
        fake_sysfs_supply("event20", "capacity_level", "Normal"); /* hid-nintendo: a word, no percentage */
        snprintf(ps_name, sizeof(ps_name), "%s", strrchr(g_node, '/') + 1);
        snprintf(ps_sys, sizeof(ps_sys), "%s/%s", g_sys_input_dir, ps_name);
        unlink(pro_node);
        mkfifo(pro_node, 0600);
        struct stat pro_st;
        bool have_pro_st = stat(pro_node, &pro_st) == 0;
        int pro_r = open(pro_node, O_RDONLY | O_NONBLOCK), pro_w = open(pro_node, O_WRONLY | O_NONBLOCK);
        setenv("SHIM_PAD2_NODE", pro_node, 1);
        setenv("SHIM_PAD2_NAME", "Pro Controller", 1);
        setenv("SHIM_PAD2_LAYOUT", "nintendo", 1);
        struct input_event pev[2] = { { .type = EV_KEY, .code = 0x131, .value = 1 } }; /* B, the bottom button */
        setenv("SHIM_PAD2_AXIS", "3", 1); /* Switch Pro right stick, ABS_RX */
        setenv("SHIM_PAD2_VALUE", "0", 1);
        pump(3200);
        expect(have_pro_st && !shim_grabbed(pro_st.st_dev, pro_st.st_ino) && input_pad_state() == PAD_ONLINE,
               "a secondary pad must also centre its own sticks before being held");
        unsetenv("SHIM_PAD2_AXIS");
        unsetenv("SHIM_PAD2_VALUE");
        pump(3500);
        if (write(pro_w, pev, sizeof(pev[0])) != (ssize_t)sizeof(pev[0])) printf("pro write failed\n");
        pump(80);
        expect(input_pad_kind() != PAD_KIND_SWITCH_PRO && !(session_last_pad()->buttons & SESSION_PAD_BTN_CROSS) &&
                   have_pro_st && shim_grabbed(pro_st.st_dev, pro_st.st_ino),
               "a Switch Pro Controller that joins mid-stream is grabbed and held: the PlayStation pad keeps the "
               "console");
        pev[0].value = 0;
        if (write(pro_w, pev, sizeof(pev[0])) != (ssize_t)sizeof(pev[0])) printf("pro write failed\n");

        /* the PlayStation pad goes: its node stays, with nothing behind it */
        close(g_pad_w);
        close(g_pad_r);
        unlink(g_node);
        FILE *stale = fopen(g_node, "w");
        if (stale) fclose(stale);
        char ps_link[640];
        snprintf(ps_link, sizeof(ps_link), "%s/device", ps_sys);
        if (unlink(ps_link) != 0 || rmdir(ps_sys) != 0) printf("no sysfs entry to remove\n");
        pump(4000);
        bool pro_in = input_pad_state() == PAD_ONLINE && input_pad_kind() == PAD_KIND_SWITCH_PRO;
        struct input_event keys[4] = {
            { .type = EV_KEY, .code = 0x131, .value = 1 }, /* B: Cross, by position */
            { .type = EV_KEY, .code = 0x130, .value = 1 }, /* A: Circle */
            { .type = EV_KEY, .code = 0x138, .value = 1 }, /* ZL: a full L2 */
            { .type = EV_KEY, .code = 0x13a, .value = 1 }, /* Minus: the touchpad click */
        };
        if (write(pro_w, keys, sizeof(keys)) != (ssize_t)sizeof(keys)) printf("pro write failed\n");
        pump(80);
        const session_pad_t *ps = session_last_pad();
        int pro_pct = -1;
        expect(pro_in && input_pad_battery(&pro_pct) && pro_pct == 50,
               "the Switch Pro Controller's battery comes from its capacity_level (Normal: about half)");
        expect(pro_in && (ps->buttons & SESSION_PAD_BTN_CROSS) && (ps->buttons & SESSION_PAD_BTN_CIRCLE) &&
                   (ps->buttons & SESSION_PAD_BTN_TOUCHPAD) && ps->l2 == 255,
               "the Switch Pro Controller stands in: B is Cross, A Circle, ZL a full L2, Minus the touchpad click");
        for (int i = 0; i < 4; i++) keys[i].value = 0;
        if (write(pro_w, keys, sizeof(keys)) != (ssize_t)sizeof(keys)) printf("pro write failed\n");
        /* rumble the stand-in right before takeover: demoting it must remove its FF effect */
        input_rumble(180, 90);
        pump(80);
        bool pro_rumbling = have_pro_st && shim_ff_count(pro_st.st_dev, pro_st.st_ino) == 1;

        /* the PlayStation pad comes back on its node: it takes the console again, quietly */
        int offline_before = g_pad_offline_events;
        unlink(g_node);
        mkfifo(g_node, 0600);
        g_pad_r = open(g_node, O_RDONLY | O_NONBLOCK);
        g_pad_w = open(g_node, O_WRONLY | O_NONBLOCK);
        fake_sysfs_pad(ps_name);
        unsigned pro_serial = input_pad_serial();
        setenv("SHIM_PAD_NO_GRAB", "1", 1);
        pump(3200);
        expect(input_pad_capture() == CAPTURE_FAILED && input_pad_state() == PAD_ONLINE &&
                   input_pad_kind() == PAD_KIND_SWITCH_PRO && input_pad_serial() == pro_serial && have_pro_st &&
                   shim_grabbed(pro_st.st_dev, pro_st.st_ino),
               "a failed grab of the preferred pad leaves the active controller alone");
        unsetenv("SHIM_PAD_NO_GRAB");
        setenv("SHIM_PAD_AXIS", "2", 1); /* uhid right stick, ABS_Z */
        setenv("SHIM_PAD_VALUE", "0", 1);
        pump(3200);
        expect(input_pad_capture() == CAPTURE_WAIT_AXES, "a deflected stick has its own waiting state");
        keys[1].value = 1; /* Switch A is Circle, while 0x130 on uhid would be Square */
        bool sent = write(pro_w, &keys[1], sizeof(keys[1])) == (ssize_t)sizeof(keys[1]);
        pump(80);
        expect(sent && input_pad_serial() == pro_serial && (session_last_pad()->buttons & SESSION_PAD_BTN_CIRCLE) &&
                   g_pad_offline_events == offline_before,
               "the old pad keeps its input mapping while the preferred stick is deflected");
        keys[1].value = 0;
        if (write(pro_w, &keys[1], sizeof(keys[1])) != (ssize_t)sizeof(keys[1])) printf("pro write failed\n");
        /* The pending evdev device disappears and comes back with the same node name. */
        pad_unplug();
        pad_plug(ps_name);
        pump(600);
        expect(input_pad_state() == PAD_ONLINE && input_pad_capture() == CAPTURE_WAIT_AXES &&
                   input_pad_serial() == pro_serial,
               "reopen a replaced pending node without dropping the active pad");
        setenv("SHIM_PAD_AXIS", "0", 1);
        setenv("SHIM_PAD_VALUE", "170", 1);
        /* Stale queued press from before the grant must not reach the PS5. */
        pad_ev(EV_KEY, 0x132, 1);
        pump(240);
        unsetenv("SHIM_PAD_AXIS");
        unsetenv("SHIM_PAD_VALUE");
        expect(input_pad_capture() == CAPTURE_READY && input_pad_serial() != pro_serial &&
                   !session_last_pad()->buttons && !session_last_pad()->left_x,
               "fresh snapshot drops stale button events and resting drift on takeover");
        pad_ev(EV_KEY, 0x131, 1); /* Cross */
        pump(80);
        bool back = input_pad_state() == PAD_ONLINE && input_pad_kind() != PAD_KIND_SWITCH_PRO &&
                    (session_last_pad()->buttons & SESSION_PAD_BTN_CROSS);
        pad_ev(EV_KEY, 0x131, 0);
        pump(80);
        expect(back, "the PlayStation pad that comes back mid-stream takes the console from the stand-in");
        expect(pro_rumbling && have_pro_st && shim_ff_count(pro_st.st_dev, pro_st.st_ino) == 0 &&
                   shim_grabbed(pro_st.st_dev, pro_st.st_ino),
               "a demoted controller drops its rumble effect while staying grabbed");
        expect(g_pad_offline_events == offline_before, "a planned takeover does not notify PAD_OFFLINE to the UI");
        /* No active pad, with the preferred device reporting a stale extreme.
         * A safe second controller can take over while the preferred one waits. */
        pad_unplug();
        pump(100);
        pad_plug(ps_name);
        setenv("SHIM_PAD_AXIS", "2", 1);
        setenv("SHIM_PAD_VALUE", "0", 1);
        pump(2100);
        expect(input_pad_state() == PAD_ONLINE && input_pad_capture() == CAPTURE_WAIT_AXES &&
                   input_pad_kind() == PAD_KIND_SWITCH_PRO,
               "a busy first choice cannot strand an idle second pad");
        unsetenv("SHIM_PAD_AXIS");
        unsetenv("SHIM_PAD_VALUE");
        pump(240);
        expect(input_pad_capture() == CAPTURE_READY && input_pad_kind() != PAD_KIND_SWITCH_PRO,
               "the preferred pad resumes after centring without a full new scan");
        close(pro_w);
        close(pro_r);
        unlink(pro_node);
        unsetenv("SHIM_PAD2_NODE");
        unsetenv("SHIM_PAD2_NAME");
        unsetenv("SHIM_PAD2_LAYOUT");
        pump(200);
        expect(have_pro_st && !shim_grabbed(pro_st.st_dev, pro_st.st_ino),
               "the held Switch Pro Controller's grab is released when it is gone");
    }

    /* Back over the stream raises the stream menu: per-pixel alpha (display_set_video turns on
     * screen_transp on the TV), the video above it, a translucent sheet, opaque focused card */
    lv_disp_get_default()->driver->screen_transp = 1;
    touch_stream_tests();
    expect(ui_back(), "Back over the stream is handled (it opens the menu)");
    pump(700);
    lv_obj_t *resume = stream_menu_card(0);
    expect(ui_overlay_open() && stream_menu_focus() == 0 && lv_obj_get_style_bg_opa(lv_scr_act(), 0) == LV_OPA_TRANSP,
           "the stream menu opens on Resume, with no screen background");
    expect(strcmp(stream_menu_pad_battery(), "60%") == 0, "its Controller card shows the pad's battery");
    expect(strstr(stream_menu_session_text(), "Mbps") && strstr(stream_menu_session_text(), "fps") &&
               !strstr(stream_menu_session_text(), "--"),
           "the session line shows the live rate and frame rate");
    shot_ex("stream-menu", true);
    expect(fb_alpha(W / 2, 200) == 0 && fb_alpha(20, H - 30) > 200 && fb_alpha(20, H - 30) < 255 &&
               fb_alpha((lv_coord_t)(resume->coords.x1 + 16),
                        (lv_coord_t)((resume->coords.y1 + resume->coords.y2) / 2)) == LV_OPA_COVER,
           "the video shows above the menu and through its sheet, not through the focused card");
    expect(stream_menu_hint_has("Resume") && stream_menu_hint_has("Stream Health"),
           "Resume shows both the overlay shortcut and Cross action");
    fails0 = g_fail;
    overflow_check(lv_scr_act());
    expect(g_fail == fails0, "no overflow on the stream menu");
    stream_menu_adjust(1);
    expect(config_get()->lab.overlay, "R1 on Resume enables overlay");
    lab_reset(true);
    lab_playback(false, 132, 2);
    lab_udp(7);
    config_get()->lab.compact = false;
    lab_record("HL profile kbps=15000 codec=1", g_now);
    lab_record("HL display profile=0 width=1920 height=1080", g_now);
    for (int j = 0; j < 65; j++) {
        char sample[155];
        snprintf(sample, sizeof(sample), "HL reorder ms=2010 jitter_us=%d timeouts=%d budget_ms=16",
                 800 + j * 19 % 450 + (j == 48 ? 5500 : 0), j == 48 ? 3 : 0);
        lab_record(sample, g_now);
        lab_record("HL quality mask=1 target=14563000", g_now);
        lab_record("HL cc windows=5 a_lost=123 b_lost=6", g_now);
        lab_video(true, j % 7 == 0 ? 4 : 2, g_now);
        ui_perf_tick(true);
        g_now += 1000;
    }
    lab_submit_window(61, 2, 0, g_now);
    lab_record("HL audio frame_dup=14 frame_late=5", g_now);
    lab_record("HL frames missing=3 recovered=12", g_now);
    lab_snapshot_t snap;
    lab_snapshot(&snap);
    expect(ui_perf_tick(true) && snap.width == 1920 && snap.budget_ms == 16 && snap.dup == 14 && snap.late == 5 &&
               snap.missing == 3 && snap.recovered == 12,
           "Lab live sample parsing and trend wrap");
    pump(500);
    expect(find_visible_part(lv_layer_top(), "Controller ready") != NULL, "full health shows pad capture");
    shot_ex("lab-monitor", true);
    expect(snap.has_target && snap.target_bitrate == 14563000 && snap.has_cc && snap.loss_delta == 117 &&
               snap.udp_delta == 7 && snap.restarts == 2 && snap.delay_ms == 132 && !snap.core,
           "Health differentiates counters and bitrate");
    overflow_check(lv_layer_top());
    config_get()->lab.compact = true;
    ui_perf_tick(true);
    pump(100);
    expect(find_visible_part(lv_layer_top(), "Controller ready") != NULL, "compact health shows pad capture");
    shot_ex("lab-mini", true);
    overflow_check(lv_layer_top());
    int translucent = fb_alpha(45, 85);
    config_get()->lab.transparent = false;
    ui_perf_tick(true);
    pump(100);
    expect(translucent > 0 && translucent < 255 && fb_alpha(45, 85) == 255, "Independent background opacity");
    shot_ex("lab-opaque", true);
    lv_obj_t *health = ui_perf_panel();
    expect(health != NULL, "Stream Health is a draggable overlay");
    if (health) {
        lv_area_t start, shifted;
        lv_obj_get_coords(health, &start);
        int px = start.x1 + 36, py = start.y1 + 36;
        contact(SDL_FINGERDOWN, px, py, 1);
        contact(SDL_FINGERMOTION, px + 180, py + 80, 1);
        pump(80);
        lv_obj_get_coords(health, &shifted);
        expect(shifted.x1 == start.x1 + 180 && shifted.y1 == start.y1 + 80, "the panel tracks the finger");
        contact(SDL_APP_WILLENTERBACKGROUND, 0, 0, 0);
        contact(SDL_FINGERUP, px + 180, py + 80, 1);
        pump(120);
        lv_obj_get_coords(health, &shifted);
        expect(shifted.x1 == start.x1 && shifted.y1 == start.y1, "a cancelled panel drag restores its position");
        slide(800, 420, px, py);
        lv_obj_get_coords(health, &shifted);
        expect(shifted.x1 == start.x1 && shifted.y1 == start.y1 && ui_stream_menu_open(),
               "a drag from outside the panel neither moves it nor closes the menu");
        slide(px, py, W - 1, H - 1);
        lv_obj_get_coords(health, &shifted);
        expect(shifted.x2 == W - 1 && shifted.y2 == H - STREAM_MENU_HEIGHT - 1 && ui_stream_menu_open(),
               "a compact Stream Health panel stays on screen and above the open menu");
        shot_ex("lab-drag-monitor", true);
        slide(shifted.x1 + 36, shifted.y1 + 36, px, py);
        lv_obj_get_coords(health, &shifted);
        expect(shifted.x1 == start.x1 && shifted.y1 == start.y1, "the panel can be dragged back");
    }
    config_get()->lab.core = true;
    stream_menu_refresh();
    lab_reset(false);
    lab_playback(true, 120, 0);
    lab_record("HL profile kbps=15000 width=1920 height=1080 codec=1", g_now);
    lab_video(true, 3, g_now);
    lab_snapshot(&snap);
    expect(snap.core && !snap.has_target && !snap.has_cc && !snap.has_window && snap.udp_delta < 0,
           "Switching to Core clears unavailable Lab X diagnostics");
    config_get()->lab.transparent = true;
    config_get()->lab.compact = false;
    ui_perf_tick(true);
    pump(100);
    lab_record("HL quality mask=1 target=12340000", g_now);
    lab_snapshot(&snap);
    expect(snap.core && snap.has_target && snap.target_bitrate == 12340000 && !snap.has_cc,
           "Core reports its own console target without Lab X loss counters");
    g_now += 1000; /* next one-second health poll */
    ui_perf_tick(true);
    pump(100);
    expect(find_visible_text(lv_layer_top(), "NDL max gap  --"), "Core has no submission gap until a complete window");
    lab_submit_window(58, 3, 2, g_now);
    g_now += 1000;
    ui_perf_tick(true);
    pump(50);
    expect(find_visible_text(lv_layer_top(), "NDL max gap  58 ms") &&
               find_visible_text(lv_layer_top(), "Gaps 50+ ms  3"),
           "Core presents NDL submission gaps separately from RX statistics");
    shot_ex("lab-core", true);
    g_now += 16000;
    ui_perf_tick(true);
    pump(50);
    expect(find_visible_text(lv_layer_top(), "NDL max gap  --"),
           "stale submission gaps expire without becoming healthy zeroes");
    config_get()->lab.core = false;
    config_get()->lab.compact = true;
    overflow_check(lv_layer_top());
    stream_menu_adjust(-1);
    expect(!config_get()->lab.overlay && !ui_perf_tick(true), "L1 on Resume hides overlay");
    ui_perf_tick(false);
    ui_overlay_toggle();
    pump(400);
    expect(!ui_overlay_open() && g_in.streaming, "closing the stream menu gives the pad back to the console");
    lv_disp_get_default()->driver->screen_transp = 0;

    /* Share + Options opens the menu and neither half reaches the console (the two are
     * forwarded PAD_CHORD_MS late); a lone Options still does, just late */
    pad_ev(EV_KEY, 0x138, 1); /* Share */
    pump(30);
    bool share_held = !(session_last_pad()->buttons & SESSION_PAD_BTN_SHARE);
    pad_ev(EV_KEY, 0x139, 1); /* Options */
    pump(60);
    expect(share_held && ui_overlay_open() && session_last_pad()->buttons == 0,
           "Share + Options opens the stream menu without either reaching the console");
    pad_ev(EV_KEY, 0x138, 0);
    pad_ev(EV_KEY, 0x139, 0);
    pump(60);
    pad_ev(EV_KEY, 0x132, 1); /* Circle */
    pump(60);
    bool circle_closed = g_in.streaming;
    pump(300);
    expect(circle_closed && !ui_overlay_open() && !(session_last_pad()->buttons & SESSION_PAD_BTN_CIRCLE),
           "Circle closes the stream menu and stays away from the console while held");
    pad_ev(EV_KEY, 0x132, 0);
    pump(40);
    pad_ev(EV_KEY, 0x139, 1);
    pump(40);
    bool options_late = !(session_last_pad()->buttons & SESSION_PAD_BTN_OPTIONS);
    pump(120);
    bool options_sent = session_last_pad()->buttons & SESSION_PAD_BTN_OPTIONS;
    pad_ev(EV_KEY, 0x139, 0);
    pump(160);
    expect(options_late && options_sent && !(session_last_pad()->buttons & SESSION_PAD_BTN_OPTIONS),
           "a lone Options reaches the console, PAD_CHORD_MS late");

    /* L1/R1 change the focused card: Stream quality steps from 1080p60 to 1080p30; the change
     * waits for a restart, and Circle closes the menu, which restarts the stream */
    ui_overlay_toggle();
    pump(600);
    key(SDLK_RIGHT); /* focus Stream quality */
    const char *qv = stream_menu_card_value(1);
    expect(strstr(qv, LV_SYMBOL_LEFT) && !strstr(qv, LV_SYMBOL_RIGHT),
           "the last Stream quality shows only the backward arrow");
    expect(stream_menu_hint_has("Change") && !stream_menu_hint_has("Resume") && !stream_menu_hint_has("Disconnect"),
           "the Stream quality hints show Change, not a Cross action");
    key(SDLK_RETURN); /* Cross has no action on a setting card */
    expect(app_conn_state() == CONN_STREAMING && ui_overlay_open(), "Cross on Stream quality does nothing");
    pad_btn(0x134); /* L1 steps back to 1080p30 */
    pump(400);      /* let the value's roll animation settle */
    qv = stream_menu_card_value(1);
    expect(stream_menu_focus() == 1 && st->height == 1080 && st->fps == 30 && app_stream_settings_pending() &&
               strstr(qv, LV_SYMBOL_LEFT) && strstr(qv, LV_SYMBOL_RIGHT),
           "L1 on Stream quality changes it to a middle choice; both arrows show");
    lv_disp_get_default()->driver->screen_transp = 1;
    shot_ex("stream-menu-adjust", true);
    lv_disp_get_default()->driver->screen_transp = 0;
    pad_btn(0x132);
    pump(300);
    bool restarting =
        app_conn_state() == CONN_CONNECTING && !session_active_host() && !ui_overlay_open() && home_connecting();
    pump(2100);
    bool reconnecting = app_conn_state() == CONN_CONNECTING && session_active_host() &&
                        !strcmp(session_active_host()->addr, "192.168.1.60");
    pump(3300);
    expect(restarting && reconnecting && app_conn_state() == CONN_STREAMING && !app_stream_settings_pending(),
           "closing the menu restarts the stream with the new video settings");
    /* a v1 media TV (webOS 4) is asked for H.264 SDR whatever the saved settings say: the Stream menu's codec
     * chip says so, and a saved H.265 + HDR is no change to restart a running stream for */
    int codec_saved = st->codec;
    bool hdr_saved = st->hdr;
    setenv("HOTARU_SIM_H264_ONLY", "1", 1);
    st->codec = CODEC_H265;
    st->hdr = true;
    ui_overlay_toggle();
    pump(400);
    expect(app_stream_h264_only() && find_visible_text(lv_scr_act(), "H.264") && !app_stream_settings_pending(),
           "on a v1 media TV the Stream menu says H.264 and a saved H.265 + HDR waits for no restart");
    st->codec = codec_saved; /* back before closing, so the close is not a restart for the restored values */
    st->hdr = hdr_saved;
    ui_overlay_toggle();
    pump(400);
    unsetenv("HOTARU_SIM_H264_ONLY");
    st->fps = 60;

    /* Disconnect: L1/R1 choose the action, Cross ends the stream at once */
    ui_overlay_toggle();
    pump(600);
    for (int i = 0; i < 4; i++) key(SDLK_RIGHT);
    expect(stream_menu_focus() == 4 && !config_get()->session.sleep_on_disconnect,
           "Disconnect is focused with the saved action");
    const char *dv = stream_menu_card_value(4);
    expect(strstr(dv, "Rest mode off") && strstr(dv, LV_SYMBOL_RIGHT) && !strstr(dv, LV_SYMBOL_LEFT),
           "Rest mode off shows only the forward arrow");
    expect(stream_menu_hint_has("Change") && stream_menu_hint_has("L1/R1") && stream_menu_hint_has("Disconnect") &&
               !stream_menu_hint_has("Resume"),
           "the Disconnect hints show Change and Disconnect");
    key(SDLK_DOWN);
    expect(!config_get()->session.sleep_on_disconnect, "with the pad online, Up/Down do not change the action");

    /* with no controller, the remote's Up/Down change the action and the hint names them */
    pad_unplug();
    pump(100);
    expect(input_pad_state() == PAD_OFFLINE && stream_menu_hint_has("Up/Down") && !stream_menu_hint_has("L1/R1"),
           "with no controller the Change hint names the remote's Up/Down");
    key(SDLK_DOWN);
    bool sleep_remote = config_get()->session.sleep_on_disconnect;
    key(SDLK_UP);
    bool end_remote = !config_get()->session.sleep_on_disconnect;
    pad_plug("event12");
    pump(1800);
    expect(sleep_remote && end_remote && input_pad_state() == PAD_ONLINE && stream_menu_hint_has("L1/R1"),
           "the remote's Up/Down choose the action; the pad returns");
    pad_btn(0x135); /* R1: End and sleep */
    pump(150);      /* the value text swaps halfway through its roll */
    bool sleep_r1 = config_get()->session.sleep_on_disconnect;
    dv = stream_menu_card_value(4);
    expect(sleep_r1 && strstr(dv, "Rest mode on") && strstr(dv, LV_SYMBOL_LEFT) && !strstr(dv, LV_SYMBOL_RIGHT),
           "R1 enables rest mode and only the backward arrow remains");
    pad_btn(0x134); /* L1: End the session */
    bool end_l1 = !config_get()->session.sleep_on_disconnect;
    pad_btn(0x135); /* R1 again: the action Cross will use */
    pump(400);      /* let the value's roll animation settle before the shot */
    int fails_d = g_fail;
    overflow_check(lv_scr_act());
    expect(g_fail == fails_d, "no overflow on the Disconnect card's hints");
    lv_disp_get_default()->driver->screen_transp = 1;
    shot_ex("stream-menu-sleep", true);
    /* the low-battery pill over the video, with the pad at the level it shows */
    const char *pad_node = strrchr(g_node, '/') + 1;
    int pct_before = -1;
    bool had_batt = input_pad_battery(&pct_before);
    fake_sysfs_supply(pad_node, "capacity", "10");
    stream_menu_refresh();
    int low = -1;
    bool read_low = input_pad_battery(&low);
    batt_notice_show(low, BATT_CRIT);
    pump(100);
    expect(read_low && low == 10 && batt_notice_visible() && strstr(batt_notice_text(), "Controller battery 10%") &&
               !strstr(batt_notice_text(), "charge"),
           "the low-battery pill shows over the stream with the pad's own level, and only the level");
    shot_ex("batt-notice", true);
    batt_notice_hide();
    if (had_batt) {
        char back[8];
        snprintf(back, sizeof(back), "%d", pct_before);
        fake_sysfs_supply(pad_node, "capacity", back);
    }
    stream_menu_refresh();
    lv_disp_get_default()->driver->screen_transp = 0;
    bool still_streaming = app_conn_state() == CONN_STREAMING && ui_overlay_open();
    key(SDLK_RETURN); /* one Cross ends the stream */
    pump(1200);
    expect(sleep_r1 && end_l1, "L1 and R1 choose the two Disconnect actions");
    expect(still_streaming && app_conn_state() == CONN_IDLE && !session_active_host() && !ui_overlay_open() &&
               !lv_obj_has_flag(home_root(), LV_OBJ_FLAG_HIDDEN) &&
               lv_obj_get_style_bg_opa(lv_scr_act(), 0) == LV_OPA_COVER,
           "Disconnect in the stream menu stops the session and brings Home back");
    expect(app_host(sel_streaming) && app_host(sel_streaming)->state == HOST_STANDBY,
           "... and the console is heard in rest mode");
    pump(900); /* the settings save debounce */
    bool saved_sleep = config_get()->session.sleep_on_disconnect;
    config_load();
    expect(saved_sleep && config_get()->session.sleep_on_disconnect,
           "the Disconnect card remembers End and sleep across a config reload");
    config_get()->session.sleep_on_disconnect = false;
    config_save();

    /* a console that asks for the login PIN gets the passcode sheet mid-connect: the pad or the
     * remote's digits type it, OK submits it and the handshake carries on */
    int hosts_ln = app_host_count();
    app_reg_submit_pin("192.168.1.99", "12345678", true, 0);
    pump(2600);
    expect(app_reg_state() == APP_REG_SUCCESS && app_host_count() == hosts_ln + 1, "the login-PIN console registers");
    app_reg_cancel();
    app_connect();
    pump(1600);
    expect(app_conn_state() == CONN_CONNECTING && app_login_pin_pending() && ui_passcode_active() &&
               ui_dialog_focus() == 2,
           "the console's login-PIN request opens the passcode sheet, on its number pad");
    pump(500);
    shot("login-passcode");
    key(SDLK_RETURN);                    /* 1, on the pad */
    input_remote_key(SDLK_2, KMOD_NONE); /* a number key types; the text event it brings is dropped */
    input_remote_text("2");
    input_remote_key(SDLK_KP_3, KMOD_NONE);
    input_remote_text("4"); /* text alone: a USB keyboard */
    bool pin_typed = wait_passcode("1234") && ui_dialog_focus() == 1;
    key(SDLK_RETURN);
    pump(300);
    expect(pin_typed && !ui_passcode_active() && !app_login_pin_pending(),
           "the passcode typed on the pad and the remote's digits; OK takes the focus and submits it");
    pump(1600);
    expect(app_conn_state() == CONN_STREAMING, "the session reaches Streaming after the PIN");
    int pin_host = app_selected();
    app_disconnect();
    pump(600);
    expect(app_host(pin_host) && app_host(pin_host)->state != HOST_STANDBY,
           "End the session leaves the console on (no rest request)");

    /* the options menu: Wake up, and Forget behind a confirmation */
    int n_before = app_host_count();
    app_select(0);
    pump(300);
    home_reset();
    key(SDLK_DOWN);
    key(SDLK_RIGHT);
    key(SDLK_RETURN);
    pump(300);
    expect(home_menu_open(), "Cross on the options button opens the options menu");
    home_check("home-options-menu");
    key(SDLK_RETURN);
    pump(300);
    expect(!home_menu_open() && !ui_confirm_active(), "Wake up runs at once");
    key(SDLK_RETURN);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(200);
    expect(ui_confirm_active() && app_host_count() == n_before,
           "Forget asks first, and the press that opened the dialog does not answer it");
    expect(ui_dialog_focus() == 0, "Cancel has the focus");
    shot("confirm-forget");
    key(SDLK_RETURN);
    pump(300);
    expect(!ui_confirm_active() && app_host_count() == n_before, "Cancel keeps the console");
    key(SDLK_RETURN);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(200);
    key(SDLK_RIGHT);
    bool d_right = ui_dialog_focus() == 1;
    key(SDLK_LEFT);
    expect(d_right && ui_dialog_focus() == 0, "LEFT/RIGHT move between Cancel and Forget");
    pad_btn(0x132);
    pump(300);
    expect(!ui_confirm_active() && app_host_count() == n_before, "Circle cancels the confirm dialog");
    key(SDLK_RETURN);
    key(SDLK_DOWN);
    key(SDLK_RETURN);
    pump(200);
    key(SDLK_RIGHT);
    shot("confirm-forget-focused");
    blocked = block_save(blocked_path, sizeof(blocked_path));
    expect(blocked, "block the confirmed Forget write");
    key(SDLK_RETURN);
    pump(400);
    expect(ui_confirm_active() && ui_dialog_focus() == 0 && app_host_count() == n_before &&
               find_visible_part(ui_dialog_root(), "Nothing was removed") &&
               find_visible_text(ui_dialog_root(), "Retry"),
           "failed Forget keeps the console and offers retry with Cancel selected");
    if (ui_confirm_active()) overflow_check(ui_dialog_root());
    shot("lab-forget-failed");
    if (blocked) expect(rmdir(blocked_path) == 0, "restore test writes for Forget");
    if (ui_confirm_active()) {
        key(SDLK_RIGHT);
        key(SDLK_RETURN);
        pump(400);
    }
    expect(!ui_confirm_active() && app_host_count() == n_before - 1, "confirming the dialog forgets the console");

    /* forgetting a grouped console removes its PIN pairing and its PSN entry */
    both = find_host(true, true);
    int entries_before = config_host_count(), grouped_before = count_hosts(true, true);
    app_select(both);
    blocked = block_save(blocked_path, sizeof(blocked_path));
    expect(blocked && !app_forget() && app_selected() == both && config_host_count() == entries_before &&
               count_hosts(true, true) == grouped_before && app_host(both) && app_host(both)->lan &&
               app_host(both)->psn,
           "neither route is removed when saving a grouped Forget fails");
    if (blocked) expect(rmdir(blocked_path) == 0, "restore writes for grouped Forget");
    expect(app_forget() && config_load() && config_host_count() == entries_before - 2,
           "retrying grouped Forget persists both removals in one save");
    app_init(ui_app_changed);
    pump(150);
    expect(both >= 0 && config_host_count() == entries_before - 2 && count_hosts(true, true) == grouped_before - 1,
           "forgetting a grouped console removes both of its entries");

    /* forgetting every console leaves the empty state: only the Add tile, nothing selected */
    while (app_host_count() && app_forget()) {} /* do not loop forever on failed writes */
    pump(600);
    fails0 = g_fail;
    home_check("home-empty");
    app_connect();
    expect(app_selected() == -1 && !app_host(app_selected()) && app_conn_state() == CONN_IDLE &&
               config_host_count() == 0 && home_index() == 0 && g_fail == fails0,
           "empty host list: only the Add tile, no selection, Connect does nothing");
    config_load();
    expect(config_host_count() == 0, "forgetting is saved");
    pad_btn(0x131);
    pump(200);
    expect(ui_register_active(), "Cross on the lone Add tile opens Add a console");
    pad_btn(0x132);
    pump(300);
    expect(!ui_register_active(), "Circle closes it again");

    /* startup splash: shows on the top layer, then dismisses itself */
    splash_show();
    pump(250);
    expect(splash_active(), "splash is shown");
    shot("splash");
    pump(1800);
    expect(!splash_active(), "splash auto-dismisses");

    /* a newer release (as at startup): the notice waits for the splash, then names the version and where it is,
     * in the top bar's right end, above the tile row; it goes after 9 s */
    splash_show();
    update_fake("v99.0");
    pump(600);
    bool waited = splash_active() && !home_update_note()[0] && !strcmp(app_update_version(), "99.0");
    pump(1600);
    lv_obj_t *note = find_btn(home_root(), "github.com/renjfk/hotaru-webos");
    expect(waited && !splash_active() && !strcmp(home_update_note(), "Hotaru 99.0 is available") && note &&
               visible(note),
           "a newer release: once the splash is gone, a notice names the version and where to get it");
    lv_area_t row;
    lv_obj_get_coords(home_row(HOME_CONSOLES), &row);
    expect(note && note->coords.y2 < row.y1 && note->coords.x2 < W && note->coords.y1 >= 0,
           "the notice sits in the top bar, above the tile row");
    expect(find_btn(home_root(), "Version 99.0 is available at github.com/renjfk/hotaru-webos") != NULL,
           "Settings > About names the new version too");
    fails0 = g_fail;
    home_check("home-update");
    expect(g_fail == fails0, "the update notice fits Home");
    pump(9000);
    expect(!home_update_note()[0] && note && !visible(note), "the notice goes after 9 s");
    update_fake("v0.0.1");
    pump(100);
    expect(!app_update_version()[0], "an older release is no update");

    test_benchmark();
    app_select(0);
    pump(600);
    test_extra_bench_modes();
    test_bench_faults();
    test_pan_timeline();
    test_audio_health();
    test_preset_report();
    unsetenv("HOTARU_SIM_BENCH_FAULT");
    test_save_retry();
    printf("== %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
