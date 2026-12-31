/* main.c - entry point: init the modules, wire them together, run the loop.
 *
 * Hotaru is a PlayStation Remote Play client (chiaki-ng port) for LG
 * webOS TVs. Module map: see AGENTS.md.
 *
 * Probe mode (log.h) is forced on for the run by HOTARU_PROBE=1, by the flag file
 * PROBE_FLAG (touch it over SSH before launching), or by a launch parameter
 * {"probe": true}. The logger keeps input event categories and frame timing.
 * It discards launch arguments, typed text and key values.
 */
#include <SDL.h>
#include <lvgl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef HOTARU_SIM
#include <SDL_webOS.h> /* SDL_HINT_WEBOS_ACCESS_POLICY_KEYS_BACK, SDL_WEBOS_SCANCODE_BACK */
#endif

#include "app.h"
#include "benchmark.h"
#include "ui/benchmark_ui.h"
#include "config/config.h"
#ifdef HOTARU_HAVE_CORE
#include "config/upgrade.h"
#include "chiaki/core_loader.h"
#endif
#include "input/input.h"
#include "log.h"
#include "platform/display.h"
#include "platform/tv.h"
#include "ui/batt_notice.h"
#include "ui/perf.h"
#ifdef HOTARU_HAVE_LIBCHIAKI
#include <chiaki/packetstats.h>
#ifndef HOTARU_FIX_STATS
#error "Lab X requires a fresh libchiaki build. Run scripts/chiaki-lib-build-webos.sh first."
#endif
#endif
#include "ui/splash.h"
#include "ui/theme.h"
#include "ui/tap.h"
#include "ui/ui.h"
#include "ui/ui_monitor.h"

#define PROBE_FLAG     "/tmp/hotaru-labx-probe"
#define PROBE_FRAME_MS 5000

static bool probe_requested(int argc, char **argv) {
    const char *env = getenv("HOTARU_PROBE");
    if (env && *env && strcmp(env, "0") != 0) return true;
    if (access(PROBE_FLAG, F_OK) == 0) return true;
    for (int i = 1; i < argc; i++) {
        const char *p = strstr(argv[i], "\"probe\"");
        if (!strcmp(argv[i], "--probe") || (p && strstr(p, "true"))) return true;
    }
    return false;
}

/* ---------- probe mode: SDL events and frame timing ---------- */

static void probe_sdl_event(const SDL_Event *e) {
    static Uint32 motion_next;
    if (!log_probe_on()) return;
    switch (e->type) {
        case SDL_KEYDOWN:
        case SDL_KEYUP: log_probe("sdl: key event"); break;
        case SDL_TEXTINPUT:
        case SDL_TEXTEDITING: break;
        case SDL_MOUSEMOTION:
            if ((Sint32)(SDL_GetTicks() - motion_next) < 0) break; /* a pointer streams these */
            motion_next = SDL_GetTicks() + 250;
            log_probe("sdl: pointer motion");
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: log_probe("sdl: pointer button"); break;
        case SDL_MOUSEWHEEL: log_probe("sdl: wheel %d,%d", e->wheel.x, e->wheel.y); break;
        case SDL_WINDOWEVENT: log_probe("sdl: window event %d", e->window.event); break;
        default: log_probe("sdl: event 0x%x", e->type); break;
    }
}

/* resident memory and CPU time from /proc (the TV); -1 where there is none (macOS) */
static long proc_rss_kb(void) {
    long pages = -1, rss = -1;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = -1;
    fclose(f);
    return rss < 0 ? -1 : rss * (sysconf(_SC_PAGESIZE) / 1024);
}

