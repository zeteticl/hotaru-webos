/* ui/home_lab.c - all experimental controls fit on one TV screen. The arrows move
 * focus without changing settings. OK cycles a choice or changes one switch. */
#include "home_internal.h"
#include "../app.h"
#include "../config/config.h"
#include "../log.h"
#include "benchmark_ui.h"
#include "controls.h"
#include "dialog.h"
#include "motion.h"
#include "tap.h"

#define LAB_TOP      168
#define LAB_HELP_X   744
#define LAB_HELP_H   248
#define LAB_HELP_PAD 32
#define LAB_HEAD_Y   (HOME_PANEL_Y - LAB_TOP - 30)
#define LAB_GRID_Y   (HOME_PANEL_Y - LAB_TOP + 10)
#define LAB_GUTTER   36
#define LAB_W        ((HOME_PANEL_W - LAB_GUTTER) / 2)
#define LAB_H        60
#define LAB_GAP      11
#define LAB_PAD      24
#define LAB_TRACK    74
#define LAB_KNOB     28
#define LAB_INSET    5
#define LAB_CHOICE_W 206
#define LAB_IDLE_OPA 18
#define LAB_FOCUS_MS 130
#define LAB_TEST_H   46

/* Column-major order. The last button resets both columns. */
enum {
    ENGINE,
    PACING,
    ADAPTIVE,
    HEALTH,
    COMPACT,
    TRANSPARENT,
    LOGGING,
    ROUTE,
    REORDER,
    FEEDBACK,
    AUDIO,
    VIDEO,
    UDP,
    RESTORE,
    LAB_COUNT
};
#define LAB_ROWS   (LAB_COUNT / 2)
#define LAB_TEST_Y (LAB_GRID_Y + LAB_ROWS * (LAB_H + LAB_GAP))
enum { LAB_TEST = LAB_COUNT };
_Static_assert(ROUTE == LAB_ROWS && LAB_COUNT % 2 == 0, "Lab needs two equal columns");

static const char *const g_routes[] = { "Auto", "LAN only", "Prefer LAN", "PSN only" };
static const char *const g_windows[] = { "Auto", "8 ms", "16 ms", "24 ms", "32 ms" };
static const struct {
    const char *name;
    const char *help;
} g_options[LAB_COUNT] = {
    [ENGINE] = { "Streaming engine", "Core #54 uses a local PIN pairing on LAN. Choose Lab X for LAN or PSN. Your "
                                     "selection applies on the next connection." },
    [PACING] = { "Improved frame pacing #49", "Keep frames evenly spaced after short delays. Enable Smooth playback in "
                                              "Stream or turn on Adaptive smoothing here." },
    [ADAPTIVE] = { "Adaptive smoothing #52", "Auto adjusts buffering up to 200 ms to smooth out stalls. This can delay "
                                             "controls. Turn it off to restore your manual delay." },
    [HEALTH] = { "Stream Health", "Check the controller, video rate and fps. Drag the panel to move it until you quit. "
                                  "On Resume use L1 or R1, or Up or Down on the remote." },
    [COMPACT] = { "Compact view", "Use a small Stream Health panel. Turn this off to see 60-second trends and detailed "
                                  "readings. Enable Stream Health to see the panel." },
    [TRANSPARENT] = { "Transparent background", "See the game through Stream Health. Turn this off for a solid "
                                                "background if the numbers are hard to read." },
    [LOGGING] = { "Log stream metrics",
                  "Save metrics on this TV in " LOG_PATH ". The first 60 s include pad status every second. "
                  "Off pauses diagnostics and keeps basic connection logs." },
    [ROUTE] = { "Connection", "Auto can try PSN if LAN fails. Prefer LAN retries, then asks before using PSN. LAN only "
                              "and PSN only keep to one route." },
    [REORDER] = { "Packet reordering", "Auto adapts to late packets. A longer wait gives packets more time to arrive, "
                                       "but can delay the picture." },
    [FEEDBACK] = { "Corrected loss reports", "Ignore duplicate packets and give late audio time to arrive before "
                                             "reporting losses. Turn off only to compare the original calculation." },
    [AUDIO] = { "Audio recovery", "Try to reconstruct missing sound using the next packet before concealing the gap." },
    [VIDEO] = { "Extra video recovery",
                "Request a fresh frame after a stall or three decoder rejections to help the picture recover." },
    [UDP] = { "Precise UDP drops #46",
              "Count drops at the Lab X stream socket only. Stream Health shows -- when the TV blocks this reading." },
    [RESTORE] = { "Restore Lab defaults", "Reset both columns after confirmation. Your consoles, accounts and manual "
                                          "stream settings stay saved." },
};

