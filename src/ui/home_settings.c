/* ui/home_settings.c - Home's settings panels, including the Lab X2 engine and playback controls.
 *
 * Apart from Lab's two-column grid, each panel is big rows on the left and a summary card on the right. A row's value
 * changes in place: LEFT/RIGHT step a segmented choice, the bitrate bar or a toggle, Cross cycles or flips it, or runs
 * an action row. Edits go straight to config_get() and are saved debounced (app_settings_changed()),
 * except Log text size, which lasts until the app closes.
 */
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "../app.h"
#include "../chiaki/session.h"
#include "../config/config.h"
#include "../input/input.h"
#include "../log.h"
#include "art.h"
#include "controls.h"
#include "dialog.h"
#include "home_internal.h"
#include "log_view.h"
#include "logo.h"
#include "motion.h"
#include "register.h"
#include "smooth.h"
#include "tap.h"

#define MAX_ROWS      5
#define PAD_CHECK_MS  32
#define PAD_CHECK_Y   (3 * (HOME_PROW_H + HOME_PROW_GAP) + SP_S)
#define PAD_CHECK_H   (SUM_H - PAD_CHECK_Y)
#define PAD_CHECK_COL ((HOME_PROW_W - 2 * SP_2XL) / 4)
#define PAD_MODE_W    160
#define PAD_MIDDLE_X  960 /* normalised pad coordinates, 0..1919 */
#define PAD_SWIPE_X   24  /* horizontal movement for the local gesture hint only */
#define SUM_X         (HOME_PROW_W + 40)
#define SUM_W         (HOME_PANEL_W - SUM_X)
#define SUM_H         (5 * HOME_PROW_H + 4 * HOME_PROW_GAP)
#define SUM_PAD       36
#define SUM_CW        (SUM_W - 2 * SUM_PAD - 4) /* the summary card's content width (inside its border) */
#define PACING_Y      150
#define APPLY_Y       370
#define HOLD_MS       400 /* presses closer than this are a held key: a meter speeds up */
#define BUZZ_MS       250 /* turning rumble on: a short buzz shows it works */
#define BUZZ_LEVEL    160
#define PAD_BATT_W    132 /* the controller summary's battery gauge, and the level it shows as a share of it */
#define PAD_BATT_H    14
#define PAD_BATT_Y    326

typedef enum { ROW_SEG, ROW_METER, ROW_TOGGLE, ROW_ACTION, ROW_INFO, ROW_ACCOUNT } row_kind_t;
typedef enum { ACT_NONE, ACT_ADD_ACCOUNT } row_action_t;

typedef struct {
    lv_obj_t *row, *caption;
    row_kind_t kind;
    row_action_t action;
    bool *flag; /* toggle: the config field it edits */
    ctl_seg_t seg;
    ctl_meter_t meter;
    ctl_toggle_t tgl;
} prow_t;

static const char *const g_names[SET__N] = { "Stream", "Controller", "PSN account", "Log", "About", "Lab" };
static const uint32_t g_tints[SET__N] = { 0x1d4f9c, 0x58308f, 0x0e6b78, 0x334055, 0x27406a, 0x0c5059 };
static const char *const g_codec_opts[] = { "H.264", "H.265", "HDR" };
static const char *const g_touch_opts[] = { "Native", "Smart", "On press", "Click only" };
static const pad_touch_mode_t g_touch_modes[] = { PAD_TOUCH_NATIVE, PAD_TOUCH_SMART, PAD_TOUCH_PRESS,
                                                  PAD_TOUCH_CLICK_ONLY };
#define PAD_MODE_COUNT ((int)(sizeof(g_touch_modes) / sizeof(g_touch_modes[0])))
_Static_assert(sizeof(g_touch_opts) / sizeof(g_touch_opts[0]) == PAD_MODE_COUNT, "One label per touch mode");
static const char *const g_smooth_opts[SMOOTH_COUNT] = { "Off", "100 ms", "150 ms", "200 ms", "Auto" };

static const char *const g_preset_opts[PRESET_COUNT] = {
    [PRESET_720P] = "720p60",
    [PRESET_BALANCED] = "Balanced",
    [PRESET_HIGH] = "High quality",
    [PRESET_CUSTOM] = "Custom",
};
static const char *const g_preset_notes[PRESET_COUNT] = {
    [PRESET_720P] = "Use H.264 at 720p. The bitrate target matches Balanced.",
    [PRESET_BALANCED] = "Keep 1080p60 with a 10 Mbps target. High quality doubles that target.",
    [PRESET_HIGH] = "Try 20 Mbps for fast camera turns. If playback stutters, try Balanced.",
    [PRESET_CUSTOM] = "Adjust Quality and Bitrate separately. A preset replaces your video and pacing settings.",
};
static const char *const g_quality_opts[] = { "720p30", "720p60", "1080p30", "1080p60" };

/* Stable IDs are used by the Home shortcuts. Keep the first three controls in place
 * when an edit reveals Custom, so a second tap cannot select a different control. */
enum { ST_PRESET, ST_QUALITY, ST_CODEC, ST_BITRATE, ST_SMOOTH };
static const int g_stream_order[] = { ST_PRESET, ST_CODEC, ST_SMOOTH, ST_QUALITY, ST_BITRATE };

static struct {
    lv_obj_t *panel[SET__N];
    prow_t rows[SET__N][MAX_ROWS];
    int nrows[SET__N];
    lv_obj_t *sum_big, *sum_txt, *sum_fill, *sum_note; /* Stream */
    lv_obj_t *sum_pacing, *sum_when;
    lv_obj_t *pad_art_box, *pad_art, *pad_name, *pad_state, *pad_note; /* Controller */
    lv_obj_t *pad_readout[4];
    lv_timer_t *pad_timer;
    int pad_sample;
    bool preview_contact, preview_second;
    int preview_x, preview_y;
    uint32_t preview_id;
    lv_obj_t *pad_batt, *pad_batt_fill, *pad_batt_pct; /* Controller: the battery gauge */
    lv_obj_t *log_card, *log, *log_size;               /* Log */
    bool log_compact;
    int preview_mbps; /* Zero outside a bitrate drag. Never store a preview in the configuration. */
    lv_coord_t log_drag_y;
    lv_obj_t *about_ver, *about_net, *about_probe; /* About */
    art_id_t pad_art_id;
    int shown, focus_panel, focus_row;
} g = { .shown = -1, .focus_panel = -1, .focus_row = -1 };

const char *home_settings_name(int panel) { return panel >= 0 && panel < SET__N ? g_names[panel] : ""; }
uint32_t home_settings_tint(int panel) { return panel >= 0 && panel < SET__N ? g_tints[panel] : COL_TINT_NEUTRAL; }
lv_obj_t *home_settings_log(void) { return g.shown == SET_LOG ? g.log : NULL; }

/* ---------- stream settings <-> controls ---------- */

/* "HDR" is the H.265 HDR profile; the old separate HDR switch meant the same. The TV is an
 * HDR10 set and the PS5 sends HDR10, so it stays a first-class choice; a PS4 streams H.264/SDR
 * whatever is picked here (session_real.c). */
static int codec_index(const stream_settings_t *s) {
    return s->hdr || s->codec == CODEC_H265_HDR ? 2 : s->codec == CODEC_H264 ? 0 : 1;
}

static int quality_index(const stream_settings_t *s) { return (s->height >= 1080) * 2 + (s->fps >= 60); }

static void quality_values(int i, int *w, int *h, int *fps) {
    *w = i >= 2 ? 1920 : 1280;
    *h = i >= 2 ? 1080 : 720;
    *fps = i % 2 ? 60 : 30;
}

static int preset_index(void) { return config_stream_preset(app_stream_h264_only()); }

int home_settings_codec_options(void) { return g.rows[SET_STREAM][ST_CODEC].seg.n; }

/* the panel follows the values: every control's selection, and whether the fine rows (Quality and
 * Bitrate) are shown at all, which is what Custom means here */
