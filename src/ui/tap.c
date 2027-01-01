/* ui/tap.c - route a single SDL tap or drag to the foremost Hotaru surface.
 * The touchscreen controls Hotaru only. No touches are sent to the console. */
#include "tap.h"
#include <stdlib.h>
#include "../app.h"
#include "../log.h"
#include "benchmark_ui.h"
#include "dialog.h"
#include "home.h"
#include "perf.h"
#include "register.h"
#include "splash.h"
#include "stream_menu.h"
#include "ui.h"

#define TAP_LIMIT_MS 700
#define TAP_SLOP     26
#define TAP_ECHO_MS  200

enum { NONE, FINGER, MOUSE, EMULATED };
enum { SPLASH, DIALOG, REGISTER, VIDEO, MENU, CLOSING, CONNECTING, HOME, BENCHMARK };

static struct {
    int source, layer, x, y;
    Sint64 contact, device;
    Uint32 down;
    bool dragging;
    int steps; /* owned by the drag target until release or cancellation */
    int previous, last_x, last_y;
    Uint32 last;
    unsigned seen, phases;
} g_tap;

static int surface(void) {
    if (splash_active()) return SPLASH;
    if (ui_bench_visible()) return BENCHMARK;
    if (ui_dialog_active()) return DIALOG;
    if (ui_register_active()) return REGISTER;
    if (app_conn_state() == CONN_STREAMING) {
        if (ui_stream_menu_open()) return MENU;
        return stream_menu_visible() ? CLOSING : VIDEO;
    }
    return app_conn_state() == CONN_CONNECTING ? CONNECTING : HOME;
}

static bool dispatch(int layer, lv_coord_t x, lv_coord_t y) {
    switch (layer) {
        case SPLASH: splash_hide(); break;
        case DIALOG:
            lv_obj_update_layout(lv_layer_top());
            ui_dialog_tap(x, y);
            break;
        case REGISTER: ui_register_tap(x, y); break;
        case BENCHMARK: ui_bench_tap(x, y); break;
        case MENU: stream_menu_tap(x, y); break;
        case VIDEO: ui_overlay_toggle(); break;
        case HOME:
        case CONNECTING: return home_tap(x, y);
        default: return false;
    }
    return true;
}

static bool nearby(int x, int y, int a, int b) { return abs(x - a) <= TAP_SLOP && abs(y - b) <= TAP_SLOP; }

static void drag(int x, int y, bool finish, bool cancel) {
    if (g_tap.layer == HOME) home_drag(g_tap.x, g_tap.y, x, y, &g_tap.steps, finish, cancel);
    else if (g_tap.layer == VIDEO || g_tap.layer == MENU)
        ui_perf_drag(g_tap.x, g_tap.y, x, y, &g_tap.steps, finish, cancel);
}

void ui_tap_cancel(void) {
    if (g_tap.source != NONE && g_tap.layer == BENCHMARK) ui_bench_contact(BENCH_CONTACT_CANCEL, 0, 0);
    if (g_tap.source != NONE && g_tap.dragging) drag(g_tap.x, g_tap.y, true, true);
    g_tap.source = NONE;
}

/* One marker per event type per launch, even for an incomplete sequence. Never
 * expose positions, IDs, text, passcodes or the contents of any tapped control. */
static void mark_event(bool finger, bool down, bool up) {
    unsigned phase = (finger ? 0u : 3u) + (down ? 0u : up ? 2u : 1u);
    if ((g_tap.phases & (1u << phase)) || ui_dialog_active() || ui_register_active()) return;
    g_tap.phases |= 1u << phase;
    log_msg("HL touch phase=%u", phase);
}

bool ui_tap_active(void) { return g_tap.source != NONE; }