static long proc_cpu_ticks(int *threads) {
    if (threads) *threads = -1;
    char buf[1024];
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *p = strrchr(buf, ')'); /* the command name may hold spaces */
    unsigned long ut = 0, st = 0;
    int count = -1;
    if (!p ||
        sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu %*d %*d %*d %*d %d", &ut, &st, &count) < 2)
        return -1;
    if (threads && count > 0) *threads = count;
    return (long)(ut + st);
}

/* One local summary per ten seconds, including benchmark streams. Sample
 * outside session locks. Never merge two different streaming connections. */
static void stream_resources(bool active) {
    static struct {
        bool running;
        uint32_t start, last;
        long initial, previous, peak_rss;
        int peak_cpu;
    } s;
    if (!active) {
        s.running = false;
        return;
    }
    uint32_t now = SDL_GetTicks();
    if (s.running && now - s.last < 1000) return;
    int threads;
    long cpu = proc_cpu_ticks(&threads), rss = proc_rss_kb();
    if (!s.running) {
        s.running = true;
        s.start = s.last = now;
        s.initial = s.previous = cpu;
        s.peak_cpu = -1;
        s.peak_rss = rss;
        return;
    }
    long hz = sysconf(_SC_CLK_TCK);
    if (hz > 0 && s.previous >= 0 && cpu >= s.previous) {
        int pct = (int)((cpu - s.previous) * 100000.0 / hz / (now - s.last));
        if (pct > s.peak_cpu) s.peak_cpu = pct;
    }
    if (rss > s.peak_rss) s.peak_rss = rss;
    s.last = now;
    s.previous = cpu;
    if (now - s.start < 10000) return;
    int avg =
        hz > 0 && s.initial >= 0 && cpu >= s.initial ? (int)((cpu - s.initial) * 100000.0 / hz / (now - s.start)) : -1;
    int zone = -1;
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (f) {
        if (fscanf(f, "%d", &zone) != 1 || zone < 1000 || zone > 160000) zone = -1;
        fclose(f);
    }
    log_msg("HL decoder resource_ms=%u app_cpu_pct=%d peak_cpu_pct=%d rss_kib=%ld peak_rss_kib=%ld threads=%d "
            "resource_zone_mc=%d",
            (unsigned)(now - s.start), avg, s.peak_cpu, rss, s.peak_rss, threads, zone);
    s.start = now;
    s.initial = cpu;
    s.peak_cpu = -1;
    s.peak_rss = rss;
}

static void probe_frame(double handler_ms, bool restart) {
    static struct {
        Uint32 since;
        unsigned loops;
        double sum, max;
        long cpu;
    } s;
    if (restart) s.since = 0;
    Uint32 now = SDL_GetTicks();
    s.loops++;
    s.sum += handler_ms;
    if (handler_ms > s.max) s.max = handler_ms;
    if (s.since && now - s.since < PROBE_FRAME_MS) return;
    unsigned frames;
    unsigned long px;
    display_take_stats(&frames, &px);
    long cpu = proc_cpu_ticks(NULL);
    if (s.since) {
        double secs = (now - s.since) / 1000.0;
        long rss = proc_rss_kb();
        int load = cpu >= 0 && s.cpu >= 0 ? (int)((cpu - s.cpu) * 100.0 / sysconf(_SC_CLK_TCK) / secs) : -1;
        log_frame_sample(now - s.since, frames, px, lv_disp_get_hor_res(NULL) * lv_disp_get_ver_res(NULL), s.loops,
                         s.sum, s.max, rss < 0 ? -1 : rss / 1024, load);
    }
    s.since = now ? now : 1;
    s.loops = 0;
    s.sum = s.max = 0;
    s.cpu = cpu;
}

static void poll_sdl(bool measure) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        bool sample = measure && (e.type == SDL_KEYDOWN || e.type == SDL_FINGERUP || e.type == SDL_MOUSEBUTTONUP);
        Uint64 started = sample ? SDL_GetPerformanceCounter() : 0;
        probe_sdl_event(&e);
        bool accepted = ui_tap_event(&e);
        ui_bench_lifecycle(&e);
        if (e.type == SDL_QUIT) {
            log_msg("sdl QUIT");
            /* over a running stream, Back/Home opens the menu instead of quitting */
            if (app_bench_running()) app_bench_cancel();
            else if (app_conn_state() == CONN_STREAMING) ui_overlay_toggle();
            else app_quit();
        } else if (e.type == SDL_TEXTINPUT) input_remote_text(e.text.text);
        else if (e.type == SDL_KEYDOWN) {
            SDL_Keycode k = e.key.keysym.sym;
            bool back = (k == SDLK_ESCAPE);
#ifdef SDLK_AC_BACK
            if (k == SDLK_AC_BACK) back = true;
#endif
#ifndef HOTARU_SIM
            if (e.key.keysym.scancode == SDL_WEBOS_SCANCODE_BACK) back = true; /* the claimed TV remote Back */
#endif
            if (back) {
                /* one level back: over a stream it opens/closes the menu; at Home's top level it exits */
                accepted = ui_back();
                if (!accepted) app_quit();
            } else {
                accepted = input_remote_key(k, e.key.keysym.mod);
            }
        }
#ifdef HOTARU_SIM
        else if (e.type == SDL_MOUSEWHEEL)
            input_sim_wheel(e.wheel.preciseY);
#endif
        if (accepted) {
            lv_disp_trig_activity(NULL);
            if (started) ui_monitor_input(started);
        }
    }
}

