/* Compare raw finger reports with the actual last pad submitted by app.c.
 * Never ask for a filtered sample here: Native consumes a queue on each read. */
#include "touch_debug.h"
#include "controls.h"
#include "theme.h"
#include "../chiaki/session.h"
#include "../input/input.h"
#include "../config/config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 548, HEIGHT = 308, PAD_W = 244, PAD_H = 100, MARGIN = 34, DRAW_MS = 50, NOTE_MS = 1600 };
typedef struct {
    bool down;
    unsigned id, x, y;
} point_t;

typedef struct {
    bool click;
    point_t finger[2];
} pad_t;

static struct {
    lv_obj_t *box, *mode, *action, *button[2], *point[2][2], *line[2][2];
    bool visible, last_click;
    unsigned serial;
    uint32_t last, when;
    point_t origin[2];
    const char *gesture;
} g;

static void set(lv_obj_t *o, const char *s) {
    if (strcmp(lv_label_get_text(o), s)) lv_label_set_text(o, s);
}

static lv_obj_t *caption(lv_obj_t *parent, int x, int y, uint32_t color, const char *text) {
    lv_obj_t *o = ctl_label(parent, FONT_SMALL, color, text);
    lv_obj_set_pos(o, x, y);
    return o;
}

static void create(void) {
    g.box = ctl_rect(lv_layer_top(), WIDTH, HEIGHT, R_MD, COL_INSET, 222);
    caption(g.box, 20, 15, COL_INFO, "TOUCHPAD DEBUG");
    g.mode = caption(g.box, 404, 15, COL_TEXT, "");
    for (int col = 0; col < 2; ++col) {
        int x = col ? 284 : 20;
        caption(g.box, x, 49, COL_TEXT, col ? "To engine" : "Controller");
        g.button[col] = caption(g.box, x + 128, 49, COL_TEXT, "");
        lv_obj_t *pad = ctl_rect(g.box, PAD_W, PAD_H, R_SM, COL_TRACK, LV_OPA_COVER);
        lv_obj_set_pos(pad, x, 77);
        lv_obj_set_pos(ctl_rect(pad, 1, PAD_H, 0, COL_DIM, LV_OPA_60), PAD_W / 2, 0);
        caption(pad, 16, 40, COL_MUTED, "L");
        caption(pad, PAD_W - 27, 40, COL_MUTED, "R");
        for (int slot = 0; slot < 2; ++slot) {
            uint32_t color = slot ? COL_PS_SQUARE : COL_PS_TRIANGLE;
            g.point[col][slot] = ctl_rect(pad, 16, 16, R_PILL, color, LV_OPA_COVER);
            g.line[col][slot] = caption(g.box, x, 191 + slot * 25, color, "");
        }
    }
    lv_obj_set_pos(ctl_rect(g.box, WIDTH - 40, 1, 0, COL_DIM, LV_OPA_60), 20, 248);
    caption(g.box, 20, 266, COL_SUBTLE, "Last gesture");
    g.action = caption(g.box, 161, 266, COL_TEXT, "");
}

static void note(const char *s, uint32_t now) {
    g.when = now;
    g.gesture = s;
}

/* These labels describe the controller, independent of the game's bindings. */
static void observe(const pad_t *p, uint32_t now) {
    bool both = p->finger[0].down && p->finger[1].down;
    if (p->click && !g.last_click && !p->finger[0].down && !p->finger[1].down) note("Press (no position)", now);
    if (both) note(p->click ? "Two fingers + press" : "Two fingers", now);
    for (int i = 0; i < 2; ++i) {
        point_t pt = p->finger[i];
        point_t *start = &g.origin[i];
        if (!pt.down || !start->down || start->id != pt.id || p->click || g.last_click || both) *start = pt;
        if (!pt.down || both) continue;
        if (p->click) note(pt.x < 960 ? "Left press" : "Right press", now);
        else {
            int dx = (int)pt.x - (int)start->x, dy = (int)pt.y - (int)start->y;
            if (abs(dx) >= 24 && abs(dx) > abs(dy)) note(dx < 0 ? "Swipe left" : "Swipe right", now);
            else if (abs(dy) >= 24 && abs(dy) > abs(dx)) note(dy < 0 ? "Swipe up" : "Swipe down", now);
        }
    }
    g.last_click = p->click;
}

