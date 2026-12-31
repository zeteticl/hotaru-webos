/* ui/home.c - Home: tiles, hero, quick cards, the connecting screen (see home.h). */
#include "home.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "../benchmark.h"
#include "../config/config.h"
#include "../log.h"
#include "art.h"
#include "controls.h"
#include "dialog.h"
#include "home_internal.h"
#include "logo.h"
#include "motion.h"
#include "register.h"
#include "splash.h"
#include "tap.h"

#define TILE_S           176                     /* resting tile */
#define TILE_F           256                     /* focused tile */
#define ICON_D           (104 * TILE_F / TILE_S) /* a settings tile's circle, at the focused size: 104 px at rest */
#define LOGO_D           (112 * TILE_F / TILE_S)
#define TILE_GAP         28
#define PEEK_OPA         LV_OPA_50 /* the tile before the focus, cut by the screen edge: there is more that way */
#define ROW_Y            168
#define NAME_W           430 /* the focused tile's name, beside it */
#define HERO_Y           488
#define ART_CX           1520 /* key art: centre line and the floor it stands on */
#define ART_CY           650
#define FLOOR_Y          884
#define ART_W            580
#define ART_H            470
#define QCARD_W          360
#define QCARD_H          132
#define QCARD_SUB_Y      96 /* under a quick card's value: the controller's battery */
#define MOVE_MS          280
#define SETTINGS_MOVE_MS 150
#define DRAG_FIRST       80  /* pixels to select the next tile */
#define DRAG_STEP        140 /* additional pixels per tile */
#define DRAG_EDGE        48  /* maximum overscroll at either end */
#define MAX_TILES        (CONFIG_MAX_HOSTS + 1)
#define TOAST_MS         4500
#define GLOW_LIFT        0x202020 /* the glow is the backdrop tint, lighter */
#define CONN_GLOW        0x3a6fd0
/* tile gradients: console tiles by kind, the Add tile, settings tiles (tint lifted by SET_LIFT) */
#define TILE_PS5     0x2d528f
#define TILE_PS4     0x3b4fa0
#define TILE_LOW     0x0f1a33
#define TILE_ADD     0x1a2338
#define TILE_ADD_LOW 0x101626
#define TILE_SET_LOW 0x0c1424
#define SET_LIFT     0x101010
/* the notice: an icon beside two lines, over the top bar's right end (its controller, avatar and
 * clock take no keys), centred on the top bar's 52 px row. It carries the update check's message
 * and the last failure: one slot, one shape, one animation. */
#define NOTICE_MS       9000 /* long enough to read the second line */
#define NOTICE_ERROR_MS 9000 /* the same, and an error is worth no less */
#define NOTICE_WAIT     500  /* how often a waiting update notice looks whether Home is free */
#define NOTICE_ICON     48   /* as tall as the two lines */
#define NOTICE_PAD      18   /* above and below them */
#define NOTICE_SIDE     SP_XL
#define NOTICE_GAP      20
#define NOTICE_BORDER   2
#define NOTICE_H        (NOTICE_ICON + 2 * NOTICE_PAD + 2 * NOTICE_BORDER)
#define NOTICE_Y        (HOME_SAFE_Y - 4 + 26 - NOTICE_H / 2)
#define NOTICE_RISE     24  /* it drops in from above and rises away */
#define NOTICE_MAX_W    960 /* a long reason (up to 127 characters) stops short of the tabs */
#define NOTICE_TEXT_MAX 160 /* the room app.c keeps for a failure's what and why, with an ellipsis */

enum { SEC__N = 2 };
enum { ACT__N = 3 };
enum { CARD_QUALITY, CARD_SMOOTH, CARD_PAD, CARD__N };
enum { MENU_NONE, MENU_ROUTE, MENU_OPTIONS };
enum { KEY_ART_PS4, KEY_ART_PS5, KEY_ART_UNKNOWN, KEY_ART__N }; /* the hero's key art, one at a time */

/* backdrop tints, picked per console by its name so each keeps its colour */
static const uint32_t g_tints[] = { 0x1d57b8, 0x4b3a92, 0x0e6b78, 0x7a3560, 0x2f5f8a, 0x3a4356 };

typedef struct {
    lv_obj_t *tile, *art;
    bool zooms;
} tile_t;

static struct {
    lv_obj_t *root, *bg, *glow, *art[KEY_ART__N], *tabs[SEC__N], *row[SEC__N], *ttl, *ttl_name, *ttl_sub, *hints;
    tile_t tiles[SEC__N][MAX_TILES];
    int n[SEC__N], sec, focus[SEC__N], item;
    home_zone_t zone;
    lv_obj_t *hero, *h_text, *h_over, *h_title, *h_meta, *h_dot, *actions, *btn[ACT__N], *route_lbl;
    lv_obj_t *cards, *card[CARD__N], *card_val[CARD__N], *card_pad_box, *card_pad_batt;
    lv_obj_t *pad_box, *pad_img, *pad_dot, *avatar, *avatar_lbl, *clock;
    lv_obj_t *conn, *conn_art_box, *conn_title, *conn_bar, *conn_pct, *conn_hints;
    lv_obj_t *toast, *toast_lbl;
    lv_obj_t *notice, *notice_logo, *notice_warn, *notice_title, *notice_detail;
    bool notice_error; /* an error holds the slot: the update check steps back */
    lv_timer_t *clock_timer, *toast_timer, *notice_wait, *notice_hide;
    ctl_menu_t menu;
    int menu_kind;
    int forget_target; /* invalidated if the list or selection changes during confirmation */
    art_id_t pad_art;
    conn_state_t conn_shown;
    bool psn_offer_shown, psn_selected;
    unsigned err_shown; /* the failure generation last shown, so one is not repeated */
} g;

static void paint(void);

/* ---------- small helpers ---------- */