bool ui_tap_event(const SDL_Event *e) {
    int source, x, y;
    Sint64 contact, device;
    bool down = e->type == SDL_FINGERDOWN || e->type == SDL_MOUSEBUTTONDOWN;
    bool up = e->type == SDL_FINGERUP || e->type == SDL_MOUSEBUTTONUP;
    bool finger = e->type == SDL_FINGERDOWN || e->type == SDL_FINGERUP || e->type == SDL_FINGERMOTION;
    if (!finger && e->type != SDL_MOUSEBUTTONDOWN && e->type != SDL_MOUSEBUTTONUP && e->type != SDL_MOUSEMOTION) {
        if (e->type == SDL_KEYDOWN || e->type == SDL_QUIT || e->type == SDL_APP_WILLENTERBACKGROUND ||
            (e->type == SDL_WINDOWEVENT &&
             (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST || e->window.event == SDL_WINDOWEVENT_HIDDEN ||
              e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED)))
            ui_tap_cancel();
        return false;
    }
    mark_event(finger, down, up);
    if (!down && g_tap.source == NONE) return false;
    const int w = lv_disp_get_hor_res(NULL), h = lv_disp_get_ver_res(NULL);
    if (finger) {
        source = FINGER;
        contact = e->tfinger.fingerId;
        device = e->tfinger.touchId;
        float fx = e->tfinger.x, fy = e->tfinger.y;
        if (!(fx >= 0 && fx <= 1 && fy >= 0 && fy <= 1)) {
            ui_tap_cancel();
            return false;
        }
        x = LV_MIN(w - 1, (int)(fx * w));
        y = LV_MIN(h - 1, (int)(fy * h));
    } else {
        bool motion = e->type == SDL_MOUSEMOTION;
        if (!motion && e->button.button != SDL_BUTTON_LEFT) return false;
        device = motion ? e->motion.which : e->button.which;
        source = device == SDL_TOUCH_MOUSEID ? EMULATED : MOUSE;
        contact = 0;
        if (motion && source != g_tap.source) return false;
        Uint32 id = motion ? e->motion.windowID : e->button.windowID;
        SDL_Window *win = id ? SDL_GetWindowFromID(id) : NULL;
        int width = w, height = h;
        if (win) SDL_GetWindowSize(win, &width, &height);
        int mx = motion ? e->motion.x : e->button.x, my = motion ? e->motion.y : e->button.y;
        if (mx < 0 || my < 0 || mx >= width || my >= height) {
            ui_tap_cancel();
            return false;
        }
        x = (int)((Sint64)mx * w / width);
        y = (int)((Sint64)my * h / height);
    }
    Uint32 now = SDL_GetTicks();
    if (down) {
        /* A single physical contact can produce both a finger pair and a mouse pair.
         * Accept either alone, even if a TV supplies only SDL_TOUCH_MOUSEID. */
        if (g_tap.source != NONE) {
            if (source != g_tap.source && nearby(x, y, g_tap.x, g_tap.y)) return false;
            /* A second contact invalidates the gesture. A new down from a stale
             * contact can recover if the platform never delivered its release. */
            bool stale = now - g_tap.down > TAP_LIMIT_MS && source == g_tap.source && device == g_tap.device &&
                         contact == g_tap.contact;
            ui_tap_cancel();
            if (!stale) return false;
        }
        if (g_tap.previous && g_tap.previous != source && now - g_tap.last < TAP_ECHO_MS &&
            nearby(x, y, g_tap.last_x, g_tap.last_y))
            return false;
        g_tap.source = source;
        g_tap.contact = contact;
        g_tap.device = device;
        g_tap.down = now;
        g_tap.layer = surface();
        g_tap.x = x;
        g_tap.y = y;
        g_tap.dragging = false;
        g_tap.steps = 0;
        if (g_tap.layer == BENCHMARK) ui_bench_contact(BENCH_CONTACT_DOWN, x, y);
        return false;
    }
    if (source != g_tap.source || device != g_tap.device || contact != g_tap.contact) return false;
    if (surface() != g_tap.layer) {
        ui_tap_cancel();
        return false;
    }
    if (g_tap.layer == BENCHMARK) ui_bench_contact(up ? BENCH_CONTACT_UP : BENCH_CONTACT_MOVE, x, y);
    if (!g_tap.dragging && !nearby(x, y, g_tap.x, g_tap.y)) {
        g_tap.dragging = true;
        lv_obj_update_layout(lv_scr_act());
    }
    if (g_tap.dragging) drag(x, y, up, false);
    if (!up) return false;
    g_tap.source = NONE;
    if (!g_tap.dragging && now - g_tap.down > TAP_LIMIT_MS) return false;
    g_tap.previous = source;
    g_tap.last = now;
    g_tap.last_x = x;
    g_tap.last_y = y;
    /* At most one marker per source per launch. Never record coordinates or digits. */
    if (g_tap.layer != DIALOG && g_tap.layer != REGISTER && !(g_tap.seen & (1u << source))) {
        g_tap.seen |= 1u << source;
        log_msg("HL touch source=%d", source);
    }
    if (!g_tap.dragging) {
        lv_obj_update_layout(lv_scr_act());
        return dispatch(g_tap.layer, (lv_coord_t)g_tap.x, (lv_coord_t)g_tap.y);
    }
    return g_tap.steps != 0;
}