static void paint(int col, const pad_t *p, bool online, unsigned max_y) {
    set(g.button[col], !online ? "Offline" : p->click ? "Pressed" : "Released");
    for (int i = 0; i < 2; ++i) {
        point_t pt = p->finger[i];
        lv_obj_t *dot = g.point[col][i];
        if (!pt.down) {
            if (!lv_obj_has_flag(dot, LV_OBJ_FLAG_HIDDEN)) lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN);
            set(g.line[col][i], i ? "2    --" : "1    --");
            continue;
        }
        lv_obj_set_pos(dot, (int)(pt.x * (PAD_W - 16) / 1919), (int)(pt.y * (PAD_H - 16) / max_y));
        if (lv_obj_has_flag(dot, LV_OBJ_FLAG_HIDDEN)) lv_obj_clear_flag(dot, LV_OBJ_FLAG_HIDDEN);
        char buf[48];
        snprintf(buf, sizeof(buf), "%d    ID %u    %u, %u", i + 1, pt.id, pt.x, pt.y);
        set(g.line[col][i], buf);
    }
}

bool ui_touch_debug_tick(bool enabled, bool health_on_right) {
    if (!enabled || !input_streaming() || !config_get()->input.touch_debug) {
        if (g.visible) {
            lv_obj_add_flag(g.box, LV_OBJ_FLAG_HIDDEN);
            g.visible = false;
        }
        return false;
    }
    if (!g.box) create();
    unsigned serial = input_pad_serial();
    uint32_t now = SDL_GetTicks();
    if (!g.visible || serial != g.serial) {
        g.serial = serial;
        g.gesture = NULL;
        g.last_click = false;
        memset(g.origin, 0, sizeof(g.origin));
        g.last = now - DRAW_MS;
        g.visible = true;
        lv_obj_clear_flag(g.box, LV_OBJ_FLAG_HIDDEN);
    }
    input_pad_t raw = { 0 };
    bool online = input_pad_get(&raw);
    pad_t physical = { (raw.buttons & PAD_BTN_TOUCHPAD) != 0,
                       { { raw.touch_down, raw.touch_id, raw.touch_x, raw.touch_y },
                         { raw.touch2_down, raw.touch2_id, raw.touch2_x, raw.touch2_y } } };
    observe(&physical, now);
    if (now - g.last < DRAW_MS) return true;
    g.last = now;
    const session_pad_t *s = session_last_pad();
    pad_t sent = { (s->buttons & SESSION_PAD_BTN_TOUCHPAD) != 0,
                   { { s->touch_down, s->touch_id, s->touch_x, s->touch_y },
                     { s->touch2_down, s->touch2_id, s->touch2_x, s->touch2_y } } };
    static const char *const modes[] = { [PAD_TOUCH_NATIVE] = "Native",
                                         [PAD_TOUCH_SMART] = "Smart",
                                         [PAD_TOUCH_PRESS] = "On press",
                                         [PAD_TOUCH_CLICK_ONLY] = "Click only" };
    lv_obj_set_pos(g.box, health_on_right ? MARGIN : lv_disp_get_hor_res(NULL) - WIDTH - MARGIN, MARGIN);
    set(g.mode, modes[config_get()->input.touch_mode]);
    set(g.action, !online ? "Controller disconnected" : g.gesture && now - g.when < NOTE_MS ? g.gesture : "--");
    paint(0, &physical, online, 1079);
    const config_host_t *host = session_active_host();
    paint(1, &sent, online, host && !host->is_ps5 ? 942 : 1079);
    return true;
}