static void stream_controls_refresh(void) {
    const stream_settings_t *s = &config_get()->stream;
    prow_t *r = g.rows[SET_STREAM];
    int preset = preset_index();
    bool custom = preset == PRESET_CUSTOM;
    ctl_seg_select(&r[ST_PRESET].seg, preset);
    ctl_seg_select(&r[ST_QUALITY].seg, quality_index(s));
    ctl_seg_select(&r[ST_CODEC].seg, app_stream_h264_only() ? 0 : codec_index(s));
    if (!g.preview_mbps) ctl_meter_set(&r[ST_BITRATE].meter, s->bitrate_kbps / 1000);
    ctl_seg_select(&r[ST_SMOOTH].seg, ui_smooth_index(config_get()));
    for (int i = 0; i < g.nrows[SET_STREAM]; i++) {
        if (i != ST_QUALITY && i != ST_BITRATE) continue;
        if (custom) lv_obj_clear_flag(r[i].row, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(r[i].row, LV_OBJ_FLAG_HIDDEN);
    }
}

static void stream_apply(int row, int v) {
    stream_settings_t *s = &config_get()->stream;
    switch (row) {
        case ST_PRESET: config_select_stream_preset(v, app_stream_h264_only()); break;
        case ST_QUALITY:
            s->custom = true;
            quality_values(v, &s->width, &s->height, &s->fps);
            break;
        case ST_CODEC:
            s->codec = v == 0 ? CODEC_H264 : v == 1 ? CODEC_H265 : CODEC_H265_HDR;
            s->hdr = v == 2;
            break;
        case ST_BITRATE:
            s->custom = true;
            s->bitrate_kbps = v * 1000;
            break;
        case ST_SMOOTH: ui_smooth_select(config_get(), v); break;
        default: return;
    }
    app_settings_changed();
}

/* ---------- building ---------- */

static prow_t *add_row(int p, const char *title, const char *caption) {
    prow_t *r = &g.rows[p][g.nrows[p]];
    int i = g.nrows[p]++;
    r->row = ctl_rect(g.panel[p], HOME_PROW_W, HOME_PROW_H, 26, COL_FROST, 12);
    lv_obj_set_pos(r->row, 0, i * (HOME_PROW_H + HOME_PROW_GAP));
    ctl_outline(r->row, 4, 4);
    lv_obj_t *t = ctl_label(r->row, FONT_HEADING, COL_TEXT, title);
    lv_obj_set_pos(t, 32, 14);
    r->caption = ctl_label(r->row, FONT_CAPTION, COL_MUTED, caption);
    lv_obj_set_pos(r->caption, 32, 52);
    return r;
}

static void row_seg(prow_t *r, const char *const *opts, int n, int sel, lv_coord_t w) {
    r->kind = ROW_SEG;
    ctl_seg_create(&r->seg, r->row, opts, n, sel, w);
    lv_obj_align(r->seg.box, LV_ALIGN_RIGHT_MID, -14, 0);
}

static void row_toggle(prow_t *r, bool *flag) {
    r->kind = ROW_TOGGLE;
    r->flag = flag;
    ctl_toggle_create(&r->tgl, r->row, *flag);
    lv_obj_align(r->tgl.track, LV_ALIGN_RIGHT_MID, -24, 0);
}

static void row_action(prow_t *r, row_action_t act, const char *sym, bool danger) {
    r->kind = ROW_ACTION;
    r->action = act;
    lv_obj_t *ic = ctl_label(r->row, FONT_TITLE, danger ? COL_ERR : COL_TEXT, sym);
    lv_obj_align(ic, LV_ALIGN_RIGHT_MID, -32, 0);
    if (danger) lv_obj_set_style_text_color(lv_obj_get_child(r->row, 0), C(COL_DANGER_TEXT), 0);
}

static lv_obj_t *summary(int p, const char *over) {
    lv_obj_t *s = ctl_rect(g.panel[p], SUM_W, SUM_H, 30, COL_SHADE, LV_OPA_20);
    lv_obj_set_pos(s, SUM_X, 0);
    lv_obj_set_style_border_width(s, 2, 0);
    lv_obj_set_style_border_color(s, lv_color_white(), 0);
    lv_obj_set_style_border_opa(s, LV_OPA_10, 0);
    lv_obj_set_style_pad_all(s, SUM_PAD, 0);
    lv_obj_t *o = ctl_label(s, FONT_SMALL, COL_ACCENT_HI, over);
    lv_obj_set_style_text_letter_space(o, 3, 0);
    return s;
}

static void build_stream(void) {
    const stream_settings_t *s = &config_get()->stream;
    row_seg(add_row(SET_STREAM, "Preset", "Presets use SDR, 100 ms and pacing #49"), g_preset_opts, PRESET_COUNT,
            preset_index(), 168);
    row_seg(add_row(SET_STREAM, "Quality", "Resolution and frame rate together"), g_quality_opts, 4, quality_index(s),
            140);
    /* a webOS 4 TV's media API has no H.265 and no HDR: one option, and the caption says why */
    bool h264 = app_stream_h264_only();
    row_seg(add_row(SET_STREAM, "Codec",
                    h264 ? "H.264 only with this TV's media API" : "Choose HDR with an HDR picture mode on your TV"),
            g_codec_opts, h264 ? 1 : 3, h264 ? 0 : codec_index(s), 150);
    prow_t *r = add_row(SET_STREAM, "Bitrate", "Drag left to lower the rate if video stutters");
    r->kind = ROW_METER;
    ctl_meter_create(&r->meter, r->row, 300, 2, 50, s->bitrate_kbps / 1000, "%d Mbps");
    lv_obj_align(r->meter.box, LV_ALIGN_RIGHT_MID, -36, 0);
    row_seg(add_row(SET_STREAM, "Smooth playback", "Auto adjusts the delay up to 200 ms"), g_smooth_opts, SMOOTH_COUNT,
            ui_smooth_index(config_get()), 116);
    for (int i = 0; i < g.nrows[SET_STREAM]; ++i)
        lv_obj_set_y(g.rows[SET_STREAM][g_stream_order[i]].row, i * (HOME_PROW_H + HOME_PROW_GAP));
    stream_controls_refresh();

    lv_obj_t *c = summary(SET_STREAM, "REQUESTED VIDEO");
    g.sum_big = ctl_label(c, FONT_HERO, COL_TEXT, "");
    lv_obj_set_pos(g.sum_big, 0, 40);
    g.sum_txt = ctl_label(c, FONT_BODY, COL_MUTED, "");
    lv_obj_set_pos(g.sum_txt, 0, 110);
    g.sum_pacing = ctl_label(c, FONT_CAPTION, COL_PSN_HI, "");
    lv_obj_set_pos(g.sum_pacing, 0, PACING_Y);
    lv_obj_t *bw = ctl_label(c, FONT_SMALL, COL_ACCENT_HI, "TARGET BITRATE");
    lv_obj_set_style_text_letter_space(bw, 3, 0);
    lv_obj_set_pos(bw, 0, 200);
    lv_obj_t *track = ctl_rect(c, SUM_CW, 16, LV_RADIUS_CIRCLE, COL_FROST, LV_OPA_10);
    lv_obj_set_pos(track, 0, 234);
    g.sum_fill = ctl_rect(track, 16, 16, LV_RADIUS_CIRCLE, COL_ACCENT_HI, LV_OPA_COVER);
    g.sum_note = ctl_label(c, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_set_width(g.sum_note, SUM_CW);
    lv_label_set_long_mode(g.sum_note, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(g.sum_note, 0, 280);
    g.sum_when = ctl_label(c, FONT_CAPTION, COL_MUTED, "");
    lv_obj_set_width(g.sum_when, SUM_CW);
    lv_label_set_long_mode(g.sum_when, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(g.sum_when, 0, APPLY_Y);
}

static int pad_mode_index(pad_touch_mode_t mode) {
    for (int i = 0; i < PAD_MODE_COUNT; ++i)
        if (g_touch_modes[i] == mode) return i;
    return 0;
}

enum { GESTURE_IDLE, PRESS_LEFT, PRESS_RIGHT, SWIPE_LEFT, SWIPE_RIGHT, TWO_FINGERS };

/* A side or direction describes the raw pad, even when the selected mode filters
 * that gesture. Never join the end of one contact to the start of the next. */
static int preview_gesture(const input_pad_t *pad, bool available, bool click) {
    if (!available || pad->touch_down == pad->touch2_down) {
        g.preview_contact = false;
        return available && pad->touch_down ? TWO_FINGERS : GESTURE_IDLE;
    }
    bool second = pad->touch2_down;
    int x = second ? pad->touch2_x : pad->touch_x;
    int y = second ? pad->touch2_y : pad->touch_y;
    uint32_t id = second ? pad->touch2_id : pad->touch_id;
    if (click || !g.preview_contact || g.preview_second != second || g.preview_id != id) {
        g.preview_contact = true;
        g.preview_second = second;
        g.preview_id = id;
        g.preview_x = x;
        g.preview_y = y;
    }
    if (click) return x < PAD_MIDDLE_X ? PRESS_LEFT : PRESS_RIGHT;
    int dx = x - g.preview_x, dy = y - g.preview_y;
    if (LV_ABS(dx) < PAD_SWIPE_X || LV_ABS(dx) <= LV_ABS(dy)) return GESTURE_IDLE;
    return dx < 0 ? SWIPE_LEFT : SWIPE_RIGHT;
}

/* Poll only while Controller is visible. The filtered preview makes no session
 * calls and records no coordinates or event history outside the current gesture. */
static void pad_preview(lv_timer_t *timer) {
    (void)timer;
    if (g.shown != SET_PAD || input_streaming() || !lv_obj_is_visible(g.panel[SET_PAD])) return;
    input_pad_t raw = { 0 }, filtered = { 0 };
    const input_settings_t *in = &config_get()->input;
    bool online = input_pad_get(&raw);
    bool touches = online && input_pad_touches();
    bool click = online && (raw.buttons & PAD_BTN_TOUCHPAD);
    bool ready = online && input_pad_for_stream(&filtered, in);
    bool contact = ready && (filtered.touch_down || filtered.touch2_down);
    bool passed_click = ready && (filtered.buttons & PAD_BTN_TOUCHPAD);
    bool both = contact && filtered.touch_down && filtered.touch2_down;
    bool finger_down = raw.touch_down || raw.touch2_down;
    int gesture = preview_gesture(&raw, touches, click);
    int sample = online | (touches << 1) | (finger_down << 2) | (click << 3) | (contact << 4) | (both << 5) |
                 (passed_click << 6) | (gesture << 7);
    if (g.pad_sample == sample) return;
    g.pad_sample = sample;
    const char *finger = !touches ? "Unavailable" : finger_down ? "Touching" : "Lifted";
    const char *button = !online ? "Disconnected" : click ? "Pressed" : "Released";
    const char *output = !online        ? "--"
                         : both         ? (passed_click ? "Click + 2 touches" : "2 touches")
                         : passed_click ? (contact ? "Click + touch" : "Click")
                         : click        ? "Release and retry"
                         : contact      ? "Touch only"
                         : finger_down  ? "Ignored"
                                        : "None";
    lv_label_set_text_static(g.pad_readout[0], finger);
    lv_label_set_text_static(g.pad_readout[1], button);
    static const char *const gestures[] = { "--",         "Left press",  "Right press",
                                            "Swipe left", "Swipe right", "Two fingers" };
    lv_label_set_text_static(g.pad_readout[2], gestures[gesture]);
    lv_label_set_text_static(g.pad_readout[3], output);
    lv_obj_set_style_text_color(g.pad_readout[1], C(click ? COL_OK : COL_TEXT), 0);
    lv_obj_set_style_text_color(g.pad_readout[3], C(passed_click || contact ? COL_PSN_HI : COL_TEXT), 0);
}

static void pad_preview_delete(lv_event_t *event) {
    (void)event;
    if (g.pad_timer) lv_timer_del(g.pad_timer);
    g.pad_timer = NULL;
}

static void build_pad_check(void) {
    lv_obj_t *box = ctl_rect(g.panel[SET_PAD], HOME_PROW_W, PAD_CHECK_H, R_MD, COL_SHADE, LV_OPA_30);
    lv_obj_set_y(box, PAD_CHECK_Y);
    lv_obj_set_pos(ctl_label(box, FONT_SMALL, COL_PSN_HI, "TOUCHPAD CHECK"), SP_2XL, SP_M);
    lv_obj_set_pos(ctl_label(box, FONT_CAPTION, COL_SUBTLE,
                             "Press or swipe left and right, then try two fingers. Lift between tests. "
                             "Nothing goes to the console."),
                   SP_2XL, SP_2XL + SP_S);
    static const char *const title[] = { "Finger", "Touchpad button", "Pad gesture", "Current input preview" };
    for (int i = 0; i < 4; ++i) {
        int x = SP_2XL + i * PAD_CHECK_COL;
        lv_obj_set_pos(ctl_label(box, FONT_CAPTION, COL_MUTED, title[i]), x, PAD_CHECK_H - 90);
        g.pad_readout[i] = ctl_label(box, FONT_BODY, COL_TEXT, "--");
        lv_obj_set_pos(g.pad_readout[i], x, PAD_CHECK_H - 56);
    }
    g.pad_sample = -1;
    g.pad_timer = lv_timer_create(pad_preview, PAD_CHECK_MS, NULL);
    lv_timer_pause(g.pad_timer);
    lv_obj_add_event_cb(box, pad_preview_delete, LV_EVENT_DELETE, NULL);
}

static void build_pad(void) {
    input_settings_t *in = &config_get()->input;
    row_toggle(add_row(SET_PAD, "Rumble and triggers", "Use vibration and supported PS5 trigger effects"), &in->rumble);
    row_toggle(add_row(SET_PAD, "Touchpad Debug", "Show touchpad input on screen while you play."), &in->touch_debug);
    row_seg(add_row(SET_PAD, "Touch mode", ""), g_touch_opts, PAD_MODE_COUNT, pad_mode_index(in->touch_mode),
            PAD_MODE_W);
    build_pad_check();
    lv_obj_t *c = summary(SET_PAD, "CONTROLLER");
    g.pad_art_box = ctl_obj(c);
    lv_obj_set_size(g.pad_art_box, SUM_CW, 200);
    lv_obj_set_pos(g.pad_art_box, 0, 30);
    g.pad_name = ctl_label(c, FONT_TITLE, COL_TEXT, "");
    lv_obj_set_pos(g.pad_name, 0, 250);
    g.pad_state = ctl_label(c, FONT_CAPTION, COL_MUTED, "");
    lv_obj_set_pos(g.pad_state, 0, 296);
    /* the level hid-sony publishes for a DualShock 4 or 3; hidden for a pad that reports none */
    g.pad_batt = ctl_obj(c);
    lv_obj_set_size(g.pad_batt, SUM_CW, SP_XL);
    lv_obj_set_pos(g.pad_batt, 0, PAD_BATT_Y);
    lv_obj_t *track = ctl_rect(g.pad_batt, PAD_BATT_W, PAD_BATT_H, R_PILL, COL_FROST, LV_OPA_20);
    lv_obj_set_pos(track, 0, (SP_XL - PAD_BATT_H) / 2);
    g.pad_batt_fill = ctl_rect(track, 0, PAD_BATT_H, R_PILL, COL_OK, LV_OPA_COVER);
    g.pad_batt_pct = ctl_label(g.pad_batt, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_set_pos(g.pad_batt_pct, PAD_BATT_W + SP_S, 0);
    lv_obj_add_flag(g.pad_batt, LV_OBJ_FLAG_HIDDEN);
    g.pad_note = ctl_label(c, FONT_CAPTION, COL_MUTED, "");
    lv_obj_set_width(g.pad_note, SUM_CW);
    lv_label_set_long_mode(g.pad_note, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(g.pad_note, 0, 358);
    g.pad_art_id = ART__N;
}

/* ---------- the PSN account panel: one row per linked account, and the focused one's summary ---------- */

static struct {
    lv_obj_t *card, *avatar, *ini, *name, *state, *dot[2], *list[2], *more, *status;
    int focus;
    int built; /* the account count the rows were built for: 3 and 4 both make four rows, with different ones */
} A = { .built = -1 };

static ctl_menu_t g_acc_menu;
static int g_acc_menu_row = -1;

static const char *account_name(int i) {
    const char *n = app_psn_account_name(i);
    return n[0] ? n : "PSN account";
}

static void account_initials(char out[8], const char *name) {
    memset(out, 0, 8);
    if (!name[0]) {
        snprintf(out, 8, "%s", LV_SYMBOL_WIFI);
        return;
    }
    for (int i = 0; i < 2 && name[i]; i++) {
        char c = name[i];
        out[i] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
    }
}

/* account i's picture in a round avatar of that side, its initials while there is none */
static void account_avatar(lv_obj_t *circle, int i, lv_coord_t side) {
    const config_psn_t *p = i >= 0 ? config_psn_at(i) : NULL;
    const art_avatar_t *av = p ? art_avatar(p->account_id, side) : NULL;
    ctl_grad(circle, av ? av->disc_top : COL_PSN, av ? av->disc_bottom : COL_PSN_DEEP);
    ctl_avatar_set(circle, av ? av->img : NULL);
}

static void account_caption(int i, char *out, size_t cap) {
    int n = app_psn_account_consoles(i);
    snprintf(out, cap, "%d console%s" BULLET "%s", n, n == 1 ? "" : "s",
             app_psn_account_linked(i) ? "signed in" : "not signed in");
}

static void account_summary_refresh(void) {
    if (!A.card) return;
    int n = app_psn_account_count();
    int i = A.focus;
    if (i < 0 || i >= n) i = n ? 0 : -1;
    const char *name = i >= 0 ? account_name(i) : "Not signed in";
    char ini[8];
    account_initials(ini, i >= 0 ? name : "");
    lv_label_set_text(A.ini, ini);
    account_avatar(A.avatar, i, ART_AVATAR_SUMMARY);
    lv_label_set_text(A.name, name);
    lv_label_set_text(A.state, i < 0                       ? "Sign in to find your consoles"
                               : app_psn_account_linked(i) ? "Signed in on this TV"
                                                           : "Account ID only: not signed in");
    const char *consoles[2];
    int got = 0, total = 0;
    for (int h = 0; h < app_host_count(); h++) {
        const app_host_t *host = app_host(h);
        if (i < 0 || host->account != i) continue;
        total++;
        if (got < 2) consoles[got++] = host->name;
    }
    for (int k = 0; k < 2; k++) {
        bool on = k < got;
        if (on) lv_label_set_text(A.list[k], consoles[k]);
        if (on) {
            lv_obj_clear_flag(A.list[k], LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(A.dot[k], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(A.list[k], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(A.dot[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (total > 2) {
        lv_label_set_text_fmt(A.more, "and %d more", total - 2);
        lv_obj_clear_flag(A.more, LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(A.more, LV_OBJ_FLAG_HIDDEN);
    const char *msg = i >= 0 ? app_psn_account_status(i) : "";
    bool bad = msg[0] && app_reg_state() == APP_REG_FAILED && !strcmp(msg, app_reg_error());
    lv_label_set_text(A.status, msg);
    lv_obj_set_style_text_color(A.status, C(bad ? COL_DANGER_TEXT : COL_ACCENT_HI), 0);
}

static void account_summary_build(void) {
    lv_obj_t *c = A.card = summary(SET_ACCOUNT, "PLAYSTATION NETWORK");
    A.avatar = ctl_rect(c, ART_AVATAR_SUMMARY, ART_AVATAR_SUMMARY, LV_RADIUS_CIRCLE, 0, LV_OPA_COVER);
    ctl_grad(A.avatar, COL_PSN, COL_PSN_DEEP);
    lv_obj_set_pos(A.avatar, 0, 28);
    A.ini = ctl_label(A.avatar, FONT_HERO, COL_TEXT, "");
    lv_obj_center(A.ini);
    A.name = ctl_label(c, FONT_TITLE, COL_TEXT, "");
    lv_obj_set_pos(A.name, 0, 160);
    lv_obj_set_width(A.name, SUM_CW);
    lv_label_set_long_mode(A.name, LV_LABEL_LONG_DOT);
    A.state = ctl_label(c, FONT_CAPTION, COL_MUTED, "");
    lv_obj_set_pos(A.state, 0, 200);
    lv_obj_t *over = ctl_label(c, FONT_SMALL, COL_ACCENT_HI, "CONSOLES ON THIS ACCOUNT");
    lv_obj_set_style_text_letter_space(over, 3, 0);
    lv_obj_set_pos(over, 0, 244);
    for (int k = 0; k < 2; k++) {
        A.dot[k] = ctl_dot(c, 10, COL_OK);
        lv_obj_set_pos(A.dot[k], 2, 280 + k * 32);
        A.list[k] = ctl_label(c, FONT_BODY, COL_TEXT, "");
        lv_obj_set_pos(A.list[k], 26, 268 + k * 32);
        lv_obj_set_width(A.list[k], SUM_CW - 26);
        lv_label_set_long_mode(A.list[k], LV_LABEL_LONG_DOT);
    }
    A.more = ctl_label(c, FONT_CAPTION, COL_MUTED, "");
    lv_obj_set_pos(A.more, 26, 332);
    A.status = ctl_label(c, FONT_CAPTION, COL_ACCENT_HI, "");
    lv_obj_set_width(A.status, SUM_CW);
    lv_label_set_long_mode(A.status, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(A.status, 0, 366);
}

static void account_rows_build(void) {
    lv_obj_t *p = g.panel[SET_ACCOUNT];
    if (g_acc_menu.card) ctl_menu_close(&g_acc_menu);
    g_acc_menu_row = -1;
    lv_obj_clean(p);
    memset(g.rows[SET_ACCOUNT], 0, sizeof(g.rows[SET_ACCOUNT]));
    g.nrows[SET_ACCOUNT] = 0;
    for (int i = 0; i < app_psn_account_count(); i++) {
        char cap[80];
        account_caption(i, cap, sizeof(cap));
        prow_t *r = add_row(SET_ACCOUNT, account_name(i), cap);
        r->kind = ROW_ACCOUNT;
        lv_obj_t *av = ctl_rect(r->row, ART_AVATAR_ROW, ART_AVATAR_ROW, LV_RADIUS_CIRCLE, 0, LV_OPA_COVER);
        ctl_grad(av, COL_PSN, COL_PSN_DEEP);
        lv_obj_set_pos(av, 24, 18);
        char ini[8];
        account_initials(ini, account_name(i));
        lv_obj_center(ctl_label(av, FONT_CAPTION, COL_TEXT, ini));
        account_avatar(av, i, ART_AVATAR_ROW);
        lv_obj_set_pos(lv_obj_get_child(r->row, 0), 100, 14);
        lv_obj_set_pos(lv_obj_get_child(r->row, 1), 100, 52);
    }
    if (app_psn_account_count() < CONFIG_MAX_ACCOUNTS) { /* the panel is five rows: no room for a fifth */
        prow_t *add = add_row(SET_ACCOUNT, "Add a PSN account", "Sign in on your phone; it sits next to the others");
        row_action(add, ACT_ADD_ACCOUNT, LV_SYMBOL_PLUS, false);
    }
    A.built = app_psn_account_count();
    account_summary_build();
    account_summary_refresh();
}

static void build_account(void) { account_rows_build(); }

static void log_size_label(void) {
    lv_label_set_text_static(g.log_size, g.log_compact ? "Use larger text" : "Use compact text");
}

static void build_log(void) {
    g.log_card = ctl_rect(g.panel[SET_LOG], HOME_PANEL_W, SUM_H, 30, COL_SHADE, LV_OPA_30);
    lv_obj_set_style_border_width(g.log_card, 2, 0);
    lv_obj_set_style_border_color(g.log_card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(g.log_card, LV_OPA_10, 0);
    ctl_outline(g.log_card, 4, 4);
    lv_obj_set_style_pad_ver(g.log_card, SP_S / 2, 0);
    /* Keep the previous line out of view at the bottom in both text sizes. */
    lv_obj_set_style_pad_bottom(g.log_card, SP_S / 2 + 6, 0);
    lv_obj_set_flex_flow(g.log_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *bar = ctl_obj(g.log_card);
    lv_obj_set_size(bar, LV_PCT(100), 48);
    lv_obj_t *hint =
        ctl_label(bar, FONT_CAPTION, COL_SUBTLE,
                  "Drag or use Up / Down to scroll" BULLET "Select the log, then press OK or Cross to resize text");
    lv_obj_align(hint, LV_ALIGN_LEFT_MID, SP_L, 0);
    lv_obj_t *button = ctl_rect(bar, 256, 44, R_PILL, COL_ACCENT_DEEP, LV_OPA_COVER);
    lv_obj_align(button, LV_ALIGN_RIGHT_MID, -SP_M, 0);
    g.log_size = ctl_label(button, FONT_BODY, COL_TEXT, "");
    log_size_label();
    lv_obj_center(g.log_size);
    g.log = log_view_create(g.log_card);
    lv_obj_set_style_bg_opa(g.log, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g.log, 0, 0);
    g.nrows[SET_LOG] = 1; /* the console itself: UP/DOWN scroll it */
}

static void build_about(void) {
    char ver[64];
    snprintf(ver, sizeof(ver), "LVGL %d.%d.%d, SDL2, libchiaki from chiaki-ng", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR,
             LVGL_VERSION_PATCH);
    prow_t *app = add_row(SET_ABOUT, "Hotaru Lab X2 " HOTARU_VERSION, "");
    app->kind = ROW_INFO;
    g.about_ver = app->caption;
#ifdef HOTARU_HAVE_CORE
    add_row(SET_ABOUT, "Remote Play", "Lab X for LAN and PSN. Core #54 for PIN-paired LAN play.")->kind = ROW_INFO;
#else
    add_row(SET_ABOUT, "Remote Play",
            session_available() ? "libchiaki: real sessions and registration"
                                : "Simulated sessions (libchiaki not linked)")
        ->kind = ROW_INFO;
#endif
    prow_t *net = add_row(SET_ABOUT, "Network", "");
    net->kind = ROW_INFO;
    g.about_net = net->caption;
    add_row(SET_ABOUT, "Built with", ver)->kind = ROW_INFO;
    prow_t *probe = add_row(SET_ABOUT, "Extra diagnostics", "");
    g.about_probe = probe->caption;
    row_toggle(probe, &config_get()->debug.probe);
    lv_obj_t *c = summary(SET_ABOUT, "ABOUT");
    lv_obj_t *logo = ui_logo(c, 140);
    lv_obj_set_pos(logo, 0, 50);
    lv_obj_t *n = ctl_label(c, FONT_TITLE, COL_TEXT, "Hotaru Lab X2");
    lv_obj_set_pos(n, 0, 220);
    lv_obj_t *d = ctl_label(c, FONT_CAPTION, COL_MUTED,
                            "Open source (AGPL-3.0), built on chiaki-ng. "
                            "Based on " HOME_SOURCE_URL);
    lv_obj_set_width(d, SUM_CW);
    lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(d, 0, 266);
}

void home_settings_build(lv_obj_t *parent) {
    for (int p = 0; p < SET__N; p++) {
        g.panel[p] = ctl_obj(parent);
        lv_obj_set_size(g.panel[p], HOME_PANEL_W, SUM_H);
        lv_obj_set_pos(g.panel[p], HOME_SAFE_X, HOME_PANEL_Y);
        ctl_margin(g.panel[p], 16); /* a focused row's ring is 8 px outside it */
        lv_obj_add_flag(g.panel[p], LV_OBJ_FLAG_HIDDEN);
    }
    build_stream();
    build_pad();
    build_account();
    build_log();
    build_about();
    home_lab_build(g.panel[SET_LAB]);
    home_settings_refresh();
}

/* ---------- state ---------- */

static void stream_rate_summary(int kbps, bool animate) {
    const stream_settings_t *s = &config_get()->stream;
    bool h264 = app_stream_h264_only();
    lv_label_set_text_fmt(g.sum_txt, "%s" BULLET "%s" BULLET "%d Mbps",
                          h264 || s->codec == CODEC_H264 ? "H.264" : "H.265",
                          !h264 && codec_index(s) == 2 ? "HDR" : "SDR", kbps / 1000);
    motion_to(g.sum_fill, MO_W, 16 + (SUM_CW - 16) * kbps / 50000, animate ? 260 : 0, 0, NULL);
}

static void preview_rate(int mbps) {
    if (g.preview_mbps == mbps) return;
    g.preview_mbps = mbps;
    ctl_meter_t *m = &g.rows[SET_STREAM][ST_BITRATE].meter;
    int kbps = mbps ? mbps * 1000 : config_get()->stream.bitrate_kbps;
    m->val = LV_CLAMP(m->min, kbps / 1000, m->max);
    lv_label_set_text_fmt(m->value, m->fmt, m->val);
    motion_set(m->fill, MO_W, (m->val - m->min) * m->w / (m->max - m->min));
    stream_rate_summary(kbps, false);
    home_caption_changed();
}

static void refresh_stream(void) {
    const stream_settings_t *s = &config_get()->stream;
    stream_controls_refresh();
    if (g.shown == SET_LAB) home_lab_refresh();
    lv_label_set_text_fmt(g.sum_big, "%dp%d", s->height, s->fps);
    stream_rate_summary(g.preview_mbps ? g.preview_mbps * 1000 : s->bitrate_kbps, !g.preview_mbps);
    const lab_settings_t *lab = &config_get()->lab;
    bool inactive = lab->improved && !lab->adaptive && !s->smooth_ms;
    lv_label_set_text_fmt(g.sum_pacing, "%s" BULLET "Frame pacing #49 %s", lab->core ? "Core #54" : "Lab X",
                          inactive        ? "inactive"
                          : lab->improved ? "on"
                                          : "off");
    lv_label_set_text_static(g.rows[SET_STREAM][ST_SMOOTH].caption,
                             inactive ? "Turn on Smooth playback to use frame pacing #49."
                                      : "Auto adjusts the delay up to 200 ms");
    lv_label_set_text_static(g.sum_note, g_preset_notes[preset_index()]);
    lv_label_set_text_static(g.sum_when, app_conn_state() == CONN_IDLE   ? "Applies on your next connection."
                                         : app_stream_settings_pending() ? "Closing the menu restarts the stream."
                                                                         : "Smoothing applies right away.");
}

static void refresh_pad(void) {
    /* The in-game Controller card also edits rumble. Sync without triggering a test buzz. */
    for (int i = 0; i < g.nrows[SET_PAD]; ++i) {
        prow_t *r = &g.rows[SET_PAD][i];
        if (r->kind == ROW_TOGGLE && r->tgl.val != *r->flag) ctl_toggle_set(&r->tgl, *r->flag);
    }
    pad_state_t st = input_pad_state();
    pad_kind_t kind = input_pad_kind();
    art_id_t id = art_pad(kind);
    if (id != g.pad_art_id) {
        g.pad_art_id = id;
        lv_obj_clean(g.pad_art_box);
        lv_obj_align(art_create(g.pad_art_box, id, 190), LV_ALIGN_LEFT_MID, -6, 0);
    }
    lv_label_set_text(g.pad_name, input_pad_title());
    lv_label_set_text(g.pad_note, kind == PAD_KIND_DS3          ? "Select + Start opens the menu while you play"
                                  : kind == PAD_KIND_DUALSENSE  ? "Create + Options opens the menu while you play"
                                  : kind == PAD_KIND_SWITCH_PRO ? "Capture + Plus opens the menu while you play"
                                                                : "Share + Options opens the menu while you play");
    lv_label_set_text(g.pad_state, st == PAD_ONLINE    ? "Connected"
                                   : st == PAD_OFFLINE ? "Offline: turn it on again"
                                                       : "Not found: pair it with the TV");
    lv_obj_set_style_text_color(g.pad_state, C(st == PAD_ONLINE ? COL_OK : st == PAD_OFFLINE ? COL_ERR : COL_MUTED), 0);
    /* its battery, when the pad reports one (a DualShock 4 or 3 does, a DualSense on webOS 6 does not) */
    int pct = 0;
    if (st == PAD_ONLINE && input_pad_battery(&pct)) {
        uint32_t col = pct <= BATT_CRIT ? COL_ERR : pct <= BATT_LOW ? COL_WARN : COL_OK;
        lv_obj_set_style_bg_color(g.pad_batt_fill, C(col), 0);
        lv_obj_set_width(g.pad_batt_fill, PAD_BATT_W * pct / 100);
        lv_label_set_text_fmt(g.pad_batt_pct, "%d%%", pct);
        lv_obj_clear_flag(g.pad_batt, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g.pad_batt, LV_OBJ_FLAG_HIDDEN);
    }
    /* what this pad can do on this TV (a DualSense on webOS 6: neither rumble nor touches reach the app) */
    bool on = st == PAD_ONLINE;
    lv_label_set_text(g.rows[SET_PAD][0].caption, on && !input_pad_rumbles()
                                                      ? "No rumble here. Trigger effects depend on the pad"
                                                      : "Use vibration and supported PS5 trigger effects");
    int mode = pad_mode_index(config_get()->input.touch_mode);
    ctl_seg_select(&g.rows[SET_PAD][2].seg, mode);
    static const char *const hints[] = { "Send all taps, swipes and presses.",
                                         "Send swipes and presses. Ignore light taps.",
                                         "Send touch while pressing the pad.",
                                         "Send clicks without finger positions." };
    const char *hint = on && !input_pad_touches() ? "Finger positions unavailable on this TV." : hints[mode];
    lv_label_set_text_static(g.rows[SET_PAD][2].caption, hint);
}

static void refresh_account(void) {
    int n = app_psn_account_count();
    if (A.built != n) { /* signed in, added, or signed out; 3 and 4 accounts both make four rows */
        account_rows_build();
        home_settings_panel_rebuilt(SET_ACCOUNT);
        return;
    }
    for (int i = 0; i < n; i++) { /* signing an id-only account in gives it a name */
        prow_t *r = &g.rows[SET_ACCOUNT][i];
        lv_label_set_text(lv_obj_get_child(r->row, 0), account_name(i));
        char cap[80], ini[8];
        account_caption(i, cap, sizeof(cap));
        lv_label_set_text(r->caption, cap);
        lv_obj_t *av = lv_obj_get_child(r->row, 2);
        if (av && lv_obj_get_child_cnt(av)) {
            account_initials(ini, account_name(i));
            lv_label_set_text(lv_obj_get_child(av, 0), ini);
            account_avatar(av, i, ART_AVATAR_ROW);
        }
    }
    account_summary_refresh();
}

/* The switch stores a preference even when logging is paused. Lab never clears it. */
static void refresh_probe(void) {
    const config_t *cfg = config_get();
    const char *caption = "Record event counts and frame timing. Key values and coordinates stay private.";
    if (!cfg->lab.logging) {
        caption = cfg->debug.probe || app_probe_forced()
                      ? "Paused. Turn on Log stream metrics in Lab to resume."
                      : "Logging paused. Enable Log stream metrics in Lab to record diagnostics.";
    } else if (app_probe_forced()) {
        caption = "Active for this launch. The switch sets your preference for future launches.";
    }
    lv_label_set_text_static(g.about_probe, caption);
}

void home_settings_lab_changed(void) {
    refresh_stream();
    refresh_probe();
    home_values_changed();
}

static void refresh_version(void) {
    const char *update = app_update_version();
    if (update[0]) lv_label_set_text_fmt(g.about_ver, "Version %s is available at " HOME_SOURCE_URL, update);
    else lv_label_set_text(g.about_ver, "Test build for webOS. Automatic update checks are off.");
    lv_obj_set_style_text_color(g.about_ver, C(update[0] ? COL_ACCENT_HI : COL_MUTED), 0);
}

static void refresh_about(void) {
    refresh_probe();
    char ifname[32], ip[64];
    if (app_local_ip(ifname, sizeof(ifname), ip, sizeof(ip))) lv_label_set_text_fmt(g.about_net, "%s  %s", ifname, ip);
    else lv_label_set_text(g.about_net, "No network");
}

void home_settings_refresh(void) {
    refresh_stream();
    refresh_pad();
    refresh_account();
    refresh_version();
    if (g.shown == SET_ABOUT && lv_obj_is_visible(g.panel[SET_ABOUT])) refresh_about();
}

void home_settings_show(int panel) {
    if (panel != SET_LAB) home_lab_menu_close();
    if (panel != SET_STREAM) preview_rate(0);
    for (int p = 0; p < SET__N; p++)
        if (p != panel) lv_obj_add_flag(g.panel[p], LV_OBJ_FLAG_HIDDEN);
    g.shown = panel;
    if (g.pad_timer) {
        if (panel == SET_PAD) {
            lv_timer_resume(g.pad_timer);
            lv_timer_ready(g.pad_timer);
        } else {
            g.preview_contact = false;
            lv_timer_pause(g.pad_timer);
        }
    }
    if (panel < 0 || panel >= SET__N) return;
    lv_obj_clear_flag(g.panel[panel], LV_OBJ_FLAG_HIDDEN);
    if (panel == SET_LAB) home_lab_refresh();
    if (panel == SET_ABOUT) refresh_about();
    if (panel == SET_LOG) {
        log_view_refresh();
        lv_obj_scroll_to_y(g.log, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* the first row the focus can take: info rows are only read */
int home_settings_first_row(int panel) {
    if (panel == SET_LOG || panel == SET_LAB) return 0;
    for (int i = 0; panel >= 0 && panel < SET__N && i < g.nrows[panel]; i++)
        if (g.rows[panel][i].kind != ROW_INFO) return i;
    return -1;
}

bool home_settings_enterable(int panel) { return home_settings_first_row(panel) >= 0; }

/* Resolve indices again after an account panel rebuild. Never cache row objects. */
static void focus_row(int panel, int row, bool on) {
    if (row < 0 || panel < 0 || panel >= SET__N || row >= g.nrows[panel]) return;
    if (panel == SET_LOG) {
        motion_to(g.log_card, MO_OUTLINE_OPA, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0, 0, NULL);
        return;
    }
    prow_t *r = &g.rows[panel][row];
    motion_to(r->row, MO_OUTLINE_OPA, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0, 0, NULL);
    motion_to(r->row, MO_BG_OPA, on ? LV_OPA_20 : 12, 0, 0, NULL);
    if (r->kind == ROW_SEG) ctl_seg_focus(&r->seg, on);
    if (r->kind == ROW_METER) ctl_meter_focus(&r->meter, on);
}

void home_settings_focus(int panel, int row) {
    home_lab_focus(panel == SET_LAB ? row : -1);
    if (panel != g.focus_panel || row != g.focus_row) focus_row(g.focus_panel, g.focus_row, false);
    focus_row(panel, row, true);
    g.focus_panel = panel;
    g.focus_row = row;
    if (panel == SET_ACCOUNT) {
        A.focus = row;
        account_summary_refresh();
    }
}

static void bump(lv_obj_t *o, int dir) { motion_from(o, MO_TX, dir * 14, 0, 380, 0, motion_shake); }

static void account_sign_out(void *user) {
    int i = (int)(intptr_t)user;
    if (app_psn_sign_out(i)) return;
    if (A.status) { /* in use: say so in the summary */
        lv_label_set_text(A.status, "Disconnect before signing out");
        lv_obj_set_style_text_color(A.status, C(COL_DANGER_TEXT), 0);
    }
}

static void account_sign_out_ask(int i) {
    char title[64], msg[256];
    const char *name = account_name(i);
    snprintf(title, sizeof(title), "Sign out of %s?", name);
    snprintf(msg, sizeof(msg), "The consoles found through %s leave Home. Consoles paired with a PIN keep their keys.",
             name);
    ui_confirm(title, msg, "Sign out", ART__N, account_sign_out, (void *)(intptr_t)i);
}

static void account_menu_open(int row) {
    if (g_acc_menu.card || row < 0 || row >= app_psn_account_count()) return;
    g_acc_menu_row = row;
    static const ctl_menu_item_t linked_items[] = {
        { LV_SYMBOL_REFRESH, "Refresh consoles", "Lists this account's consoles again", false, false },
        { LV_SYMBOL_CLOSE, "Sign out", "Keeps the consoles paired with a PIN", false, true },
    };
    static const ctl_menu_item_t id_only_items[] = {
        { LV_SYMBOL_DOWNLOAD, "Sign in again", "Sign in on your phone to use this account", false, false },
        { LV_SYMBOL_CLOSE, "Sign out", "Keeps the consoles paired with a PIN", false, true },
    };
    const ctl_menu_item_t *items = app_psn_account_linked(row) ? linked_items : id_only_items;
    lv_area_t a;
    lv_obj_update_layout(g.panel[SET_ACCOUNT]);
    lv_obj_get_coords(g.rows[SET_ACCOUNT][row].row, &a);
    bool up = a.y2 + SP_M + ctl_menu_height(2) > 1080 - HOME_SAFE_Y; /* the title-safe bottom */
    ctl_menu_open(&g_acc_menu, lv_obj_get_parent(g.panel[SET_ACCOUNT]), &a, up, items, 2, 0);
}

bool home_settings_menu_open(void) { return g_acc_menu.card != NULL || home_lab_menu_open(); }

void home_settings_menu_close(void) {
    home_lab_menu_close();
    ctl_menu_close(&g_acc_menu);
    g_acc_menu_row = -1;
}

static void account_menu_choose(void) {
    int sel = g_acc_menu.sel, row = g_acc_menu_row;
    ctl_menu_close(&g_acc_menu);
    g_acc_menu_row = -1;
    if (row < 0) return;
    if (sel == 0) {
        if (app_psn_account_linked(row)) {
            app_psn_refresh(row);
            home_settings_refresh();
        } else ui_register_open_psn_add(); /* signing in with that account's id updates the row */
    } else account_sign_out_ask(row);
}

static void run_action(prow_t *r) {
    switch (r->action) {
        case ACT_ADD_ACCOUNT: ui_register_open_psn_add(); break;
        case ACT_NONE: break;
    }
}

static void buzz_end_cb(lv_timer_t *t) {
    (void)t;
    input_rumble(0, 0);
}

static void touch_mode_apply(int mode) {
    if (mode < 0 || mode >= PAD_MODE_COUNT) return;
    app_touch_mode_set(g_touch_modes[mode]);
    g.preview_contact = false;
    refresh_pad();
}

static void edit_row(int panel, int row, uint32_t key) {
    prow_t *r = &g.rows[panel][row];
    int d = key == LV_KEY_LEFT ? -1 : 1;
    switch (r->kind) {
        case ROW_SEG: {
            /* a one-choice row (the Codec row on a webOS 4 TV) has nothing to step to: Cross bumps like LEFT/RIGHT */
            int s = key != LV_KEY_ENTER ? r->seg.sel + d : r->seg.n == 1 ? -1 : (r->seg.sel + 1) % r->seg.n;
            if (s < 0 || s >= r->seg.n) {
                bump(r->seg.box, d);
                return;
            }
            ctl_seg_select(&r->seg, s);
            if (panel == SET_STREAM) stream_apply(row, s);
            else if (panel == SET_PAD) touch_mode_apply(s);
            break;
        }
        case ROW_METER: {
            if (key == LV_KEY_ENTER) return;
            if ((d < 0 && r->meter.val == r->meter.min) || (d > 0 && r->meter.val == r->meter.max)) {
                bump(r->meter.box, d);
                return;
            }
            /* held: 1 a step at first, then 2, then 5, landing on multiples of the step */
            static uint32_t held_at;
            static int held_run, held_dir;
            held_run = d == held_dir && lv_tick_elaps(held_at) < HOLD_MS ? held_run + 1 : 0;
            held_dir = d;
            held_at = lv_tick_get();
            int step = held_run < 4 ? 1 : held_run < 10 ? 2 : 5;
            int v = d > 0 ? (r->meter.val / step + 1) * step : ((r->meter.val + step - 1) / step - 1) * step;
            ctl_meter_set(&r->meter, LV_CLAMP(r->meter.min, v, r->meter.max));
            if (panel == SET_STREAM) stream_apply(row, r->meter.val);
            break;
        }
        case ROW_TOGGLE: {
            bool v = key == LV_KEY_ENTER ? !r->tgl.val : d > 0;
            if (v == r->tgl.val) {
                bump(r->tgl.track, d);
                return;
            }
            ctl_toggle_set(&r->tgl, v);
            *r->flag = v;
            app_settings_changed();
            if (panel == SET_ABOUT) refresh_probe();
            if (panel == SET_PAD) refresh_pad();
            if (v && r->flag == &config_get()->input.rumble && input_pad_rumbles()) {
                input_rumble(BUZZ_LEVEL, BUZZ_LEVEL);
                lv_timer_set_repeat_count(lv_timer_create(buzz_end_cb, BUZZ_MS, NULL), 1);
            }
            break;
        }
        case ROW_ACCOUNT:
            if (key == LV_KEY_ENTER && panel == SET_ACCOUNT) account_menu_open(row);
            return;
        case ROW_ACTION:
            if (key == LV_KEY_ENTER) run_action(r);
            return;
        case ROW_INFO: return;
    }
    if (panel == SET_STREAM) refresh_stream();
    home_values_changed();
}

static void scroll_log(int lines, lv_anim_enable_t anim) {
    int top = LV_MAX(0, lv_obj_get_scroll_top(g.log));
    int bottom = LV_MAX(0, lv_obj_get_scroll_bottom(g.log));
    int dy = LV_CLAMP(-bottom, lines * log_view_line_height(), top);
    if (dy) lv_obj_scroll_by(g.log, 0, (lv_coord_t)dy, anim);
}

bool home_settings_key(int panel, int *row, uint32_t key) {
    preview_rate(0);
    if (panel == SET_LAB) return home_lab_key(row, key);
    if (panel == SET_ACCOUNT && g_acc_menu.card) { /* the account's menu takes every key */
        if (key == LV_KEY_UP) ctl_menu_move(&g_acc_menu, -1);
        else if (key == LV_KEY_DOWN) ctl_menu_move(&g_acc_menu, 1);
        else if (key == LV_KEY_ENTER) account_menu_choose();
        return true;
    }
    if (panel == SET_LOG) { /* the console: UP/DOWN scroll it, UP at the top leaves */
        if (key == LV_KEY_UP) {
            if (lv_obj_get_scroll_top(g.log) <= 0) return false;
            scroll_log(3, LV_ANIM_ON);
        } else if (key == LV_KEY_DOWN) {
            scroll_log(-3, LV_ANIM_ON);
        } else if (key == LV_KEY_ENTER) {
            g.log_compact = !g.log_compact;
            log_view_set_compact(g.log_compact);
            log_size_label();
        }
        return true;
    }
    if (key == LV_KEY_UP || key == LV_KEY_DOWN) {
        int d = key == LV_KEY_UP ? -1 : 1;
        int pos = *row;
        if (panel == SET_STREAM) {
            pos = 0;
            while (pos < g.nrows[panel] && g_stream_order[pos] != *row) ++pos;
            if (pos == g.nrows[panel]) return false;
        }
        for (pos += d; pos >= 0 && pos < g.nrows[panel]; pos += d) {
            int r = panel == SET_STREAM ? g_stream_order[pos] : pos;
            if (g.rows[panel][r].kind == ROW_INFO || lv_obj_has_flag(g.rows[panel][r].row, LV_OBJ_FLAG_HIDDEN))
                continue;
            *row = r;
            return true;
        }
        return d > 0; /* Up leaves the top row. Down stays on the last visible row. */
    } else if (key == LV_KEY_LEFT || key == LV_KEY_RIGHT || key == LV_KEY_ENTER) {
        edit_row(panel, *row, key);
    }
    return true;
}

/* Give each label the height of its actual segment box. Use the stationary label bounds, not the
 * animated pill, so a second tap during a transition still selects the option under the finger. */
static bool tap_column(lv_obj_t *o, lv_coord_t x, lv_coord_t y, lv_area_t *a) {
    lv_obj_get_coords(o, a);
    return ui_tap_hit(o, x, LV_CLAMP(a->y1, y, a->y2));
}

static int rate_at(const ctl_meter_t *meter, const lv_area_t *track, lv_coord_t x) {
    int span = track->x2 - track->x1;
    if (span < 1) return -1;
    int offset = LV_CLAMP(0, x - track->x1, span);
    return meter->min + (offset * (meter->max - meter->min) + span / 2) / span;
}

int home_settings_drag(int panel, lv_coord_t x0, lv_coord_t y0, lv_coord_t x, lv_coord_t y, int *steps, bool finish,
                       bool cancel) {
    enum { DRAG_IGNORE = -1, DRAG_START, DRAG_RATE, DRAG_LOG };
    if (!steps || *steps == DRAG_IGNORE) return -1;
    int gesture = *steps;
    *steps = DRAG_IGNORE; /* A rejected press cannot acquire a control later in the same swipe. */
    if (cancel || g_acc_menu.card || panel != g.shown || (panel != SET_STREAM && panel != SET_LOG) ||
        !ui_tap_hit(g.panel[panel], x0, y0)) {
        if (gesture == DRAG_RATE) preview_rate(0);
        return -1;
    }

    int dx = LV_ABS((int)x - x0), dy = LV_ABS((int)y - y0);
    if (panel == SET_LOG) {
        if (gesture == DRAG_RATE) {
            preview_rate(0);
            return -1;
        }
        if (!ui_tap_hit(g.log, x0, y0)) return -1;
        if (gesture == DRAG_START) {
            if (dy <= dx) return -1;
            g.log_drag_y = y0;
        }
        int height = log_view_line_height();
        int lines = (y - g.log_drag_y) / height;
        if (lines) {
            scroll_log(lines, LV_ANIM_OFF);
            g.log_drag_y += lines * height; /* Keep the partial line, even when reversing direction. */
        }
        if (!finish) *steps = DRAG_LOG;
        return 0;
    }

    ctl_meter_t *meter = &g.rows[SET_STREAM][ST_BITRATE].meter;
    lv_area_t track;
    if (gesture == DRAG_LOG || (gesture == DRAG_RATE && !g.preview_mbps) || (gesture == DRAG_START && dx <= dy) ||
        preset_index() != PRESET_CUSTOM || !ui_tap_hit(meter->box, x0, y0) ||
        !tap_column(meter->track, x0, y0, &track)) {
        if (gesture == DRAG_RATE) preview_rate(0);
        return -1;
    }
    int mbps = rate_at(meter, &track, x);
    if (mbps < 0) {
        preview_rate(0);
        return -1;
    }
    preview_rate(mbps);
    if (finish) {
        if (config_get()->stream.bitrate_kbps != mbps * 1000) stream_apply(ST_BITRATE, mbps);
        preview_rate(0);
    } else *steps = DRAG_RATE;
    return ST_BITRATE;
}

static void tap_row_value(int panel, prow_t *r, int row, lv_coord_t x, lv_coord_t y) {
    lv_area_t a;
    int value = -1;
    if (r->kind == ROW_SEG && ui_tap_hit(r->seg.box, x, y)) {
        for (int i = 0; i < r->seg.n; ++i) {
            if (!tap_column(r->seg.lbl[i], x, y, &a)) continue;
            if (i != r->seg.sel) value = i;
            break;
        }
    } else if (r->kind == ROW_METER && ui_tap_hit(r->meter.box, x, y) && tap_column(r->meter.track, x, y, &a)) {
        value = rate_at(&r->meter, &a, x);
        if (value == r->meter.val) return;
    }
    if (value < 0) return; /* Tapping the row title only moves focus. */
    if (panel == SET_PAD) touch_mode_apply(value);
    else {
        stream_apply(row, value);
        refresh_stream();
    }
    home_values_changed();
}

int home_settings_tap(int panel, int row, lv_coord_t x, lv_coord_t y) {
    preview_rate(0);
    if (home_lab_menu_open()) return home_lab_tap(x, y);
    if (g_acc_menu.card) {
        for (int i = 0; i < g_acc_menu.n; ++i) {
            if (!ui_tap_hit(g_acc_menu.rows[i], x, y)) continue;
            ctl_menu_move(&g_acc_menu, i - g_acc_menu.sel);
            account_menu_choose(); /* Sign out still needs confirmation. */
            return -2;
        }
        if (ui_tap_hit(g_acc_menu.card, x, y)) return -1;
        home_settings_menu_close();
        return -2; /* Never send the same tap to the row or tab under the menu. */
    }
    if (panel < 0 || panel >= SET__N || panel != g.shown || !ui_tap_hit(g.panel[panel], x, y)) return -1;
    if (panel == SET_LAB) return home_lab_tap(x, y);
    if (panel == SET_LOG) {
        if (ui_tap_hit(lv_obj_get_parent(g.log_size), x, y)) {
            home_settings_key(panel, &row, LV_KEY_ENTER);
            return 0;
        }
        if (!ui_tap_hit(g.log, x, y)) return -1;
        lv_area_t a;
        lv_obj_get_coords(g.log, &a);
        home_settings_key(panel, &row, y <= (a.y1 + a.y2) / 2 ? LV_KEY_UP : LV_KEY_DOWN);
        return 0; /* At the top, keep the log focused. */
    }
    for (int i = 0; i < g.nrows[panel]; ++i) {
        prow_t *r = &g.rows[panel][i];
        if (r->kind == ROW_INFO || !ui_tap_hit(r->row, x, y)) continue;
        if (r->kind == ROW_SEG || r->kind == ROW_METER) tap_row_value(panel, r, i, x, y);
        else edit_row(panel, i, LV_KEY_ENTER);
        return i;
    }
    return -1;
}

const char *home_settings_caption(int panel) {
    static char buf[64];
    const stream_settings_t *s = &config_get()->stream;
    switch (panel) {
        case SET_STREAM: {
            int preset = preset_index();
            if (preset == PRESET_720P)
                snprintf(buf, sizeof(buf), "720p60" BULLET "H.264" BULLET "%d Mbps", s->bitrate_kbps / 1000);
            else
                snprintf(buf, sizeof(buf), "%s" BULLET "%dp%d" BULLET "%d Mbps", g_preset_opts[preset], s->height,
                         s->fps, g.preview_mbps ? g.preview_mbps : s->bitrate_kbps / 1000);
            return buf;
        }
        case SET_PAD: return input_pad_state() == PAD_ONLINE ? input_pad_name() : "No controller";
        case SET_ACCOUNT: {
            int n = app_psn_account_count();
            if (!n) return "Not signed in";
            if (n == 1) return account_name(0);
            snprintf(buf, sizeof(buf), "%s + %d", account_name(0), n - 1);
            return buf;
        }
        case SET_LOG: return "Last 240 events" BULLET "Time since launch";
        case SET_ABOUT: return "Versions, network, diagnostics";
        case SET_LAB:
            if (config_get()->lab.core) return "Core #54" BULLET "LAN only";
            snprintf(buf, sizeof(buf), "Lab X" BULLET "%s", home_lab_route_name());
            return buf;
    }
    return "";
}

/* for the host tests: whether a Stream row is shown at all (Quality and Bitrate only in Custom) */
bool home_stream_row_visible(int row) {
    return row >= 0 && row < g.nrows[SET_STREAM] && !lv_obj_has_flag(g.rows[SET_STREAM][row].row, LV_OBJ_FLAG_HIDDEN);
}