static void set_text(lv_obj_t *label, const char *text) {
    if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

static uint32_t host_tint(const app_host_t *h) {
    if (!h) return COL_TINT_NEUTRAL;
    uint32_t hash = 5381;
    for (const char *p = h->name; *p; p++) hash = hash * 33 + (unsigned char)*p;
    return g_tints[hash % (sizeof(g_tints) / sizeof(g_tints[0]))];
}

static void shake(lv_obj_t *o) { motion_from(o, MO_TX, 18, 0, 420, 0, motion_shake); }

static bool on_add_tile(void) { return g.focus[HOME_CONSOLES] >= app_host_count(); }
static const app_host_t *focused_host(void) { return app_host(g.focus[HOME_CONSOLES]); }

/* frosted pill/round button: white with dark text when focused */
static lv_obj_t *button(lv_obj_t *parent, lv_coord_t w, lv_coord_t h) {
    lv_obj_t *b = ctl_obj(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_20, 0);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_text_color(b, C(COL_TEXT), 0);
    return b;
}

static void button_focus(lv_obj_t *b, bool on) {
    motion_to(b, MO_BG_OPA, on ? LV_OPA_COVER : LV_OPA_20, 200, 0, NULL);
    motion_color(b, LV_STYLE_TEXT_COLOR, on ? COL_ON_FROST : COL_TEXT, 200);
    motion_to(b, MO_GROW, on ? 6 : 0, 300, 0, motion_spring);
}

static bool action_visible(int a) { return !lv_obj_has_flag(g.btn[a], LV_OBJ_FLAG_HIDDEN); }

/* ---------- toast ---------- */

static void toast_hide_cb(lv_timer_t *t) {
    (void)t;
    g.toast_timer = NULL;
    motion_to(g.toast, MO_OPA, LV_OPA_TRANSP, 300, 0, NULL);
}

static lv_coord_t text_width(lv_obj_t *label) {
    lv_point_t sz;
    lv_txt_get_size(&sz, lv_label_get_text(label), lv_obj_get_style_text_font(label, 0), 0, 0, LV_COORD_MAX,
                    LV_TEXT_FLAG_NONE);
    return sz.x;
}

/* width from the text: a content-sized parent with a centred child is not resolved by LVGL 8 */
static void fit_width(lv_obj_t *box, lv_obj_t *label, lv_coord_t pad) {
    lv_obj_set_width(box, text_width(label) + 2 * pad);
}

static void toast(const char *text, uint32_t col) {
    lv_label_set_text(g.toast_lbl, text);
    fit_width(g.toast, g.toast_lbl, SP_2XL);
    lv_obj_set_style_text_color(g.toast_lbl, C(col), 0);
    motion_from(g.toast, MO_TY, 30, 0, 320, 0, NULL);
    motion_to(g.toast, MO_OPA, LV_OPA_COVER, 200, 0, NULL);
    if (g.toast_timer) lv_timer_del(g.toast_timer);
    g.toast_timer = lv_timer_create(toast_hide_cb, TOAST_MS, NULL);
    lv_timer_set_repeat_count(g.toast_timer, 1);
}

/* ---------- the notice ---------- */

static void notice_hidden_cb(lv_obj_t *o) {
    if (!g.notice_hide) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static void notice_fade_out(void) {
    g.notice_hide = NULL;
    g.notice_error = false; /* the slot is free for the update check again */
    motion_to(g.notice, MO_TY, -NOTICE_RISE, 320, 0, lv_anim_path_ease_in);
    motion_then(g.notice, MO_OPA, LV_OPA_TRANSP, 280, lv_anim_path_ease_in, notice_hidden_cb);
}

static void notice_hide_cb(lv_timer_t *t) {
    (void)t;
    notice_fade_out();
}

/* a retry started: the old failure's message steps back before its time is up. The update check's
 * notice keeps its own time, whether or not a session is starting. */
static void notice_dismiss(void) {
    if (!g.notice_error) return;
    if (g.notice_hide) {
        lv_timer_del(g.notice_hide);
        g.notice_hide = NULL;
    }
    notice_fade_out();
}

/* One line that fits: a line wider than the notice allows loses its tail and ends in an ellipsis.
 * (LVGL's own LV_LABEL_LONG_DOT rewrites the label's text in place, which readers then see cut, so
 * the text kept here is the text shown.) */
static void fit_line(char *out, size_t cap, const char *in, const lv_font_t *font, lv_coord_t avail) {
    snprintf(out, cap, "%s", in);
    lv_point_t sz;
    lv_txt_get_size(&sz, out, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x <= avail) return;
    size_t n = strlen(out);
    for (; n > 0; n--) {
        if (((unsigned char)out[n] & 0xC0) == 0x80) continue; /* a UTF-8 continuation byte */
        out[n] = (char)0;
        snprintf(out + n, cap - n, "...");
        lv_txt_get_size(&sz, out, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (sz.x <= avail) return;
    }
    snprintf(out, cap, "...");
}

/* One message, two lines: what happened, then why. The update check's notice and a failed action
 * share the slot and the shape; an error wins while it is up, and the update is still named in
 * Settings > About after it. */
static void notice_show(bool error, const char *title, const char *detail, uint32_t ms) {
    /* both lines get the room they need up to the maximum, then an ellipsis */
    lv_coord_t x = NOTICE_SIDE + NOTICE_ICON + NOTICE_GAP;
    lv_coord_t avail = NOTICE_MAX_W - x - NOTICE_SIDE - 2 * NOTICE_BORDER;
    char t[NOTICE_TEXT_MAX], d[NOTICE_TEXT_MAX];
    fit_line(t, sizeof(t), title, FONT_BODY, avail);
    fit_line(d, sizeof(d), detail, FONT_CAPTION, avail);
    lv_label_set_text(g.notice_title, t);
    lv_label_set_text(g.notice_detail, d);
    lv_obj_set_style_text_color(g.notice_title, C(error ? COL_DANGER_TEXT : COL_TEXT), 0);
    if (error) {
        lv_obj_add_flag(g.notice_logo, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g.notice_warn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(g.notice_logo, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g.notice_warn, LV_OBJ_FLAG_HIDDEN);
    }
    g.notice_error = error;
    lv_obj_set_width(g.notice, x + LV_MAX(text_width(g.notice_title), text_width(g.notice_detail)) + NOTICE_SIDE +
                                   2 * NOTICE_BORDER);
    lv_obj_clear_flag(g.notice, LV_OBJ_FLAG_HIDDEN);
    motion_from(g.notice, MO_TY, -NOTICE_RISE, 0, 360, 0, NULL);
    motion_to(g.notice, MO_OPA, LV_OPA_COVER, 240, 0, NULL);
    if (g.notice_hide) lv_timer_del(g.notice_hide);
    g.notice_hide = lv_timer_create(notice_hide_cb, ms, NULL);
    lv_timer_set_repeat_count(g.notice_hide, 1);
}

/* the last failure, from the state app.c keeps, when it is not the one already up */
static void notice_error(void) {
    if (!app_conn_error_what()[0]) return;
    if (app_conn_error_gen() == g.err_shown) return; /* this one is up, or has had its time */
    notice_show(true, app_conn_error_what(), app_conn_error_why(), NOTICE_ERROR_MS);
    g.err_shown = app_conn_error_gen();
}

/* a newer release: the notice waits until Home is in front and idle (the splash is gone, no dialog,
 * no session, no error holding the slot), so it is seen */
static void notice_wait_cb(lv_timer_t *t) {
    if (lv_obj_has_flag(g.root, LV_OBJ_FLAG_HIDDEN) || app_conn_state() != CONN_IDLE || splash_active() ||
        ui_dialog_active() || g.notice_error)
        return;
    lv_timer_del(t);
    g.notice_wait = NULL;
    if (!app_update_version()[0]) return;
    char title[96];
    snprintf(title, sizeof(title), "Hotaru %s is available", app_update_version());
    notice_show(false, title, HOME_SOURCE_URL, NOTICE_MS);
}

static void update_changed(void) {
    home_settings_refresh(); /* About names the new version too */
    if (!app_update_version()[0] || g.notice_wait) return;
    g.notice_wait = lv_timer_create(notice_wait_cb, NOTICE_WAIT, NULL);
    lv_timer_ready(g.notice_wait);
}

static void build_notice(void) {
    g.notice = ctl_rect(g.root, 400, NOTICE_H, 26, COL_SHEET, LV_OPA_COVER); /* opaque: it hides what it covers */
    lv_obj_set_style_border_width(g.notice, NOTICE_BORDER, 0);
    lv_obj_set_style_border_color(g.notice, lv_color_white(), 0);
    lv_obj_set_style_border_opa(g.notice, LV_OPA_20, 0);
    lv_obj_set_style_shadow_width(g.notice, 50, 0);
    lv_obj_set_style_shadow_opa(g.notice, LV_OPA_40, 0);
    lv_obj_align(g.notice, LV_ALIGN_TOP_RIGHT, -HOME_SAFE_X + SP_L, NOTICE_Y);
    g.notice_logo = ui_logo(g.notice, NOTICE_ICON);
    lv_obj_set_pos(g.notice_logo, NOTICE_SIDE, NOTICE_PAD);
    g.notice_warn = ctl_label(g.notice, FONT_TITLE, COL_DANGER_TEXT, LV_SYMBOL_WARNING);
    lv_obj_set_pos(g.notice_warn, NOTICE_SIDE + 6, NOTICE_PAD + 2);
    lv_obj_add_flag(g.notice_warn, LV_OBJ_FLAG_HIDDEN);
    lv_coord_t x = NOTICE_SIDE + NOTICE_ICON + NOTICE_GAP;
    g.notice_title = ctl_label(g.notice, FONT_BODY, COL_TEXT, "");
    lv_obj_set_pos(g.notice_title, x, NOTICE_PAD - 5);
    g.notice_detail = ctl_label(g.notice, FONT_CAPTION, COL_MUTED, HOME_SOURCE_URL);
    lv_obj_set_pos(g.notice_detail, x, NOTICE_PAD + 27);
    lv_obj_set_style_opa(g.notice, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(g.notice, LV_OBJ_FLAG_HIDDEN);
}

/* ---------- tiles ---------- */

static uint16_t tile_zoom(const tile_t *t, lv_coord_t s) { return t->zooms ? (uint16_t)(256 * s / TILE_F) : 256; }

static tile_t *new_tile(int sec, uint32_t top, uint32_t bottom) {
    tile_t *t = &g.tiles[sec][g.n[sec]++];
    memset(t, 0, sizeof(*t));
    t->tile = ctl_rect(g.row[sec], TILE_S, TILE_S, 30, top, LV_OPA_COVER);
    ctl_grad(t->tile, top, bottom);
    if (config_get()->lab.ui_mode != UI_NORMAL) lv_obj_set_style_bg_grad_dir(t->tile, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_border_width(t->tile, 2, 0);
    lv_obj_set_style_border_color(t->tile, lv_color_white(), 0);
    lv_obj_set_style_border_opa(t->tile, LV_OPA_10, 0);
    ctl_outline(t->tile, 5, 7);
    return t;
}

/* the account's avatar, or its initials, in the tile's corner: a console paired twice is two tiles */
static void tile_owner(tile_t *t, int account) {
    const char *name = account >= 0 ? app_psn_account_name(account) : "";
    if (!name[0]) return;
    lv_obj_t *b = ctl_rect(t->tile, ART_AVATAR_TILE, ART_AVATAR_TILE, LV_RADIUS_CIRCLE, 0, LV_OPA_COVER);
    ctl_grad(b, COL_PSN, COL_PSN_DEEP);
    char ini[3] = { name[0], name[1], 0 };
    for (int i = 0; i < 2; i++)
        if (ini[i] >= 'a' && ini[i] <= 'z') ini[i] = (char)(ini[i] - 'a' + 'A');
    lv_obj_center(ctl_label(b, FONT_SMALL, COL_TEXT, ini));
    lv_obj_align(b, LV_ALIGN_BOTTOM_RIGHT, -10, -10);
    const config_psn_t *p = config_psn_at(account);
    const art_avatar_t *av = p ? art_avatar(p->account_id, ART_AVATAR_TILE) : NULL;
    ctl_grad(b, av ? av->disc_top : COL_PSN, av ? av->disc_bottom : COL_PSN_DEEP);
    ctl_avatar_set(b, av ? av->img : NULL);
}

/* the art is made for the focused size and zooms down with the tile */
static void tile_art(tile_t *t, lv_obj_t *art) {
    t->art = art;
    t->zooms = true;
    lv_obj_center(art);
    lv_img_set_zoom(art, tile_zoom(t, TILE_S));
}

/* An icon is drawn once at the focused tile's size and kept as an image, so it zooms with its
 * tile like the art does: drawn objects would keep their size while the tile grows. */
static const lv_img_dsc_t *icon_image(lv_obj_t *drawn) {
    lv_obj_update_layout(drawn);
    const lv_img_dsc_t *img = lv_snapshot_take(drawn, LV_IMG_CF_TRUE_COLOR_ALPHA);
    lv_obj_del(drawn);
    return img;
}

/* a symbol on a circle, flat or a vertical gradient (top != bottom) */
static const lv_img_dsc_t *icon_circle(uint32_t top, uint32_t bottom, lv_opa_t opa, const char *sym) {
    lv_obj_t *c = ctl_rect(lv_layer_sys(), ICON_D, ICON_D, LV_RADIUS_CIRCLE, top, opa);
    if (top != bottom) ctl_grad(c, top, bottom);
    lv_obj_center(ctl_label(c, FONT_ICON, COL_TEXT, sym));
    return icon_image(c);
}

static void tile_icon(tile_t *t, const lv_img_dsc_t *img) {
    lv_obj_t *o = lv_img_create(t->tile);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    if (img) {
        lv_img_set_src(o, img);
        lv_img_set_pivot(o, (lv_coord_t)(img->header.w / 2), (lv_coord_t)(img->header.h / 2));
        lv_img_set_antialias(o, true);
    }
    tile_art(t, o);
}

static void build_console_tiles(void) {
    lv_obj_clean(g.row[HOME_CONSOLES]);
    g.n[HOME_CONSOLES] = 0;
    for (int i = 0; i < app_host_count() && i < MAX_TILES - 1; i++) {
        const app_host_t *h = app_host(i);
        tile_t *t = new_tile(HOME_CONSOLES, h->ps5 ? TILE_PS5 : TILE_PS4, TILE_LOW);
        tile_art(t, art_box(t->tile, art_console(h->ps5), TILE_F * 88 / 100, TILE_F * 80 / 100));
        tile_owner(t, h->account);
        if (h->psn && !h->lan) { /* reached through PSN only: a small badge */
            lv_obj_t *b = ctl_rect(t->tile, LV_SIZE_CONTENT, 30, LV_RADIUS_CIRCLE, COL_SHADE, LV_OPA_50);
            lv_obj_set_style_pad_hor(b, 10, 0);
            lv_obj_center(ctl_label(b, FONT_SMALL, COL_TEXT, "PSN"));
            lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -12, 12);
        }
    }
    tile_t *add = new_tile(HOME_CONSOLES, TILE_ADD, TILE_ADD_LOW);
    lv_obj_set_style_bg_opa(add->tile, LV_OPA_40, 0);
    lv_obj_set_style_border_width(add->tile, 3, 0);
    lv_obj_set_style_border_opa(add->tile, LV_OPA_30, 0);
    static const lv_img_dsc_t *plus; /* the row is rebuilt with every console change: drawn once */
    if (!plus) plus = icon_image(ctl_label(lv_layer_sys(), FONT_ICON, COL_TEXT, LV_SYMBOL_PLUS));
    tile_icon(add, plus);
}

static void build_settings_tiles(void) {
    _Static_assert(SET__N <= MAX_TILES, "Settings must fit in the Home tile row");
    static const char *const sym[SET__N] = { LV_SYMBOL_VIDEO, "", "", LV_SYMBOL_LIST, "" };
    for (int i = 0; i < SET__N; i++) {
        uint32_t tint = home_settings_tint(i);
        tile_t *t = new_tile(HOME_SETTINGS, tint + SET_LIFT, TILE_SET_LOW);
        if (i == SET_PAD) {
            tile_art(t, art_create(t->tile, art_pad(input_pad_kind()), TILE_F * 56 / 100));
        } else if (i == SET_ACCOUNT) {
            tile_icon(t, icon_circle(COL_PSN, COL_PSN_DEEP, LV_OPA_COVER, LV_SYMBOL_WIFI));
        } else if (i == SET_ABOUT) {
            tile_icon(t, icon_image(ui_logo(lv_layer_sys(), LOGO_D)));
        } else if (i == SET_LAB) {
            lv_obj_t *c = ctl_rect(lv_layer_sys(), ICON_D, ICON_D, LV_RADIUS_CIRCLE, COL_FROST, LV_OPA_10);
            /* Three mixer sliders, drawn once into the tile snapshot. */
            static const int offsets[] = { -18, 18, -6 };
            for (int j = 0; j < 3; j++) {
                lv_coord_t y = (j - 1) * 30;
                lv_obj_t *rail = ctl_rect(c, 86, 6, LV_RADIUS_CIRCLE, COL_FROST, LV_OPA_80);
                lv_obj_align(rail, LV_ALIGN_CENTER, 0, y);
                lv_obj_t *knob = ctl_rect(c, 20, 20, LV_RADIUS_CIRCLE, COL_PSN_HI, LV_OPA_COVER);
                lv_obj_align(knob, LV_ALIGN_CENTER, offsets[j], y);
            }
            tile_icon(t, icon_image(c));
        } else {
            tile_icon(t, icon_circle(COL_FROST, COL_FROST, LV_OPA_20, sym[i]));
        }
    }
}

static uint32_t row_move_ms(int sec) {
    if (config_get()->lab.ui_mode == UI_MINIMAL) return 0;
    if (config_get()->lab.ui_mode == UI_LITE) return 100;
    return sec == HOME_SETTINGS ? SETTINGS_MOVE_MS : MOVE_MS;
}

static void layout_row(int sec, uint32_t ms) {
    int f = g.focus[sec];
    for (int i = 0; i < g.n[sec]; i++) {
        tile_t *t = &g.tiles[sec][i];
        lv_coord_t s = i == f ? TILE_F : TILE_S, x;
        if (i < f) x = HOME_SAFE_X - (f - i) * (TILE_S + TILE_GAP);
        else if (i == f) x = HOME_SAFE_X;
        else x = HOME_SAFE_X + TILE_F + TILE_GAP + NAME_W + (i - f - 1) * (TILE_S + TILE_GAP);
        motion_to(t->tile, MO_X, x, ms, 0, NULL);
        motion_to(t->tile, MO_W, s, ms, 0, NULL);
        motion_to(t->tile, MO_H, s, ms, 0, NULL);
        lv_opa_t opa = i == f - 1 ? PEEK_OPA : i < f ? LV_OPA_TRANSP : LV_OPA_COVER;
        motion_to(t->tile, MO_OPA, opa, ms * 2 / 3, 0, NULL);
        if (t->zooms) motion_to(t->art, MO_ZOOM, tile_zoom(t, s), ms, 0, NULL);
        bool ring = i == f && g.zone == HOME_ROW && g.sec == sec;
        motion_to(t->tile, MO_OUTLINE_OPA, ring ? LV_OPA_COVER : LV_OPA_TRANSP,
                  config_get()->lab.ui_mode == UI_NORMAL ? 160 : 0, 0, NULL);
    }
}

/* ---------- hero ---------- */

static void route_text(void) {
    const app_host_t *h = focused_host();
    lv_label_set_text(g.route_lbl,
                      h && h->route == ROUTE_PSN ? "Over PSN   " LV_SYMBOL_DOWN : "Local network   " LV_SYMBOL_DOWN);
    fit_width(g.btn[HOME_ACT_ROUTE], g.route_lbl, SP_2XL);
}

/* the dot and the line under the name: what discovery knows, else how it is paired */
static void hero_state(const app_host_t *h) {
    char buf[160];
    uint32_t col = COL_INFO;
    const char *blocked = app_stream_blocked();
    if (blocked[0]) { /* the TV cannot stream at all: that outranks what discovery knows */
        lv_label_set_text(g.h_meta, blocked);
        lv_obj_set_style_bg_color(g.h_dot, C(COL_ERR), 0);
        lv_obj_set_style_shadow_color(g.h_dot, C(COL_ERR), 0);
        return;
    }
    switch (h->state) {
        case HOST_READY:
            col = COL_OK;
            if (h->running[0]) snprintf(buf, sizeof(buf), "Ready, playing %s", h->running);
            else snprintf(buf, sizeof(buf), "Ready on this network");
            break;
        case HOST_STANDBY:
            col = COL_WARN;
            snprintf(buf, sizeof(buf), "In rest mode: Start Remote Play wakes it up");
            break;
        case HOST_OFFLINE:
            col = COL_MUTED;
            snprintf(buf, sizeof(buf), "%s",
                     h->psn ? "Not on this network: plays over PSN" : "Not found on this network");
            break;
        case HOST_UNKNOWN:
            snprintf(buf, sizeof(buf), "%s",
                     h->lan && h->psn ? "Paired with a PIN, also on your PSN account"
                     : h->lan         ? "Paired with a PIN on this network"
                                      : "On your PSN account: plays over the internet");
            break;
    }
    const lab_settings_t *lab = &config_get()->lab;
    switch (lab->core ? LAB_LAN_ONLY : lab->route) {
        case LAB_LAN_ONLY:
            if (!h->lan && lab->core) snprintf(buf, sizeof(buf), "Pair by PIN or select Lab X in Settings > Lab");
            else if (!h->lan) snprintf(buf, sizeof(buf), "LAN only needs a PIN pairing");
            else if (h->state == HOST_OFFLINE) snprintf(buf, sizeof(buf), "LAN only " BULLET " Console not found");
            break;
        case LAB_PREFER_LAN:
            if (!h->lan) snprintf(buf, sizeof(buf), "No PIN pairing. Confirm before using PSN.");
            else if (h->state == HOST_OFFLINE) snprintf(buf, sizeof(buf), "Not found. Will try LAN first.");
            break;
        case LAB_PSN_ONLY:
            snprintf(buf, sizeof(buf), "%s",
                     h->psn ? "Connect through the PSN account" : "Link this console to PSN first");
            break;
    }
    lv_label_set_text(g.h_meta, buf);
    lv_obj_set_style_bg_color(g.h_dot, C(col), 0);
    lv_obj_set_style_shadow_color(g.h_dot, C(col), 0);
}

static void hero_set(bool anim) {
    anim = anim && config_get()->lab.ui_mode == UI_NORMAL;
    const app_host_t *h = on_add_tile() ? NULL : focused_host();
    if (h) {
        if (h->lan && h->psn)
            lv_label_set_text_fmt(g.h_over, "PLAYSTATION %s   " LV_SYMBOL_BULLET "   %s   " LV_SYMBOL_BULLET "   PSN",
                                  h->ps5 ? "5" : "4", h->addr);
        else
            lv_label_set_text_fmt(g.h_over, "PLAYSTATION %s   " LV_SYMBOL_BULLET "   %s", h->ps5 ? "5" : "4",
                                  h->lan ? h->addr : "VIA PSN");
        const lab_settings_t *lab = &config_get()->lab;
        int route = lab->route;
        if (lab->core) lv_label_set_text(g.h_over, "CORE #54" BULLET "LAN ONLY" BULLET "SETTINGS > LAB");
        else if (route != LAB_AUTO)
            lv_label_set_text_fmt(g.h_over, "PLAYSTATION %s" BULLET "%s" BULLET "SETTINGS > LAB", h->ps5 ? "5" : "4",
                                  route == LAB_LAN_ONLY     ? "LAN ONLY"
                                  : route == LAB_PREFER_LAN ? "PREFER LAN"
                                                            : "PSN ONLY");
        lv_label_set_text(g.h_title, h->name);
        hero_state(h);
        lv_obj_clear_flag(g.h_dot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_x(g.h_meta, 30);
        lv_obj_clear_flag(g.actions, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g.cards, LV_OBJ_FLAG_HIDDEN);
        if (!lab->core && route == LAB_AUTO && h->lan && h->psn)
            lv_obj_clear_flag(g.btn[HOME_ACT_ROUTE], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(g.btn[HOME_ACT_ROUTE], LV_OBJ_FLAG_HIDDEN);
        route_text();
    } else { /* the tile itself opens Add a console; the stream settings belong to a console */
        lv_label_set_text(g.h_over, "NEW CONSOLE");
        lv_label_set_text(g.h_title, "Add a console");
        lv_label_set_text(g.h_meta, config_get()->lab.core ? "Pair with a PIN for Core #54. Use Lab X for PSN."
                                                           : "Pair a PS5 or PS4 with its PIN, or sign in to PSN");
        lv_obj_add_flag(g.h_dot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_x(g.h_meta, 0);
        lv_obj_add_flag(g.actions, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g.cards, LV_OBJ_FLAG_HIDDEN);
    }
    uint32_t ms = anim ? 420 : 0, tint = host_tint(h);
    motion_color(g.bg, LV_STYLE_BG_COLOR, config_get()->lab.ui_mode == UI_NORMAL ? tint : COL_TINT_NEUTRAL, ms);
    motion_color(g.glow, LV_STYLE_IMG_RECOLOR, tint + GLOW_LIFT, ms);
    if (anim) {
        motion_from(g.h_text, MO_TX, 36, 0, 360, 0, NULL);
        motion_from(g.h_text, MO_OPA, 0, 255, 300, 0, NULL);
    }
    /* key art: the console slides in from the right, the others fade away */
    int shown = !h ? KEY_ART_UNKNOWN : h->ps5 ? KEY_ART_PS5 : KEY_ART_PS4;
    for (int i = 0; i < KEY_ART__N; i++) {
        if (i != shown) {
            motion_to(g.art[i], MO_IMG_OPA, LV_OPA_TRANSP, anim ? 160 : 0, 0, NULL);
            continue;
        }
        if (anim) {
            motion_from(g.art[i], MO_TX, 70, 0, 520, 0, NULL);
            motion_from(g.art[i], MO_IMG_OPA, 0, 255, 420, 0, NULL);
        } else {
            motion_set(g.art[i], MO_IMG_OPA, LV_OPA_COVER);
        }
    }
}

static lv_obj_t *quick_card(int i, const char *title) {
    lv_obj_t *c = ctl_rect(g.cards, QCARD_W, QCARD_H, 26, COL_FROST, LV_OPA_10);
    lv_obj_set_pos(c, i * (QCARD_W + 28), 0);
    lv_obj_set_style_border_width(c, 2, 0);
    lv_obj_set_style_border_color(c, lv_color_white(), 0);
    lv_obj_set_style_border_opa(c, LV_OPA_10, 0);
    ctl_outline(c, 5, 6);
    lv_obj_t *ic = ctl_rect(c, 72, 72, 20, COL_ACCENT, LV_OPA_COVER);
    ctl_grad(ic, COL_ACCENT_HI, COL_ACCENT_DEEP);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 24, 0);
    if (i == CARD_PAD) g.card_pad_box = ic;
    else lv_obj_center(ctl_label(ic, FONT_TITLE, COL_TEXT, i == CARD_QUALITY ? LV_SYMBOL_VIDEO : LV_SYMBOL_LOOP));
    lv_obj_t *t = ctl_label(c, FONT_CAPTION, COL_MUTED, title);
    lv_obj_set_pos(t, 120, 30);
    g.card_val[i] = ctl_label(c, FONT_HEADING, COL_TEXT, "");
    lv_obj_set_pos(g.card_val[i], 120, 60);
    lv_obj_set_width(g.card_val[i], QCARD_W - 136);
    lv_label_set_long_mode(g.card_val[i], LV_LABEL_LONG_DOT);
    if (i == CARD_PAD) { /* the controller's battery, when it reports one */
        g.card_pad_batt = ctl_label(c, FONT_CAPTION, COL_MUTED, "");
        lv_obj_set_pos(g.card_pad_batt, 120, QCARD_SUB_Y);
        lv_obj_add_flag(g.card_pad_batt, LV_OBJ_FLAG_HIDDEN);
    }
    return c;
}

static void cards_refresh(void) {
    const stream_settings_t *s = &config_get()->stream;
    lv_label_set_text_fmt(g.card_val[CARD_QUALITY], "%dp" BULLET "%d fps", s->height, s->fps);
    if (config_get()->lab.adaptive) lv_label_set_text(g.card_val[CARD_SMOOTH], "Auto");
    else if (s->smooth_ms) lv_label_set_text_fmt(g.card_val[CARD_SMOOTH], "%d ms", s->smooth_ms);
    else lv_label_set_text(g.card_val[CARD_SMOOTH], "Off");
    pad_state_t st = input_pad_state();
    lv_label_set_text(g.card_val[CARD_PAD], st == PAD_ONLINE ? input_pad_title() : "No controller");
    int pct = 0;
    if (st == PAD_ONLINE && input_pad_battery(&pct)) {
        lv_label_set_text_fmt(g.card_pad_batt, "Battery %d%%", pct);
        uint32_t col = pct <= BATT_CRIT ? COL_ERR : pct <= BATT_LOW ? COL_WARN : COL_MUTED;
        lv_obj_set_style_text_color(g.card_pad_batt, C(col), 0);
        lv_obj_clear_flag(g.card_pad_batt, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g.card_pad_batt, LV_OBJ_FLAG_HIDDEN);
    }
}

static void build_hero(void) {
    g.glow = ctl_glow(g.root, COL_TINT_NEUTRAL, LV_OPA_60);
    lv_obj_set_pos(g.glow, ART_CX - CTL_GLOW_D / 2, ART_CY - CTL_GLOW_D / 2);
    /* each stands on the floor line, its contact shadow below it */
    static const struct {
        art_id_t id;
        float floor;
    } key[KEY_ART__N] = {
        [KEY_ART_PS4] = { ART_PS4, ART_PS4_FLOOR },
        [KEY_ART_PS5] = { ART_PS5, ART_PS5_FLOOR },
        [KEY_ART_UNKNOWN] = { ART_UNKNOWN, ART_UNKNOWN_FLOOR },
    };
    for (int i = 0; i < KEY_ART__N; i++) {
        g.art[i] = art_box(g.root, key[i].id, ART_W, ART_H);
        const lv_img_dsc_t *d = lv_img_get_src(g.art[i]);
        if (d) {
            lv_coord_t below = (lv_coord_t)((float)d->header.h * key[i].floor);
            lv_obj_set_pos(g.art[i], ART_CX - (lv_coord_t)d->header.w / 2, FLOOR_Y - (lv_coord_t)d->header.h + below);
        }
        lv_obj_set_style_img_opa(g.art[i], LV_OPA_TRANSP, 0);
    }

    g.hero = ctl_obj(g.root);
    lv_obj_set_size(g.hero, 1300, 540);
    lv_obj_set_pos(g.hero, HOME_SAFE_X, HERO_Y);
    ctl_margin(g.hero, 24); /* a focused button or card reaches past its left edge */
    g.h_text = ctl_obj(g.hero);
    lv_obj_set_size(g.h_text, 1180, 150);
    g.h_over = ctl_label(g.h_text, FONT_SMALL, COL_ACCENT_HI, "");
    lv_obj_set_style_text_letter_space(g.h_over, 3, 0);
    g.h_title = ctl_label(g.h_text, FONT_HERO, COL_TEXT, "");
    lv_obj_set_pos(g.h_title, -2, 26);
    lv_obj_set_width(g.h_title, 1180);
    lv_label_set_long_mode(g.h_title, LV_LABEL_LONG_DOT);
    g.h_dot = ctl_dot(g.h_text, 14, COL_INFO);
    lv_obj_set_pos(g.h_dot, 2, 108);
    g.h_meta = ctl_label(g.h_text, FONT_BODY, COL_SUBTLE, "");
    lv_obj_set_pos(g.h_meta, 30, 100);

    g.actions = ctl_row(g.hero, SP_XL);
    lv_obj_set_pos(g.actions, 0, 176);
    g.btn[HOME_ACT_PLAY] = button(g.actions, 480, 100);
    lv_obj_t *pr = ctl_row(g.btn[HOME_ACT_PLAY], SP_L);
    lv_obj_center(pr);
    lv_obj_t *play_icon = lv_label_create(pr);
    lv_label_set_text(play_icon, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_font(play_icon, FONT_TITLE, 0);
    lv_obj_t *play_lbl = lv_label_create(pr);
    lv_label_set_text(play_lbl, "Start Remote Play");
    lv_obj_set_style_text_font(play_lbl, FONT_HEADING, 0);
    g.btn[HOME_ACT_ROUTE] = button(g.actions, 300, 100);
    g.route_lbl = lv_label_create(g.btn[HOME_ACT_ROUTE]);
    lv_obj_set_style_text_font(g.route_lbl, FONT_BODY, 0);
    lv_obj_center(g.route_lbl);
    g.btn[HOME_ACT_OPTIONS] = button(g.actions, 100, 100);
    lv_obj_t *dots = lv_label_create(g.btn[HOME_ACT_OPTIONS]);
    lv_label_set_text(dots, LV_SYMBOL_BULLET LV_SYMBOL_BULLET LV_SYMBOL_BULLET);
    lv_obj_set_style_text_font(dots, FONT_TITLE, 0);
    lv_obj_set_style_text_letter_space(dots, 4, 0);
    lv_obj_center(dots);

    g.cards = ctl_obj(g.hero);
    lv_obj_set_size(g.cards, 1300, QCARD_H);
    lv_obj_set_pos(g.cards, 0, 334);
    g.card[CARD_QUALITY] = quick_card(CARD_QUALITY, "Stream quality");
    g.card[CARD_SMOOTH] = quick_card(CARD_SMOOTH, "Smooth playback");
    g.card[CARD_PAD] = quick_card(CARD_PAD, "Controller");
}

/* ---------- top bar, connecting screen, toast ---------- */

static void clock_cb(lv_timer_t *t) {
    (void)t;
    time_t now = time(NULL);
    struct tm tm;
    char clock[6];
    if (localtime_r(&now, &tm) && strftime(clock, sizeof(clock), "%H:%M", &tm)) set_text(g.clock, clock);
}

static void build_topbar(void) {
    lv_obj_t *tabs = ctl_row(g.root, SP_S);
    lv_obj_set_pos(tabs, HOME_SAFE_X - 26, HOME_SAFE_Y - 8);
    static const char *const names[SEC__N] = { "Consoles", "Settings" };
    for (int s = 0; s < SEC__N; s++) {
        g.tabs[s] = ctl_obj(tabs);
        lv_obj_set_size(g.tabs[s], LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_hor(g.tabs[s], 26, 0);
        lv_obj_set_style_pad_ver(g.tabs[s], 10, 0);
        lv_obj_set_style_radius(g.tabs[s], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(g.tabs[s], lv_color_white(), 0);
        lv_obj_set_style_text_color(g.tabs[s], C(s ? COL_DIM : COL_TEXT), 0);
        lv_obj_t *l = lv_label_create(g.tabs[s]);
        lv_label_set_text(l, names[s]);
        lv_obj_set_style_text_font(l, FONT_TITLE, 0);
    }
    lv_obj_t *right = ctl_row(g.root, SP_XL);
    lv_obj_align(right, LV_ALIGN_TOP_RIGHT, -HOME_SAFE_X, HOME_SAFE_Y - 4);
    g.pad_box = ctl_obj(right);
    lv_obj_set_size(g.pad_box, 82, 50);
    g.pad_dot = ctl_dot(g.pad_box, 12, COL_DIM);
    lv_obj_align(g.pad_dot, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    g.avatar = ctl_rect(right, ART_AVATAR_TOPBAR, ART_AVATAR_TOPBAR, LV_RADIUS_CIRCLE, 0, LV_OPA_COVER);
    ctl_grad(g.avatar, COL_PSN, COL_PSN_DEEP);
    g.avatar_lbl = ctl_label(g.avatar, FONT_CAPTION, COL_TEXT, "");
    lv_obj_center(g.avatar_lbl);
    g.clock = ctl_label(right, FONT_TITLE, COL_TEXT, "");
    clock_cb(NULL);
    g.clock_timer = lv_timer_create(clock_cb, 10000, NULL);

    g.hints = ctl_hints(g.root);
    lv_obj_align(g.hints, LV_ALIGN_BOTTOM_RIGHT, -HOME_SAFE_X, -HOME_SAFE_Y + 14);
    ctl_hint(g.hints, PS_CROSS, "Select");
    ctl_hint(g.hints, PS_CIRCLE, "Back");
}

static void topbar_refresh(void) {
    /* the account of the console in focus, so the avatar says who the next stream would be */
    const app_host_t *h = app_host(app_selected());
    int account = h && h->account >= 0 ? h->account : config_psn_count() ? 0 : -1;
    const char *name = account >= 0 ? app_psn_account_name(account) : "";
    if (name[0]) {
        char ini[3] = { name[0], name[1], 0 };
        for (int i = 0; i < 2; i++)
            if (ini[i] >= 'a' && ini[i] <= 'z') ini[i] = (char)(ini[i] - 'a' + 'A');
        lv_label_set_text(g.avatar_lbl, ini);
        lv_obj_clear_flag(g.avatar, LV_OBJ_FLAG_HIDDEN);
        const config_psn_t *p = config_psn_at(account);
        const art_avatar_t *av = p ? art_avatar(p->account_id, ART_AVATAR_TOPBAR) : NULL;
        ctl_grad(g.avatar, av ? av->disc_top : COL_PSN, av ? av->disc_bottom : COL_PSN_DEEP);
        ctl_avatar_set(g.avatar, av ? av->img : NULL);
    } else {
        lv_obj_add_flag(g.avatar, LV_OBJ_FLAG_HIDDEN);
    }
}

static void build_connecting(void) {
    g.conn = ctl_rect(g.root, LV_PCT(100), LV_PCT(100), 0, COL_TINT_NEUTRAL, LV_OPA_COVER);
    ctl_grad(g.conn, COL_TINT_NEUTRAL, COL_BG_BOTTOM);
    lv_obj_set_style_bg_main_stop(g.conn, 0, 0);
    lv_obj_set_style_bg_grad_stop(g.conn, 200, 0);
    lv_obj_add_flag(g.conn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *glow = ctl_glow(g.conn, CONN_GLOW, LV_OPA_50);
    lv_obj_align(glow, LV_ALIGN_CENTER, 0, -110);
    g.conn_art_box = ctl_obj(g.conn);
    lv_obj_set_size(g.conn_art_box, 440, 380);
    lv_obj_align(g.conn_art_box, LV_ALIGN_CENTER, 0, -110);
    g.conn_title = ctl_label(g.conn, FONT_TITLE, COL_TEXT, "");
    lv_obj_align(g.conn_title, LV_ALIGN_CENTER, 0, 140);
    g.conn_bar = ctl_rect(g.conn, 420, 10, LV_RADIUS_CIRCLE, COL_FROST, LV_OPA_10);
    lv_obj_align(g.conn_bar, LV_ALIGN_CENTER, 0, 210);
    lv_obj_t *fill = ctl_rect(g.conn_bar, 0, 10, LV_RADIUS_CIRCLE, COL_ACCENT_HI, LV_OPA_COVER);
    (void)fill;
    g.conn_pct = ctl_label(g.conn, FONT_CAPTION, COL_MUTED, "");
    lv_obj_align(g.conn_pct, LV_ALIGN_CENTER, 0, 250);
    g.conn_hints = ctl_hints(g.conn);
    lv_obj_align(g.conn_hints, LV_ALIGN_BOTTOM_MID, 0, -HOME_SAFE_Y);
}

/* the last screen before the game says how to reach this app's menu from it */
static void connecting_hints(void) {
    lv_obj_clean(g.conn_hints);
    ctl_hint(g.conn_hints, PS_CIRCLE, "Cancel");
    if (app_psn_offer()) {
        ctl_hint_key(g.conn_hints, "Right", "Select PSN");
        ctl_hint(g.conn_hints, PS_CROSS, "Confirm");
        return;
    }
    if (input_pad_state() == PAD_ONLINE) {
        pad_kind_t kind = input_pad_kind();
        ctl_hint_keys(g.conn_hints,
                      kind == PAD_KIND_DS3          ? "Select"
                      : kind == PAD_KIND_DUALSENSE  ? "Create"
                      : kind == PAD_KIND_SWITCH_PRO ? "Capture"
                                                    : "Share",
                      kind == PAD_KIND_DS3          ? "Start"
                      : kind == PAD_KIND_SWITCH_PRO ? "Plus"
                                                    : "Options",
                      "The menu during the game");
    } else {
        ctl_hint_key(g.conn_hints, "Back", "The menu during the game");
    }
}

static void breathe_cb(void *img, int32_t v) { lv_img_set_zoom(img, (uint16_t)v); }

static void conn_hidden_cb(lv_obj_t *o) {
    if (app_conn_state() != CONN_CONNECTING) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

/* the title and the step follow the attempt: a local-network attempt that found nothing goes on
 * over PSN under the same screen */
static void connecting_text(void) {
    const app_host_t *h = app_host(app_selected());
    if (app_psn_offer()) {
        set_text(g.conn_title,
                 app_conn_local_tried() ? "LAN failed. Use PSN this time?" : "No LAN pairing. Use PSN this time?");
        set_text(g.conn_pct, g.psn_selected ? "PSN selected. Press OK to connect or Back to cancel."
                                            : "Cancel selected. Press Right to choose PSN, then OK.");
        return;
    }
    if (app_lan_retry_pending()) {
        set_text(g.conn_title, "Trying the local network again");
        set_text(g.conn_pct, "One more LAN attempt before asking to use PSN if available");
        return;
    }
    int p = app_conn_progress();
    char buf[160];
    if (app_conn_waking()) snprintf(buf, sizeof(buf), "Waking up %s", h ? h->name : "the console");
    else
        snprintf(buf, sizeof(buf), "Connecting to %s%s", h ? h->name : "the console",
                 app_conn_over_psn() ? " over PSN" : "");
    set_text(g.conn_title, buf);
    const char *line = app_conn_waking()        ? "It was in rest mode"
                       : p >= 60                ? "Starting Remote Play"
                       : !app_conn_fallback()   ? "Reaching the console"
                       : app_conn_local_tried() ? "Local connection failed, trying over PSN"
                                                : "Not on this network, trying over PSN";
    snprintf(buf, sizeof(buf), "%s" BULLET "%d%%", line, p);
    set_text(g.conn_pct, buf);
}

static void connecting_refresh(void) {
    conn_state_t s = app_conn_state();
    int p = app_conn_progress();
    lv_obj_t *fill = lv_obj_get_child(g.conn_bar, 0);
    motion_to(fill, MO_W, 420 * p / 100, 300, 0, NULL);
    if (app_psn_offer() != g.psn_offer_shown) {
        g.psn_offer_shown = app_psn_offer();
        g.psn_selected = false;
        if (s == CONN_CONNECTING && g.conn_shown == CONN_CONNECTING) connecting_hints();
    }
    if (s == CONN_CONNECTING) connecting_text();
    if (s == CONN_CONNECTING && g.conn_shown != CONN_CONNECTING) {
        connecting_hints();
        const app_host_t *h = app_host(app_selected());
        uint32_t tint = host_tint(h);
        lv_obj_set_style_bg_color(g.conn, C(tint), 0);
        lv_obj_clean(g.conn_art_box);
        if (h) {
            lv_obj_t *art = art_box(g.conn_art_box, art_console(h->ps5), 420, 360);
            lv_obj_center(art);
            lv_anim_t a; /* the console breathes while it connects */
            lv_anim_init(&a);
            lv_anim_set_var(&a, art);
            lv_anim_set_exec_cb(&a, breathe_cb);
            lv_anim_set_values(&a, 256, 266);
            lv_anim_set_time(&a, 900);
            lv_anim_set_playback_time(&a, 900);
            lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
            lv_anim_start(&a);
        }
        if (ctl_menu_is_open(&g.menu)) ctl_menu_close(&g.menu);
        lv_obj_clear_flag(g.conn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g.conn);
        motion_from(g.conn, MO_OPA, 0, 255, 260, 0, NULL);
    } else if (s != CONN_CONNECTING && g.conn_shown == CONN_CONNECTING) {
        /* Hiding a widget does not stop its infinite LVGL animation. Keep
         * the container's fade, but retire the console image's zoom. */
        lv_obj_t *art = lv_obj_get_child(g.conn_art_box, 0);
        if (art) lv_anim_del(art, breathe_cb);
        if (s == CONN_STREAMING) lv_obj_add_flag(g.conn, LV_OBJ_FLAG_HIDDEN);
        else motion_then(g.conn, MO_OPA, LV_OPA_TRANSP, 300, NULL, conn_hidden_cb);
    }
    if (s != CONN_IDLE) notice_dismiss(); /* an attempt is running: the last failure steps back */
    notice_error();                       /* ... and a new one is said whether the screen came up or not */
    g.conn_shown = s;
}

/* ---------- focus painting ---------- */

static void paint(void) {
    for (int s = 0; s < SEC__N; s++) {
        bool act = s == g.sec, foc = act && g.zone == HOME_TOP;
        motion_to(g.tabs[s], MO_BG_OPA, foc ? LV_OPA_COVER : LV_OPA_TRANSP, 180, 0, NULL);
        motion_color(g.tabs[s], LV_STYLE_TEXT_COLOR, foc ? COL_ON_FROST : act ? COL_TEXT : COL_DIM, 180);
    }
    layout_row(g.sec, row_move_ms(g.sec));
    bool cons = g.sec == HOME_CONSOLES;
    for (int a = 0; a < ACT__N; a++) button_focus(g.btn[a], cons && g.zone == HOME_ACTIONS && g.item == a);
    for (int i = 0; i < CARD__N; i++) {
        bool on = cons && g.zone == HOME_CARDS && g.item == i;
        motion_to(g.card[i], MO_OUTLINE_OPA, on ? LV_OPA_COVER : LV_OPA_TRANSP, 160, 0, NULL);
        motion_to(g.card[i], MO_GROW, on ? 6 : 0, 300, 0, motion_spring);
        motion_to(g.card[i], MO_BG_OPA, on ? LV_OPA_20 : LV_OPA_10, 160, 0, NULL);
    }
    home_settings_focus(g.focus[HOME_SETTINGS], !cons && g.zone == HOME_PANEL ? g.item : -1);
}

/* the name beside the focused tile follows the tile in, once it has mostly landed */
static void ttl_set(bool anim, int dir) {
    int f = g.focus[g.sec];
    if (g.sec == HOME_CONSOLES) {
        const app_host_t *h = app_host(f);
        lv_label_set_text(g.ttl_name, h ? h->name : "Add a console");
        const char *what = !h                 ? "PIN or PSN account"
                           : h->lan && h->psn ? "Local network and PSN"
                           : h->lan           ? "Local network"
                                              : "PSN";
        if (h && h->account >= 0)
            lv_label_set_text_fmt(g.ttl_sub, "%s" BULLET "%s", app_psn_account_name(h->account), what);
        else lv_label_set_text(g.ttl_sub, what);
    } else {
        lv_label_set_text(g.ttl_name, home_settings_name(f));
        lv_label_set_text(g.ttl_sub, home_settings_caption(f));
    }
    if (anim && config_get()->lab.ui_mode != UI_NORMAL) {
        motion_to(g.ttl, MO_TX, 0, row_move_ms(g.sec), 0, NULL);
        motion_to(g.ttl, MO_OPA, LV_OPA_COVER, 0, 0, NULL);
    } else if (anim && g.sec == HOME_SETTINGS) {
        motion_to(g.ttl, MO_TX, 0, SETTINGS_MOVE_MS, 0, NULL);
        motion_from(g.ttl, MO_OPA, 0, LV_OPA_COVER, 90, 60, NULL);
    } else if (anim) {
        motion_from(g.ttl, MO_TX, dir * 48, 0, 320, 150, NULL);
        motion_from(g.ttl, MO_OPA, 0, 255, 260, 150, NULL);
    }
}

/* Tint once. Animating the background invalidates every pixel on every frame. */
static void show_settings(int index) {
    home_settings_show(index);
    motion_color(g.bg, LV_STYLE_BG_COLOR,
                 config_get()->lab.ui_mode == UI_NORMAL ? home_settings_tint(index) : COL_TINT_NEUTRAL, 0);
}

void home_ui_mode_changed(void) {
    int mode = config_get()->lab.ui_mode;
    bool normal = mode == UI_NORMAL;
    lv_obj_set_style_bg_grad_dir(g.bg, mode == UI_MINIMAL ? LV_GRAD_DIR_NONE : LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_shadow_width(g.notice, normal ? 50 : 0, 0);
    lv_obj_set_style_shadow_width(g.pad_dot, normal ? 12 : 0, 0);
    lv_obj_set_style_shadow_width(g.h_dot, normal ? 14 : 0, 0);
    for (int sec = 0; sec < SEC__N; sec++) {
        for (int i = 0; i < g.n[sec]; i++) {
            lv_obj_t *tile = g.tiles[sec][i].tile;
            lv_obj_set_style_bg_grad_dir(tile, normal ? LV_GRAD_DIR_VER : LV_GRAD_DIR_NONE, 0);
            motion_to(tile, MO_TX, 0, 0, 0, NULL);
        }
        layout_row(sec, 0);
    }
    if (g.sec == HOME_SETTINGS)
        motion_color(g.bg, LV_STYLE_BG_COLOR, normal ? home_settings_tint(g.focus[HOME_SETTINGS]) : COL_TINT_NEUTRAL,
                     0);
}

static void section_set(int sec, bool anim) {
    if (ctl_menu_is_open(&g.menu)) ctl_menu_close(&g.menu);
    home_settings_menu_close(); /* the PSN account menu over its panel */
    g.sec = sec;
    for (int s = 0; s < SEC__N; s++) {
        if (s == sec) lv_obj_clear_flag(g.row[s], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(g.row[s], LV_OBJ_FLAG_HIDDEN);
    }
    bool cons = sec == HOME_CONSOLES;
    lv_obj_t *cons_objs[] = { g.hero, g.glow, g.art[KEY_ART_PS4], g.art[KEY_ART_PS5], g.art[KEY_ART_UNKNOWN] };
    for (size_t i = 0; i < sizeof(cons_objs) / sizeof(cons_objs[0]); i++) {
        if (cons && (cons_objs[i] != g.glow || config_get()->lab.ui_mode == UI_NORMAL))
            lv_obj_clear_flag(cons_objs[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(cons_objs[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (anim && cons && config_get()->lab.ui_mode == UI_NORMAL) { /* deal in console tiles */
        for (int i = 0; i < g.n[sec]; i++)
            motion_from(g.tiles[sec][i].tile, MO_TX, 260 + i * 40, 0, 460, (uint32_t)i * 40, NULL);
        motion_from(g.row[sec], MO_OPA, 0, 255, 300, 0, NULL);
    }
    ttl_set(anim, 1);
    if (cons) {
        hero_set(anim);
        home_settings_show(-1);
    } else {
        show_settings(g.focus[HOME_SETTINGS]);
    }
}

/* ---------- menus ---------- */

static void open_menu(int kind) {
    const app_host_t *h = focused_host();
    if (!h) return;
    ctl_menu_item_t items[2];
    int n = 0, sel = 0;
    memset(items, 0, sizeof(items));
    if (kind == MENU_ROUTE) {
        static char lan_detail[96];
        snprintf(lan_detail, sizeof(lan_detail), "PIN pairing" BULLET "%s", h->addr);
        items[n++] = (ctl_menu_item_t){ LV_SYMBOL_HOME, "Local network", lan_detail, h->route == ROUTE_LAN, false };
        items[n++] = (ctl_menu_item_t){ LV_SYMBOL_WIFI, "Over PSN", "Through your PSN account, from anywhere",
                                        h->route == ROUTE_PSN, false };
        sel = h->route == ROUTE_PSN;
    } else {
        if (h->lan)
            items[n++] = (ctl_menu_item_t){ LV_SYMBOL_POWER, "Wake up", "Turn it on from rest mode", false, false };
        items[n++] = (ctl_menu_item_t){ LV_SYMBOL_TRASH, "Forget this console", "Removes its pairing from this TV",
                                        false, true };
    }
    lv_obj_t *anchor = g.btn[kind == MENU_ROUTE ? HOME_ACT_ROUTE : HOME_ACT_OPTIONS];
    lv_obj_update_layout(anchor);
    lv_area_t a;
    lv_obj_get_coords(anchor, &a);
    ctl_menu_open(&g.menu, g.root, &a, false, items, n, sel);
    g.menu_kind = kind;
}

static void forget_prompt(const app_host_t *h, bool retry);

static void forget_confirmed(void *user) {
    (void)user;
    const app_host_t *h = app_host(g.forget_target);
    if (!h || g.forget_target != app_selected() || app_conn_state() != CONN_IDLE) {
        notice_show(true, "Nothing removed", "Check the selected console before choosing Forget again.",
                    NOTICE_ERROR_MS);
        return;
    }
    if (!app_forget()) forget_prompt(h, true);
}

static void forget_prompt(const app_host_t *h, bool retry) {
    char ttl[96], msg[224];
    snprintf(ttl, sizeof(ttl), "Forget %s?", h->name);
    const char *effect =
        h->lan && h->psn ? "remove its PIN pairing and PSN entry from this TV. Add it again to play here."
        : h->lan         ? "remove its pairing keys from this TV. You will need a new PIN to pair again."
                         : "remove it from Home. Use Settings > PSN account > Refresh consoles to add it again.";
    snprintf(msg, sizeof(msg), "%s%s",
             retry ? "This TV could not save the change. Nothing was removed. Retry to "
                   : "Forgetting this console will ",
             effect);
    ui_confirm(ttl, msg, retry ? "Retry" : "Forget", art_console(h->ps5), forget_confirmed, NULL);
}

static void menu_choose(void) {
    const app_host_t *h = focused_host();
    int sel = g.menu.sel, kind = g.menu_kind;
    ctl_menu_close(&g.menu);
    g.menu_kind = MENU_NONE;
    if (!h) return;
    if (kind == MENU_ROUTE) {
        app_set_route(sel == 1 ? ROUTE_PSN : ROUTE_LAN);
        route_text();
        return;
    }
    if (h->lan && sel == 0) {
        app_wake();
        toast(LV_SYMBOL_POWER "   Wake-up sent", COL_TEXT);
        return;
    }
    g.forget_target = g.focus[HOME_CONSOLES];
    forget_prompt(h, false);
}

/* ---------- navigation ---------- */

static void select_console(int i) {
    g.focus[HOME_CONSOLES] = i;
    if (i < app_host_count()) app_select(i);
}

static void play(void) {
    if (on_add_tile()) {
        ui_register_open();
        return;
    }
    app_connect();
    if (app_conn_state() == CONN_IDLE) shake(g.btn[HOME_ACT_PLAY]);
}

static int next_action(int from, int dir) {
    for (int a = from + dir; a >= 0 && a < ACT__N; a += dir)
        if (action_visible(a)) return a;
    return from;
}

static void card_jump(int card) {
    static const int panel[CARD__N] = { SET_STREAM, SET_STREAM, SET_PAD }, row[CARD__N] = { 0, 4, 0 };
    g.focus[HOME_SETTINGS] = panel[card];
    section_set(HOME_SETTINGS, true);
    g.zone = HOME_PANEL;
    g.item = row[card];
}

/* Arrows step one tile at a time. A tap may jump straight to any visible tile. */
static void focus_tile(int index) {
    int old = g.focus[g.sec];
    if (index == old) return;
    if (g.sec == HOME_CONSOLES) select_console(index);
    else g.focus[g.sec] = index;
    ttl_set(true, index > old ? 1 : -1);
    if (g.sec == HOME_CONSOLES) hero_set(true);
    else show_settings(index);
}

static void key_consoles(uint32_t k) {
    int *f = &g.focus[HOME_CONSOLES];
    switch (g.zone) {
        case HOME_ROW:
            if ((k == LV_KEY_LEFT && *f > 0) || (k == LV_KEY_RIGHT && *f < g.n[HOME_CONSOLES] - 1)) {
                focus_tile(*f + (k == LV_KEY_RIGHT ? 1 : -1));
            } else if (k == LV_KEY_UP) {
                g.zone = HOME_TOP;
            } else if (k == LV_KEY_DOWN && !on_add_tile()) {
                g.zone = HOME_ACTIONS;
                g.item = HOME_ACT_PLAY;
            } else if (k == LV_KEY_ENTER) {
                play();
            }
            break;
        case HOME_ACTIONS:
            if (k == LV_KEY_LEFT || k == LV_KEY_RIGHT) g.item = next_action(g.item, k == LV_KEY_RIGHT ? 1 : -1);
            else if (k == LV_KEY_UP) g.zone = HOME_ROW;
            else if (k == LV_KEY_DOWN) {
                g.zone = HOME_CARDS;
                g.item = 0;
            } else if (k == LV_KEY_ENTER) {
                if (g.item == HOME_ACT_PLAY) play();
                else open_menu(g.item == HOME_ACT_ROUTE ? MENU_ROUTE : MENU_OPTIONS);
            }
            break;
        case HOME_CARDS:
            if (k == LV_KEY_LEFT && g.item > 0) g.item--;
            else if (k == LV_KEY_RIGHT && g.item < CARD__N - 1) g.item++;
            else if (k == LV_KEY_UP) {
                g.zone = HOME_ACTIONS;
                g.item = HOME_ACT_PLAY;
            } else if (k == LV_KEY_ENTER) card_jump(g.item);
            break;
        default: break;
    }
}

static void key_settings(uint32_t k) {
    int *f = &g.focus[HOME_SETTINGS];
    switch (g.zone) {
        case HOME_ROW:
            if ((k == LV_KEY_LEFT && *f > 0) || (k == LV_KEY_RIGHT && *f < g.n[HOME_SETTINGS] - 1)) {
                focus_tile(*f + (k == LV_KEY_RIGHT ? 1 : -1));
            } else if (k == LV_KEY_UP) {
                g.zone = HOME_TOP;
            } else if ((k == LV_KEY_DOWN || k == LV_KEY_ENTER) && home_settings_enterable(*f)) {
                g.zone = HOME_PANEL;
                g.item = home_settings_first_row(*f);
            }
            break;
        case HOME_PANEL:
            if (!home_settings_key(*f, &g.item, k)) g.zone = HOME_ROW;
            break;
        default: break;
    }
}

void home_key(uint32_t k) {
    if (app_conn_state() == CONN_CONNECTING) {
        if (k == LV_KEY_ESC) app_disconnect();
        else if (app_psn_offer()) {
            if (k == LV_KEY_LEFT || k == LV_KEY_RIGHT) {
                g.psn_selected = k == LV_KEY_RIGHT;
                connecting_text();
            } else if (k == LV_KEY_ENTER) {
                if (g.psn_selected) app_accept_psn();
                else app_disconnect();
            }
        }
        return;
    }
    if (ctl_menu_is_open(&g.menu)) {
        if (k == LV_KEY_UP || k == LV_KEY_DOWN) ctl_menu_move(&g.menu, k == LV_KEY_DOWN ? 1 : -1);
        else if (k == LV_KEY_ENTER) menu_choose();
        else if (k == LV_KEY_ESC) {
            ctl_menu_close(&g.menu);
            g.menu_kind = MENU_NONE;
        }
        return;
    }
    if (k == LV_KEY_ESC) {
        home_back();
        return;
    }
    if (g.zone == HOME_TOP) {
        if ((k == LV_KEY_LEFT && g.sec > 0) || (k == LV_KEY_RIGHT && g.sec < SEC__N - 1))
            section_set(g.sec + (k == LV_KEY_RIGHT ? 1 : -1), true);
        else if (k == LV_KEY_DOWN || k == LV_KEY_ENTER) g.zone = HOME_ROW;
    } else if (g.sec == HOME_CONSOLES) {
        key_consoles(k);
    } else {
        bool in_panel = g.zone == HOME_PANEL;
        key_settings(k);
        if (in_panel && g.zone == HOME_PANEL) {
            home_settings_focus(g.focus[HOME_SETTINGS], g.item);
            return;
        }
    }
    paint();
}

static void focus_settings_row(int row) {
    if (row < 0) return;
    bool in_panel = g.zone == HOME_PANEL;
    g.zone = HOME_PANEL;
    g.item = row;
    if (in_panel) home_settings_focus(g.focus[HOME_SETTINGS], row);
    else paint();
}

static bool tap_settings(lv_coord_t x, lv_coord_t y) {
    int row = home_settings_tap(g.focus[HOME_SETTINGS], g.zone == HOME_PANEL ? g.item : -1, x, y);
    focus_settings_row(row);
    return row != -1;
}

/* A row can still be sliding after a key press or a previous swipe. Capture the current
 * positions before tracking a new finger. Reveal the tiles parked past the left edge. */
static void drag_row_begin(int sec) {
    for (int i = 0; i < g.n[sec]; ++i) {
        lv_obj_t *tile = g.tiles[sec][i].tile;
        motion_set(tile, MO_X, motion_get(tile, MO_X) + motion_get(tile, MO_TX));
        motion_set(tile, MO_TX, 0);
        motion_set(tile, MO_OPA, LV_OPA_COVER);
    }
    motion_set(g.ttl, MO_TX, 0);
    motion_set(g.ttl, MO_OPA, LV_OPA_COVER);
}

/* Move the whole row, including its title slot. The selection, panel and console do
 * not change until release. At a boundary give the row a little resistance. */
static void drag_row_move(int dx) {
    int f = g.focus[g.sec];
    int limit = (dx > 0 ? f : g.n[g.sec] - 1 - f) * DRAG_STEP;
    bool lab = g.sec == HOME_SETTINGS && f == SET_LAB;
    /* The Lab help card occupies the right end of this row. Keep moving icons out
     * of its text and fade the title into the space beside the last icon. */
    if (lab && dx > 0) limit = LV_MIN(limit, NAME_W);
    int distance = LV_ABS(dx);
    if (distance > limit) distance = limit + LV_MIN(DRAG_EDGE, (distance - limit) / 3);
    lv_coord_t offset = (lv_coord_t)(dx > 0 ? distance : -distance);
    for (int i = 0; i < g.n[g.sec]; ++i) lv_obj_set_style_translate_x(g.tiles[g.sec][i].tile, offset, 0);
    lv_obj_set_style_translate_x(g.ttl, offset, 0);
    if (lab) lv_obj_set_style_opa(g.ttl, LV_CLAMP(0, LV_OPA_COVER - offset * LV_OPA_COVER / TILE_S, LV_OPA_COVER), 0);
}

static void drag_row_end(int sec, int dx, bool cancel) {
    uint32_t ms = row_move_ms(sec);
    for (int i = 0; i < g.n[sec]; ++i) motion_to(g.tiles[sec][i].tile, MO_TX, 0, ms, 0, NULL);
    if (g.sec == sec) {
        motion_to(g.ttl, MO_TX, 0, ms, 0, NULL);
        motion_to(g.ttl, MO_OPA, LV_OPA_COVER, ms, 0, NULL);
    }
    if (cancel || g.sec != sec || LV_ABS(dx) < DRAG_FIRST) {
        layout_row(sec, ms);
        return;
    }
    int count = 1 + (LV_ABS(dx) - DRAG_FIRST) / DRAG_STEP;
    int target = g.focus[sec] + (dx < 0 ? count : -count);
    g.zone = HOME_ROW;
    focus_tile(LV_CLAMP(0, target, g.n[sec] - 1));
    paint();
}

void home_drag(lv_coord_t x0, lv_coord_t y0, lv_coord_t x, lv_coord_t y, int *steps, bool finish, bool cancel) {
    if (!g.root || !steps) return;
    bool blocked = lv_obj_has_flag(g.root, LV_OBJ_FLAG_HIDDEN) || splash_active() || ui_dialog_active() ||
                   ui_register_active() || home_connecting() || app_conn_state() != CONN_IDLE ||
                   home_settings_menu_open() || ctl_menu_is_open(&g.menu);
    /* Use the press location throughout. A diagonal swipe ending on a slider must never edit it. */
    if (y0 >= HOME_PANEL_Y) {
        if (g.sec != HOME_SETTINGS || (blocked && !*steps)) return;
        int row = home_settings_drag(g.focus[HOME_SETTINGS], x0, y0, x, y, steps, finish || blocked, cancel || blocked);
        if (!blocked && !cancel && row >= 0 && (g.zone != HOME_PANEL || g.item != row)) focus_settings_row(row);
        return;
    }

    /* Zero = undecided, -1 = ignored until release, otherwise the captured section plus one. */
    if (*steps < 0) return;
    int dx = (int)x - x0, dy = (int)y - y0;
    if (!*steps) {
        if (cancel || blocked || !ui_tap_hit(g.row[g.sec], x0, y0) || LV_ABS(dy) * 2 > LV_ABS(dx) * 3) {
            *steps = -1;
            return;
        }
        if (!dx || LV_ABS(dx) * 2 < LV_ABS(dy) * 3) return;
        *steps = g.sec + 1;
        drag_row_begin(g.sec);
    }
    if (cancel || blocked || finish || *steps != g.sec + 1) {
        drag_row_end(*steps - 1, dx, cancel || blocked);
        *steps = -1;
    } else drag_row_move(dx);
}

static bool tap_connecting(lv_coord_t x, lv_coord_t y) {
    /* Hints are rebuilt on each transition. Only the current offer can accept a PSN switch. */
    if (ui_tap_hit(lv_obj_get_child(g.conn_hints, 0), x, y)) home_key(LV_KEY_ESC);
    else if (!app_psn_offer()) return false;
    else if (ui_tap_hit(lv_obj_get_child(g.conn_hints, 1), x, y)) home_key(LV_KEY_RIGHT);
    else if (ui_tap_hit(lv_obj_get_child(g.conn_hints, 2), x, y)) home_key(LV_KEY_ENTER);
    else return false;
    return true;
}

bool home_tap(lv_coord_t x, lv_coord_t y) {
    if (!g.root || lv_obj_has_flag(g.root, LV_OBJ_FLAG_HIDDEN) || splash_active() || ui_dialog_active() ||
        ui_register_active())
        return false;
    lv_obj_update_layout(g.root);
    /* Never pass a tap through the connecting screen, even as it fades out. */
    if (home_connecting()) return app_conn_state() == CONN_CONNECTING && tap_connecting(x, y);
    if (app_conn_state() != CONN_IDLE) return false;
    if (home_settings_menu_open()) return tap_settings(x, y);
    if (ctl_menu_is_open(&g.menu)) {
        for (int i = 0; i < g.menu.n; i++) {
            if (!ui_tap_hit(g.menu.rows[i], x, y)) continue;
            ctl_menu_move(&g.menu, i - g.menu.sel);
            menu_choose(); /* Forget still opens the confirmation dialog */
            return true;
        }
        return !ui_tap_hit(g.menu.card, x, y) && home_back();
    }
    if (ui_tap_hit(lv_obj_get_child(g.hints, 1), x, y)) return home_back();
    for (int s = 0; s < SEC__N; s++) {
        if (!ui_tap_hit(g.tabs[s], x, y)) continue;
        g.zone = HOME_ROW;
        if (g.sec != s) section_set(s, true);
        paint();
        return true;
    }
    /* Later tiles paint above earlier tiles while the row moves. Include the left-edge peek. */
    for (int i = g.n[g.sec] - 1; i >= 0 && i >= g.focus[g.sec] - 1; i--) {
        if (!ui_tap_hit(g.tiles[g.sec][i].tile, x, y)) continue;
        g.zone = HOME_ROW;
        focus_tile(i);
        paint();
        if (g.sec == HOME_CONSOLES && on_add_tile()) ui_register_open();
        return true;
    }
    if (g.sec == HOME_SETTINGS) return tap_settings(x, y);
    if (on_add_tile()) return false;
    for (int i = 0; i < ACT__N; i++) {
        if (!ui_tap_hit(g.btn[i], x, y)) continue;
        g.zone = HOME_ACTIONS;
        g.item = i;
        home_key(LV_KEY_ENTER);
        return true;
    }
    for (int i = 0; i < CARD__N; i++) {
        if (!ui_tap_hit(g.card[i], x, y)) continue;
        card_jump(i); /* navigate only, never change the setting with this tap */
        paint();
        return true;
    }
    return false;
}

bool home_back(void) {
    if (app_conn_state() == CONN_CONNECTING) {
        app_disconnect();
        return true;
    }
    if (ctl_menu_is_open(&g.menu)) {
        ctl_menu_close(&g.menu);
        g.menu_kind = MENU_NONE;
        return true;
    }
    if (home_settings_menu_open()) { /* the PSN account menu over its panel */
        home_settings_menu_close();
        return true;
    }
    bool used = true;
    switch (g.zone) {
        case HOME_TOP: g.zone = HOME_ROW; break;
        case HOME_PANEL: g.zone = HOME_ROW; break;
        case HOME_CARDS:
            g.zone = HOME_ACTIONS;
            g.item = HOME_ACT_PLAY;
            break;
        case HOME_ACTIONS: g.zone = HOME_ROW; break;
        case HOME_ROW:
            if (g.sec == HOME_SETTINGS) section_set(HOME_CONSOLES, true);
            else used = false; /* the top level: the remote's Back may exit */
            break;
    }
    paint();
    return used;
}

void home_settings_panel_rebuilt(int panel) {
    if (g.sec != HOME_SETTINGS || g.zone != HOME_PANEL || g.focus[HOME_SETTINGS] != panel) return;
    g.item = home_settings_first_row(panel);
    if (g.item < 0) { /* nothing left to focus */
        g.zone = HOME_ROW;
        g.item = 0;
    }
    paint();
}

void home_section_step(int dir) {
    int s = g.sec + (dir > 0 ? 1 : -1);
    if (s < 0 || s >= SEC__N || app_conn_state() == CONN_CONNECTING) return;
    section_set(s, true);
    g.zone = HOME_ROW;
    paint();
}

/* ---------- app state ---------- */

static void hosts_changed(void) {
    if (ctl_menu_is_open(&g.menu)) ctl_menu_close(&g.menu);
    build_console_tiles();
    int sel = app_selected();
    g.focus[HOME_CONSOLES] = sel >= 0 ? sel : 0;
    if (g.focus[HOME_CONSOLES] >= g.n[HOME_CONSOLES]) g.focus[HOME_CONSOLES] = g.n[HOME_CONSOLES] - 1;
    if (g.sec == HOME_CONSOLES && (g.zone == HOME_ACTIONS || g.zone == HOME_CARDS) && on_add_tile()) g.zone = HOME_ROW;
    layout_row(HOME_CONSOLES, 0);
    if (g.sec == HOME_CONSOLES) {
        ttl_set(false, 1);
        hero_set(false);
    }
    paint();
}

void home_app_changed(app_change_t what) {
    /* The benchmark owns its progress strip. Do not build another connection
     * screen behind it on every reconnect. The session and input hooks still run. */
    if ((what == APP_CHANGED_CONN || what == APP_CHANGED_PROGRESS) && app_bench_running()) return;
    if (what == APP_CHANGED_HOSTS || what == APP_CHANGED_HOST) g.forget_target = -1;
    switch (what) {
        case APP_CHANGED_HOSTS: hosts_changed(); break;
        case APP_CHANGED_HOST:
            topbar_refresh();
            if (g.sec == HOME_CONSOLES && app_selected() >= 0 && app_selected() != g.focus[HOME_CONSOLES]) {
                g.focus[HOME_CONSOLES] = app_selected();
                ttl_set(false, 1);
                hero_set(false);
                paint();
            } else if (g.sec == HOME_CONSOLES) {
                route_text();
                ttl_set(false, 1);
            }
            break;
        case APP_CHANGED_CONN:
            /* a refusal can be a TV-wide condition, which the hero line shows in place of discovery */
            if (g.sec == HOME_CONSOLES && !on_add_tile() && focused_host()) hero_state(focused_host());
            connecting_refresh();
            /* home_show refreshes once when the menu becomes visible again. */
            if (app_conn_state() != CONN_STREAMING && !lv_obj_has_flag(g.root, LV_OBJ_FLAG_HIDDEN))
                home_settings_refresh();
            break;
        case APP_CHANGED_PROGRESS: connecting_refresh(); break;
        case APP_CHANGED_SETTINGS:
            if (app_settings_unsaved())
                toast("Settings could not be saved. Try again before quitting.", COL_DANGER_TEXT);
            else home_settings_lab_changed();
            break;
        case APP_CHANGED_REG:
            topbar_refresh();
            home_settings_refresh();
            break;
        case APP_CHANGED_STATE:
            if (g.sec == HOME_CONSOLES && !on_add_tile() && focused_host()) hero_state(focused_host());
            break;
        case APP_CHANGED_UPDATE: update_changed(); break;
        case APP_CHANGED_AVATAR:
            hosts_changed();
            topbar_refresh();
            home_settings_refresh();
            break;
        case APP_CHANGED_PIN: break;
    }
}

void home_caption_changed(void) {
    if (g.sec == HOME_SETTINGS) set_text(g.ttl_sub, home_settings_caption(g.focus[HOME_SETTINGS]));
}

void home_values_changed(void) {
    cards_refresh();
    home_caption_changed();
}

void home_set_pad(pad_state_t state) {
    static const uint32_t col[] = { COL_DIM, COL_OK, COL_ERR };
    lv_obj_set_style_bg_color(g.pad_dot, C(col[state]), 0);
    lv_obj_set_style_shadow_color(g.pad_dot, C(col[state]), 0);
    art_id_t id = art_pad(input_pad_kind());
    if (id != g.pad_art) { /* a DualSense, DualShock 3 or DualShock 4: the drawings follow */
        g.pad_art = id;
        if (g.pad_img) lv_obj_del(g.pad_img);
        g.pad_img = art_create(g.pad_box, id, 44);
        lv_obj_center(g.pad_img);
        lv_obj_move_foreground(g.pad_dot);
        lv_obj_clean(g.card_pad_box);
        lv_obj_center(art_create(g.card_pad_box, id, 40));
        tile_t *t = &g.tiles[HOME_SETTINGS][SET_PAD];
        lv_obj_del(t->art);
        tile_art(t, art_create(t->tile, id, TILE_F * 56 / 100));
        layout_row(HOME_SETTINGS, 0);
    }
    cards_refresh();
    home_settings_refresh();
    if (g.sec == HOME_SETTINGS) ttl_set(false, 1);
}

void home_show(bool on, bool fade) {
    if (on == !lv_obj_has_flag(g.root, LV_OBJ_FLAG_HIDDEN)) return;
    if (on) {
        clock_cb(NULL);
        lv_timer_reset(g.clock_timer);
        lv_timer_resume(g.clock_timer);
        lv_obj_clear_flag(g.root, LV_OBJ_FLAG_HIDDEN);
        if (fade) motion_from(g.root, MO_OPA, 0, 255, 420, 0, NULL);
        home_settings_refresh();
        cards_refresh();
        paint();
    } else {
        lv_timer_pause(g.clock_timer);
        if (ctl_menu_is_open(&g.menu)) ctl_menu_close(&g.menu);
        lv_obj_add_flag(g.root, LV_OBJ_FLAG_HIDDEN);
    }
}

lv_obj_t *home_scroll_target(void) { return g.sec == HOME_SETTINGS ? home_settings_log() : NULL; }

/* ---------- building ---------- */

void home_create(lv_obj_t *parent) {
    memset(&g, 0, sizeof(g));
    g.pad_art = ART__N;
    g.conn_shown = CONN_IDLE;
    g.root = ctl_obj(parent);
    lv_obj_set_size(g.root, LV_PCT(100), LV_PCT(100));
    g.bg = ctl_rect(g.root, LV_PCT(100), LV_PCT(100), 0, COL_TINT_NEUTRAL, LV_OPA_COVER);
    lv_obj_set_style_bg_grad_color(g.bg, C(COL_BG_BOTTOM), 0);
    lv_obj_set_style_bg_grad_dir(g.bg, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_stop(g.bg, 0, 0);
    lv_obj_set_style_bg_grad_stop(g.bg, 235, 0);

    build_hero();
    for (int s = 0; s < SEC__N; s++) {
        g.row[s] = ctl_obj(g.root);
        lv_obj_set_size(g.row[s], LV_PCT(100), TILE_F);
        lv_obj_set_pos(g.row[s], 0, ROW_Y);
        ctl_margin(g.row[s], 24); /* the focus ring stands 12 px outside the tiles */
    }
    build_console_tiles();
    build_settings_tiles();
    home_settings_build(g.root);

    g.ttl = ctl_obj(g.root);
    lv_obj_set_size(g.ttl, NAME_W, 120);
    lv_obj_set_pos(g.ttl, HOME_SAFE_X + TILE_F + TILE_GAP + 8, ROW_Y + TILE_F / 2 - 56);
    g.ttl_name = ctl_label(g.ttl, FONT_TITLE, COL_TEXT, "");
    lv_obj_set_width(g.ttl_name, NAME_W - 20);
    lv_label_set_long_mode(g.ttl_name, LV_LABEL_LONG_DOT);
    g.ttl_sub = ctl_label(g.ttl, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_set_pos(g.ttl_sub, 0, 46);
    lv_obj_set_width(g.ttl_sub, NAME_W - 20);
    lv_label_set_long_mode(g.ttl_sub, LV_LABEL_LONG_DOT);

    build_topbar();
    g.toast = ctl_rect(g.root, 400, 64, LV_RADIUS_CIRCLE, COL_SHEET, 235);
    lv_obj_set_style_border_width(g.toast, 2, 0);
    lv_obj_set_style_border_color(g.toast, lv_color_white(), 0);
    lv_obj_set_style_border_opa(g.toast, LV_OPA_20, 0);
    lv_obj_align(g.toast, LV_ALIGN_BOTTOM_LEFT, HOME_SAFE_X, -HOME_SAFE_Y + 4);
    g.toast_lbl = ctl_label(g.toast, FONT_BODY, COL_TEXT, "");
    lv_obj_center(g.toast_lbl);
    lv_obj_set_style_opa(g.toast, LV_OPA_TRANSP, 0);
    build_notice();
    build_connecting();

    int sel = app_selected();
    g.focus[HOME_CONSOLES] = sel >= 0 ? sel : 0;
    g.zone = HOME_ROW;
    topbar_refresh();
    home_set_pad(input_pad_state());
    cards_refresh();
    section_set(HOME_CONSOLES, false);
    layout_row(HOME_CONSOLES, 0);
    layout_row(HOME_SETTINGS, 0);
    if (config_get()->lab.ui_mode != UI_NORMAL) home_ui_mode_changed();
    paint();
    /* entrance: the row deals in, the hero rises */
    if (config_get()->lab.ui_mode != UI_NORMAL) return;
    for (int i = 0; i < g.n[HOME_CONSOLES]; i++)
        motion_from(g.tiles[HOME_CONSOLES][i].tile, MO_TX, 200 + i * 60, 0, 600, (uint32_t)i * 50, NULL);
    motion_enter(g.hero, 180, 40);
    hero_set(true);
}

/* ---------- tests ---------- */

home_zone_t home_zone(void) { return g.zone; }
int home_section(void) { return g.sec; }
int home_index(void) { return g.focus[g.sec]; }
int home_item(void) { return g.item; }
bool home_menu_open(void) { return ctl_menu_is_open(&g.menu); }
bool home_connecting(void) { return g.root && !lv_obj_has_flag(g.conn, LV_OBJ_FLAG_HIDDEN); }
lv_obj_t *home_root(void) { return g.root; }
const char *home_update_note(void) {
    return g.notice && !g.notice_error && !lv_obj_has_flag(g.notice, LV_OBJ_FLAG_HIDDEN)
               ? lv_label_get_text(g.notice_title)
               : "";
}
const char *home_notice_text(void) {
    return g.notice && !lv_obj_has_flag(g.notice, LV_OBJ_FLAG_HIDDEN) ? lv_label_get_text(g.notice_title) : "";
}
const char *home_hero_state(void) { return lv_label_get_text(g.h_meta); }
lv_obj_t *home_row(int section) { return section >= 0 && section < SEC__N ? g.row[section] : NULL; }
const char *home_pad_battery(void) { /* "" when the controller reports no battery */
    return g.card_pad_batt && !lv_obj_has_flag(g.card_pad_batt, LV_OBJ_FLAG_HIDDEN) ? lv_label_get_text(g.card_pad_batt)
                                                                                    : "";
}