typedef struct {
    lv_obj_t *box, *value, *track, *knob;
    bool *flag;
} lab_cell_t;

static struct {
    lab_cell_t cell[LAB_COUNT];
    lv_obj_t *heading, *detail, *scope, *status, *hint, *test;
    int focus;
} g_lab;

static void lab_help(int i) {
    if (i == LAB_TEST) {
        lv_label_set_text_static(g_lab.hint, "OK / Cross   Open");
        lv_label_set_text_static(g_lab.scope, "TEST MODE");
        lv_label_set_text_static(g_lab.heading, "Stream benchmark");
        lv_label_set_text_static(g_lab.detail,
                                 "Compare both engines on your local network. Choose a quick or full "
                                 "test, or review your last results. No test starts until you press Start.");
        return;
    }
    const bool choice = i == ENGINE || i == ROUTE || i == REORDER;
    const char *action = i < 0          ? "Down   Enter Lab"
                         : i == RESTORE ? "OK / Cross   Review"
                         : choice       ? "OK / Cross   Next value"
                                        : "OK / Cross   Toggle";
    lv_label_set_text_static(g_lab.hint, action);
    const bool saved = config_get()->lab.core && i >= ROUTE && i < RESTORE;
    lv_label_set_text_static(g_lab.scope, i < 0          ? "QUICK GUIDE"
                                          : saved        ? "SAVED FOR LAB X"
                                          : i == RESTORE ? "BOTH COLUMNS"
                                          : i >= ROUTE   ? "LAB X ONLY"
                                                         : "BOTH ENGINES");
    lv_label_set_text_static(g_lab.heading, i < 0 ? "Choose a setting" : g_options[i].name);
    lv_label_set_text_static(g_lab.detail, i < 0 ? "Tap a setting to change it, or move with the arrows and press OK. "
                                                   "The network settings on the right apply only to Lab X."
                                                 : g_options[i].help);
}