int main(int argc, char **argv) {
    log_init(LOG_PATH);
#ifdef HOTARU_HAVE_LIBCHIAKI
    log_msg("HL build variant=3 fix=%d", chiaki_lab_mode());
#endif
    log_msg("Hotaru Lab X2 %s starting (LVGL %d.%d.%d)", HOTARU_VERSION, LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR,
            LVGL_VERSION_PATCH);

#ifndef HOTARU_SIM
    /* the TV keeps the Back key for itself unless the app claims it; after this the
     * press arrives as SDL_WEBOS_SCANCODE_BACK (handled in poll_sdl) */
    SDL_SetHint(SDL_HINT_WEBOS_ACCESS_POLICY_KEYS_BACK, "true");
#endif

    lv_init();
#ifdef HOTARU_HAVE_CORE
    int verified_fd = -1;
    int backup = upgrade_snapshot(config_path(), &verified_fd);
#ifdef __linux__
    bool loaded = backup >= 0 && config_load_verified(verified_fd);
#else
    bool loaded = config_load();
#endif
#else
    config_load();
#endif
    /* The draw-buffer count is fixed when the display registers with LVGL. */
    if (!display_init(config_get()->lab.single_framebuffer)) {
        log_close();
        return 1;
    }
    theme_init(display_get());
#ifdef HOTARU_HAVE_CORE
    bool eligible = false;
    for (int i = 0; i < config_host_count(); ++i) {
        const config_host_t *h = config_host(i);
        if (h && h->is_ps5 && session_core_eligible(h)) eligible = true;
    }
    /* Load only the bundled module, without starting a network session or signing in. */
    bool available = session_core_local() != NULL;
    log_msg("HL connection x2=1 module=%d loaded=%d snapshot=%d lan_ready=%d selected_core=%d", (int)available,
            (int)loaded, backup, (int)eligible, (int)config_get()->lab.core);
    if (backup < 0 || (backup > 0 && !loaded)) {
        log_msg("HL connection x2_config_guard=1");
        log_close();
        return 1;
    }
#endif
    if (probe_requested(argc, argv)) app_probe_force();
    app_init(ui_app_changed);
    ui_create();
    log_msg("UI created (%dx%d)", lv_disp_get_hor_res(NULL), lv_disp_get_ver_res(NULL));
#ifndef HOTARU_SIM
    log_msg("backend: BACK key policy=%s", SDL_GetHint(SDL_HINT_WEBOS_ACCESS_POLICY_KEYS_BACK));
    log_msg("backend: SDL %d.%d.%d, video driver=%s", SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_PATCHLEVEL,
            SDL_GetCurrentVideoDriver());
#endif
    log_msg("sdl: text input %s, screen keyboard %s", SDL_IsTextInputActive() ? "active" : "inactive",
            SDL_HasScreenKeyboardSupport() ? "supported" : "not supported");

    const input_hooks_t hooks = {
        .tab_step = ui_tab_step,
        .quit = app_quit,
        .pad_changed = ui_set_pad_state,
        .scroll_fallback = ui_scroll_fallback,
        .back = ui_pad_back,
        .menu = ui_overlay_toggle,
        .shift = ui_pad_shift,
    };
    input_init(ui_group(), &hooks);

    if (!getenv("HOTARU_NO_SPLASH")) splash_show();

    bool was_probing = false;
    while (app_running()) {
        bool measure = ui_monitor_tick();
        Uint64 loop_start = measure ? SDL_GetPerformanceCounter() : 0;
        poll_sdl(measure);
        input_tick();
        Uint64 app_start = measure ? SDL_GetPerformanceCounter() : 0;
        app_tick();
        Uint64 app_end = measure ? SDL_GetPerformanceCounter() : 0;
        ui_bench_tick();
        /* while streaming the NDL video plane shows through the app surface; the LVGL UI is
         * drawn only for the overlay menu, repainted all the time, and for the low-battery pill, drawn
         * once when it changes (nothing when neither shows) */
        bool streaming = app_conn_state() == CONN_STREAMING;
        stream_resources(streaming && config_get()->lab.logging && config_get()->lab.extended_stats);
        display_set_video(streaming);
        bool monitor = ui_perf_tick(streaming && !ui_bench_visible());
        batt_notice_tick(streaming); /* a low-battery pill over the stream, a few seconds at a time */
        display_set_repaint(ui_overlay_open(), config_get()->lab.adaptive_menu);
        display_set_draw(!streaming || monitor || ui_bench_visible() || ui_overlay_open() || batt_notice_visible());
        /* Input or a session update may have covered Home since this pass started. */
        if (measure) measure = ui_monitor_tick();
        if (measure) display_timing_begin(ui_monitor_panel());
        bool probing = log_probe_on();
        Uint64 t0 = probing || measure ? SDL_GetPerformanceCounter() : 0;
        uint32_t next_ms = lv_timer_handler();
        Uint64 end = probing || measure ? SDL_GetPerformanceCounter() : 0;
        if (measure) {
            double present_ms;
            Uint64 at = display_timing_end(&present_ms);
            if (at) {
                double ms = 1000.0 / (double)SDL_GetPerformanceFrequency();
                ui_monitor_redraw((end - loop_start) * ms, (app_end - app_start) * ms, (end - t0) * ms, present_ms, at);
            }
        }
        if (probing) probe_frame((double)(end - t0) * 1000.0 / (double)SDL_GetPerformanceFrequency(), !was_probing);
        was_probing = probing;
        /* Keep polling evdev even when LVGL has no deadlines. Input, gestures
         * and active sessions stay on the normal 5 ms cadence. */
        bool idle = config_get()->lab.idle_sleep && next_ms > 5 && !ui_tap_active() &&
                    lv_disp_get_inactive_time(NULL) >= 2000 && ui_monitor_idle_home();
        SDL_Delay(idle ? LV_MIN(next_ms, 16u) : 5u);
    }
    log_msg("exiting");
    display_shutdown();
    log_close();
    return 0;
}