static void build_help(lv_obj_t *panel) {
    lv_obj_t *box = ctl_rect(panel, HOME_PANEL_W - LAB_HELP_X, LAB_HELP_H, 28, COL_SHADE, LV_OPA_20);
    lv_obj_set_x(box, LAB_HELP_X);
    lv_obj_set_style_pad_all(box, LAB_HELP_PAD, 0);
    g_lab.scope = ctl_label(box, FONT_SMALL, COL_PSN_HI, "");
    lv_obj_set_style_text_letter_space(g_lab.scope, 2, 0);
    g_lab.hint = ctl_label(box, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_align(g_lab.hint, LV_ALIGN_TOP_RIGHT, 0, -3);
    g_lab.heading = ctl_label(box, FONT_TITLE, COL_TEXT, "");
    lv_obj_set_y(g_lab.heading, 38);
    g_lab.detail = ctl_label(box, FONT_BODY, COL_SUBTLE, "");
    lv_obj_set_y(g_lab.detail, 92);
    lv_obj_set_width(g_lab.detail, HOME_PANEL_W - LAB_HELP_X - 2 * LAB_HELP_PAD);
    lv_label_set_long_mode(g_lab.detail, LV_LABEL_LONG_WRAP);
}

static void build_cell(lv_obj_t *panel, int i, bool *flag) {
    lab_cell_t *cell = &g_lab.cell[i];
    cell->flag = flag;
    lv_obj_t *box = cell->box = ctl_rect(panel, LAB_W, LAB_H, 17, COL_FROST, LAB_IDLE_OPA);
    lv_obj_set_pos(box, i / LAB_ROWS * (LAB_W + LAB_GUTTER), LAB_GRID_Y + (i % LAB_ROWS) * (LAB_H + LAB_GAP));
    ctl_outline(box, 3, 2);
    lv_obj_t *name = ctl_label(box, FONT_BODY, i == RESTORE ? COL_WARN : COL_TEXT, g_options[i].name);
    lv_obj_align(name, LV_ALIGN_LEFT_MID, LAB_PAD, 0);
    if (flag) {
        cell->track = ctl_rect(box, LAB_TRACK, LAB_KNOB + 2 * LAB_INSET, LV_RADIUS_CIRCLE, COL_TRACK, LV_OPA_COVER);
        lv_obj_align(cell->track, LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
        cell->knob = ctl_rect(cell->track, LAB_KNOB, LAB_KNOB, LV_RADIUS_CIRCLE, COL_FROST, LV_OPA_COVER);
        lv_obj_set_y(cell->knob, LAB_INSET);
        cell->value = ctl_label(box, FONT_CAPTION, COL_SUBTLE, "");
        lv_obj_align(cell->value, LV_ALIGN_RIGHT_MID, -LAB_PAD - LAB_TRACK - 16, 0);
    } else if (i == RESTORE) {
        lv_obj_align(ctl_label(box, FONT_BODY, COL_WARN, LV_SYMBOL_REFRESH), LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
    } else {
        lv_obj_t *pill = ctl_rect(box, LAB_CHOICE_W, 42, LV_RADIUS_CIRCLE, COL_SHADE, LV_OPA_30);
        lv_obj_align(pill, LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
        cell->value = ctl_label(pill, FONT_BODY, COL_PSN_HI, "");
        lv_obj_center(cell->value);
    }
}

void home_lab_build(lv_obj_t *panel) {
    lab_settings_t *lab = &config_get()->lab;
    bool *flags[LAB_COUNT] = { [PACING] = &lab->improved,         [ADAPTIVE] = &lab->adaptive,
                               [HEALTH] = &lab->overlay,          [COMPACT] = &lab->compact,
                               [TRANSPARENT] = &lab->transparent, [LOGGING] = &lab->logging,
                               [FEEDBACK] = &lab->feedback,       [AUDIO] = &lab->audio_fec,
                               [VIDEO] = &lab->recovery,          [UDP] = &lab->udp_exact };
    lv_obj_set_y(panel, LAB_TOP);
    lv_obj_set_height(panel, LAB_TEST_Y + LAB_TEST_H);
    g_lab.focus = -1;
    build_help(panel);
    const char *const headers[] = { "PLAYBACK & MONITORING", "CONNECTION & RECOVERY" };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *h = ctl_label(panel, FONT_CAPTION, COL_PSN_HI, headers[i]);
        lv_obj_set_style_text_letter_space(h, 2, 0);
        lv_obj_set_pos(h, i * (LAB_W + LAB_GUTTER) + 3, LAB_HEAD_Y);
    }
    g_lab.status = ctl_label(panel, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_align(g_lab.status, LV_ALIGN_TOP_RIGHT, -3, LAB_HEAD_Y);
    for (int i = 0; i < LAB_COUNT; i++) build_cell(panel, i, flags[i]);
    g_lab.test = ctl_rect(panel, LAB_W, LAB_TEST_H, R_MD, COL_PSN_DEEP, LV_OPA_60);
    lv_obj_set_y(g_lab.test, LAB_TEST_Y);
    ctl_outline(g_lab.test, 3, 2);
    lv_obj_t *tag = ctl_label(g_lab.test, FONT_CAPTION, COL_PSN_HI, "TEST MODE");
    lv_obj_set_style_text_letter_space(tag, 2, 0);
    lv_obj_align(tag, LV_ALIGN_LEFT_MID, LAB_PAD, 0);
    lv_obj_center(ctl_label(g_lab.test, FONT_BODY, COL_TEXT, "Stream benchmark"));
    lv_obj_align(ctl_label(g_lab.test, FONT_BODY, COL_TEXT, LV_SYMBOL_RIGHT), LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
    home_lab_refresh();
}

const char *home_lab_route_name(void) { return g_routes[config_get()->lab.route]; }

void home_lab_refresh(void) {
    const lab_settings_t *lab = &config_get()->lab;
    lv_label_set_text_static(g_lab.cell[ENGINE].value, lab->core ? "Core #54" : "Lab X");
    lv_label_set_text_static(g_lab.cell[ROUTE].value, home_lab_route_name());
    lv_label_set_text_static(g_lab.cell[REORDER].value, g_windows[lab->reorder_ms / 8]);
    lv_label_set_text_static(g_lab.status, lab->core ? "Saved for Lab X" : "Lab X only");
    for (int i = 0; i < LAB_COUNT; i++) {
        lab_cell_t *cell = &g_lab.cell[i];
        if (!cell->flag) continue;
        bool on = *cell->flag;
        lv_label_set_text_static(cell->value, on ? "On" : "Off");
        bool saved = lab->core && i >= ROUTE;
        lv_obj_set_style_bg_color(cell->track, C(!on ? COL_DIM : saved ? COL_PSN_DEEP : COL_ACCENT), 0);
        lv_obj_set_x(cell->knob, on ? LAB_TRACK - LAB_INSET - LAB_KNOB : LAB_INSET);
    }
    lab_help(g_lab.focus);
}

void home_lab_focus(int row) {
    if (g_lab.focus == row) return;
    if (row == LAB_TEST || g_lab.focus == LAB_TEST) {
        motion_to(g_lab.test, MO_OUTLINE_OPA, row == LAB_TEST ? LV_OPA_COVER : LV_OPA_TRANSP, LAB_FOCUS_MS, 0, NULL);
        motion_to(g_lab.test, MO_BG_OPA, row == LAB_TEST ? LV_OPA_COVER : LV_OPA_60, LAB_FOCUS_MS, 0, NULL);
    }
    for (int i = 0; i < LAB_COUNT; i++) {
        if (i != row && i != g_lab.focus) continue;
        motion_to(g_lab.cell[i].box, MO_OUTLINE_OPA, i == row ? LV_OPA_COVER : LV_OPA_TRANSP, LAB_FOCUS_MS, 0, NULL);
        motion_to(g_lab.cell[i].box, MO_BG_OPA, i == row ? LV_OPA_20 : LAB_IDLE_OPA, LAB_FOCUS_MS, 0, NULL);
    }
    g_lab.focus = row;
    lab_help(row);
}

static void lab_save(void) {
    app_settings_changed();
    home_settings_lab_changed();
}

static void restore_lab(void *user) {
    (void)user;
    config_reset_lab();
    lab_save();
}

bool home_lab_key(int *row, uint32_t key) {
    int i = *row;
    if (i == LAB_TEST) {
        if (key == LV_KEY_UP) *row = LOGGING;
        else if (key == LV_KEY_ENTER) ui_bench_open();
        return true;
    }
    if (key == LV_KEY_DOWN && i == LOGGING) {
        *row = LAB_TEST;
        return true;
    }
    if (key == LV_KEY_UP) {
        if (i % LAB_ROWS == 0) return false;
        --*row;
    } else if (key == LV_KEY_DOWN && i % LAB_ROWS < LAB_ROWS - 1) ++*row;
    else if (key == LV_KEY_LEFT && i >= LAB_ROWS) *row -= LAB_ROWS;
    else if (key == LV_KEY_RIGHT && i < LAB_ROWS) *row += LAB_ROWS;
    else if (key == LV_KEY_ENTER) {
        lab_settings_t *lab = &config_get()->lab;
        if (i == RESTORE) {
            ui_confirm_restore("Restore Lab defaults?",
                               "Select Lab X, enable logging and reset both columns. Pairings, accounts and manual "
                               "stream settings stay saved.",
                               restore_lab);
            return true;
        }
        if (i == ENGINE) lab->core = !lab->core;
        else if (i == ROUTE) lab->route = (lab->route + 1) % (int)(sizeof(g_routes) / sizeof(g_routes[0]));
        else if (i == REORDER)
            lab->reorder_ms = (lab->reorder_ms + 8) % (8 * (int)(sizeof(g_windows) / sizeof(g_windows[0])));
        else *g_lab.cell[i].flag = !*g_lab.cell[i].flag;
        lab_save();
    }
    return true;
}

int home_lab_tap(lv_coord_t x, lv_coord_t y) {
    if (ui_tap_hit(g_lab.test, x, y)) {
        ui_bench_open();
        return LAB_TEST;
    }
    for (int i = 0; i < LAB_COUNT; ++i) {
        if (!ui_tap_hit(g_lab.cell[i].box, x, y)) continue;
        home_lab_key(&i, LV_KEY_ENTER); /* Restore still opens its confirmation dialog. */
        return i;
    }
    return -1;
}
