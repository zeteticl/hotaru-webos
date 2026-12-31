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

#define LAB_TOP           168
#define LAB_HELP_X        744
#define LAB_HELP_H        248
#define LAB_HELP_PAD      32
#define LAB_HEAD_Y        (HOME_PANEL_Y - LAB_TOP - 30)
#define LAB_GRID_Y        (HOME_PANEL_Y - LAB_TOP + 10)
#define LAB_GUTTER        18
#define LAB_PERF_W        390
#define LAB_PERF_X        (HOME_PANEL_W - LAB_PERF_W)
#define LAB_W             ((LAB_PERF_X - 2 * LAB_GUTTER) / 2)
#define LAB_H             60
#define LAB_PERF_H        88
#define LAB_PERF_PAD      16
#define LAB_PERF_TITLE_Y  8
#define LAB_PERF_OFFSET   17
#define LAB_RADIUS        17
#define LAB_GAP           11
#define LAB_PAD           24
#define LAB_TRACK         74
#define LAB_KNOB          28
#define LAB_INSET         5
#define LAB_CHOICE_W      206
#define LAB_IDLE_OPA      18
#define LAB_FOCUS_MS      70
#define LAB_LITE_FOCUS_MS 40
#define LAB_FOOT_H        46
#define LAB_FOOT_GAP      20
#define LAB_OPTIMIZE_W    240
#define LAB_TEST_X        (LAB_OPTIMIZE_W + LAB_FOOT_GAP)
#define LAB_TEST_W        340
#define LAB_MODE_X        (LAB_TEST_X + LAB_TEST_W + LAB_FOOT_GAP)
#define LAB_MODE_W        446
#define LAB_MONITOR_X     (LAB_MODE_X + LAB_MODE_W + LAB_FOOT_GAP)
#define LAB_MONITOR_W     326 /* Leave the Select and Back hints clear at the right edge. */
#define LAB_MODE_PILL_W   156
#define LAB_RING_W        3
#define LAB_RING_PAD      2

#define OPT_W         1104
#define OPT_H         640
#define OPT_PAD       40
#define OPT_SUMMARY_Y 88
#define OPT_ROW_Y     180
#define OPT_ROW_H     112
#define OPT_ROW_GAP   20
#define OPT_ROW_W     (OPT_W - 2 * OPT_PAD)
#define OPT_CAUTION_Y 452
#define OPT_CANCEL_Y  544
#define OPT_CANCEL_W  320
#define OPT_CANCEL_H  60

/* Keep the existing focus IDs. Optimize sits immediately left of Stream benchmark. */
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
    LAB_TEST,
    LAB_UI_MODE,
    LAB_UI_MONITOR,
    LAB_BUFFER,
    LAB_MENU,
    LAB_SLEEP,
    LAB_SCHEDULE,
    LAB_STATS,
    LAB_OPTIMIZE,
    LAB_COUNT
};
#define LAB_ROWS   (LAB_TEST / 2)
#define LAB_FOOT_Y (LAB_GRID_Y + LAB_ROWS * (LAB_H + LAB_GAP))
_Static_assert(ROUTE == LAB_ROWS && LAB_TEST % 2 == 0, "Lab needs two equal columns");
_Static_assert((LAB_STATS - LAB_BUFFER + 1) * (LAB_PERF_H + LAB_GAP) <= LAB_FOOT_Y - LAB_GRID_Y,
               "Keep performance controls above the footer");
_Static_assert(LAB_TOP + LAB_FOOT_Y + LAB_FOOT_H + LAB_RING_W + LAB_RING_PAD <= 1080 - HOME_SAFE_Y,
               "Keep bottom buttons in the safe area");

static const char *const g_routes[] = { "Auto", "LAN only", "Prefer LAN", "PSN only" };
static const char *const g_windows[] = { "Auto", "8 ms", "16 ms", "24 ms", "32 ms" };
static const char *const g_ui_modes[] = { [UI_NORMAL] = "Normal", [UI_LITE] = "Lite", [UI_MINIMAL] = "Minimal" };
static const char *const g_context[LAB_COUNT] = {
    [LAB_BUFFER] = "Applies on restart", [LAB_MENU] = "In-game menu", [LAB_SLEEP] = "Home only",
    [LAB_SCHEDULE] = "Stream playback",  [LAB_STATS] = "Stream log",
};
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
                  "Save metrics on this TV in " LOG_PATH ". The file restarts at 1 MiB or on launch. "
                  "Off keeps basic connection and error logs." },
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
    [RESTORE] = { "Restore Lab defaults", "Reset all Lab settings after confirmation. Keep your pairings, accounts "
                                          "and manual stream settings. Buffer changes apply on restart." },
    [LAB_TEST] = { "Stream benchmark", "Compare both engines on your local network. Choose a quick or full test, "
                                       "or review your last results. No test starts until you press Start." },
    [LAB_UI_MODE] = { "UI performance", "Normal keeps all effects. Lite reduces shadows and uses faster transitions. "
                                        "Minimal switches instantly and keeps drag controls." },
    [LAB_UI_MONITOR] = { "UI monitor", "Show UI timing, CPU and memory every 5 s on Home and Settings. "
                                       "The monitor hides during play and writes no log." },
    [LAB_BUFFER] = { "Single framebuffer", "Use one screen buffer to save memory. Quit and reopen Hotaru after "
                                           "changing this setting. Turn it off if the menu flickers." },
    [LAB_MENU] = { "Adaptive menu refresh", "Redraw the in-game menu less often when it is still. Turn this off "
                                            "if the menu flickers or leaves trails." },
    [LAB_SLEEP] = { "Adaptive idle sleep", "Wait longer between updates when Home is idle. Turn this off if the "
                                           "first button press feels slow." },
    [LAB_SCHEDULE] = { "Improved frame scheduling", "Adjust buffering when frames keep arriving more slowly than "
                                                    "requested. Works with manual or automatic smoothing." },
    [LAB_STATS] = { "Extended performance stats", "Log CPU, memory, temperature when available, video wait times and "
                                                  "audio drops on this TV. Turn off for a smaller log." },
    [LAB_OPTIMIZE] = { "Optimize", "Compare Normal and Aggressive before applying five performance settings. "
                                   "Your stream quality, engine and diagnostics stay the same." },
};

typedef struct {
    lv_obj_t *box, *value, *track, *knob;
    bool *flag;
} lab_cell_t;

static struct {
    lab_cell_t cell[LAB_COUNT];
    lv_obj_t *parent, *heading, *detail, *scope, *status, *hint, *schedule_note, *stats_note;
    int focus;
} g_lab;

static void lab_help(int i) {
    const bool choice = i == ENGINE || i == ROUTE || i == REORDER || i == LAB_UI_MODE;
    const char *action = i < 0                                ? "Down   Enter Lab"
                         : i == RESTORE                       ? "OK / Cross   Review"
                         : i == LAB_TEST || i == LAB_OPTIMIZE ? "OK / Cross   Open"
                         : choice                             ? "OK / Cross   Next value"
                                                              : "OK / Cross   Toggle";
    lv_label_set_text_static(g_lab.hint, action);
    const bool saved = config_get()->lab.core && i >= ROUTE && i < RESTORE;
    lv_label_set_text_static(g_lab.scope, i < 0               ? "QUICK GUIDE"
                                          : saved             ? "SAVED FOR LAB X"
                                          : i == RESTORE      ? "ALL LAB SETTINGS"
                                          : i == LAB_TEST     ? "TEST MODE"
                                          : i == LAB_OPTIMIZE ? "PERFORMANCE OPTIONS"
                                          : i == LAB_BUFFER   ? "RESTART REQUIRED"
                                          : i == LAB_MENU     ? "IN-GAME MENU"
                                          : i >= LAB_SCHEDULE ? "BOTH ENGINES"
                                          : i > LAB_TEST      ? "HOME"
                                          : i >= ROUTE        ? "LAB X ONLY"
                                                              : "BOTH ENGINES");
    lv_label_set_text_static(g_lab.heading, i < 0 ? "Choose a setting" : g_options[i].name);
    const char *detail = i < 0 ? "Tap a setting, or move with the arrows and press OK. The network options in the "
                                 "middle apply only to Lab X."
                               : g_options[i].help;
    if (i == LAB_SCHEDULE && !config_get()->lab.adaptive && !config_get()->stream.smooth_ms)
        detail = "Frame scheduling needs smoothing. Turn on Smooth playback in Stream or Adaptive smoothing "
                 "here to use this option.";
    if (i == LAB_STATS && !config_get()->lab.logging)
        detail = "Log stream metrics is off. Turn it on in the left column to let this option record video wait "
                 "times and audio drops.";
    if (i == LAB_OPTIMIZE) {
        const lab_settings_t *lab = &config_get()->lab;
        if (lab->adaptive_menu && lab->idle_sleep) {
            if (lab->ui_mode == UI_LITE && !lab->single_framebuffer && !lab->improved_schedule)
                detail = "Your settings match Normal. Quit and reopen Hotaru if you changed Single framebuffer.";
            if (lab->ui_mode == UI_MINIMAL && lab->single_framebuffer && lab->improved_schedule)
                detail = "Your settings match Aggressive. Quit and reopen Hotaru if you changed Single framebuffer.";
        }
    }
    lv_label_set_text_static(g_lab.detail, detail);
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
    static const struct {
        lv_coord_t x, w;
    } footer[] = { { LAB_TEST_X, LAB_TEST_W }, { LAB_MODE_X, LAB_MODE_W }, { LAB_MONITOR_X, LAB_MONITOR_W } };
    _Static_assert(sizeof(footer) / sizeof(footer[0]) == LAB_BUFFER - LAB_TEST, "One rectangle per bottom button");
    lab_cell_t *cell = &g_lab.cell[i];
    cell->flag = flag;
    bool perf = i >= LAB_BUFFER && i <= LAB_STATS, bottom = i >= LAB_TEST && !perf;
    lv_coord_t x, y, w, h;
    if (perf) {
        x = LAB_PERF_X;
        y = LAB_GRID_Y + (i - LAB_BUFFER) * (LAB_PERF_H + LAB_GAP);
        w = LAB_PERF_W;
        h = LAB_PERF_H;
    } else if (i == LAB_OPTIMIZE) {
        x = 0;
        y = LAB_FOOT_Y;
        w = LAB_OPTIMIZE_W;
        h = LAB_FOOT_H;
    } else if (bottom) {
        x = footer[i - LAB_TEST].x;
        y = LAB_FOOT_Y;
        w = footer[i - LAB_TEST].w;
        h = LAB_FOOT_H;
    } else {
        x = i / LAB_ROWS * (LAB_W + LAB_GUTTER);
        y = LAB_GRID_Y + (i % LAB_ROWS) * (LAB_H + LAB_GAP);
        w = LAB_W;
        h = LAB_H;
    }
    bool action = i == LAB_TEST || i == LAB_OPTIMIZE;
    lv_obj_t *box = cell->box = ctl_rect(panel, w, h, bottom ? R_MD : LAB_RADIUS, action ? COL_PSN_DEEP : COL_FROST,
                                         action ? LV_OPA_60 : LAB_IDLE_OPA);
    lv_obj_set_pos(box, x, y);
    ctl_outline(box, LAB_RING_W, LAB_RING_PAD);
    if (action) {
        lv_obj_align(ctl_label(box, FONT_BODY, COL_TEXT, g_options[i].name), LV_ALIGN_LEFT_MID, LAB_PAD, 0);
        lv_obj_align(ctl_label(box, FONT_BODY, COL_TEXT, LV_SYMBOL_RIGHT), LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
        return;
    }
    lv_obj_t *name = ctl_label(box, FONT_BODY, i == RESTORE ? COL_WARN : COL_TEXT, g_options[i].name);
    if (perf) {
        lv_obj_set_pos(name, LAB_PERF_PAD, LAB_PERF_TITLE_Y);
        lv_obj_t *note = ctl_label(box, FONT_CAPTION, COL_SUBTLE, g_context[i]);
        lv_obj_align(note, LV_ALIGN_LEFT_MID, LAB_PERF_PAD, LAB_PERF_OFFSET);
        if (i == LAB_SCHEDULE) g_lab.schedule_note = note;
        if (i == LAB_STATS) g_lab.stats_note = note;
    } else lv_obj_align(name, LV_ALIGN_LEFT_MID, LAB_PAD, 0);
    if (flag) {
        lv_coord_t pad = perf ? LAB_PERF_PAD : LAB_PAD;
        lv_coord_t offset = perf ? LAB_PERF_OFFSET : 0;
        cell->track = ctl_rect(box, LAB_TRACK, LAB_KNOB + 2 * LAB_INSET, LV_RADIUS_CIRCLE, COL_TRACK, LV_OPA_COVER);
        lv_obj_align(cell->track, LV_ALIGN_RIGHT_MID, -pad, offset);
        cell->knob = ctl_rect(cell->track, LAB_KNOB, LAB_KNOB, LV_RADIUS_CIRCLE, COL_FROST, LV_OPA_COVER);
        lv_obj_set_y(cell->knob, LAB_INSET);
        cell->value = ctl_label(box, FONT_CAPTION, COL_SUBTLE, "");
        lv_obj_align(cell->value, LV_ALIGN_RIGHT_MID, -pad - LAB_TRACK - 16, offset);
    } else if (i == RESTORE) {
        lv_obj_align(ctl_label(box, FONT_BODY, COL_WARN, LV_SYMBOL_REFRESH), LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
    } else {
        lv_obj_t *pill = ctl_rect(box, bottom ? LAB_MODE_PILL_W : LAB_CHOICE_W, bottom ? LAB_KNOB + 2 * LAB_INSET : 42,
                                  LV_RADIUS_CIRCLE, COL_SHADE, LV_OPA_30);
        lv_obj_align(pill, LV_ALIGN_RIGHT_MID, -LAB_PAD, 0);
        cell->value = ctl_label(pill, FONT_BODY, COL_PSN_HI, "");
        lv_obj_center(cell->value);
    }
}

void home_lab_build(lv_obj_t *panel) {
    lab_settings_t *lab = &config_get()->lab;
    g_lab.parent = lv_obj_get_parent(panel);
    bool *flags[LAB_COUNT] = { [PACING] = &lab->improved,
                               [ADAPTIVE] = &lab->adaptive,
                               [HEALTH] = &lab->overlay,
                               [COMPACT] = &lab->compact,
                               [TRANSPARENT] = &lab->transparent,
                               [LOGGING] = &lab->logging,
                               [FEEDBACK] = &lab->feedback,
                               [AUDIO] = &lab->audio_fec,
                               [VIDEO] = &lab->recovery,
                               [UDP] = &lab->udp_exact,
                               [LAB_UI_MONITOR] = &lab->ui_monitor,
                               [LAB_BUFFER] = &lab->single_framebuffer,
                               [LAB_MENU] = &lab->adaptive_menu,
                               [LAB_SLEEP] = &lab->idle_sleep,
                               [LAB_SCHEDULE] = &lab->improved_schedule,
                               [LAB_STATS] = &lab->extended_stats };
    lv_obj_set_y(panel, LAB_TOP);
    lv_obj_set_height(panel, LAB_FOOT_Y + LAB_FOOT_H);
    g_lab.focus = -1;
    build_help(panel);
    const char *const headers[] = { "PLAYBACK & MONITORING", "CONNECTION & RECOVERY", "PERFORMANCE OPTIONS" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *h = ctl_label(panel, FONT_CAPTION, COL_PSN_HI, headers[i]);
        lv_obj_set_style_text_letter_space(h, 2, 0);
        lv_obj_set_pos(h, i * (LAB_W + LAB_GUTTER) + 3, LAB_HEAD_Y);
    }
    g_lab.status = ctl_label(panel, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_align(g_lab.status, LV_ALIGN_TOP_RIGHT, -LAB_PERF_W - LAB_GUTTER - 3, LAB_HEAD_Y);
    for (int i = 0; i < LAB_COUNT; i++) build_cell(panel, i, flags[i]);
    home_lab_refresh();
}

const char *home_lab_route_name(void) { return g_routes[config_get()->lab.route]; }

void home_lab_refresh(void) {
    const lab_settings_t *lab = &config_get()->lab;
    lv_label_set_text_static(g_lab.cell[ENGINE].value, lab->core ? "Core #54" : "Lab X");
    lv_label_set_text_static(g_lab.cell[ROUTE].value, home_lab_route_name());
    lv_label_set_text_static(g_lab.cell[REORDER].value, g_windows[lab->reorder_ms / 8]);
    lv_label_set_text_static(g_lab.cell[LAB_UI_MODE].value, g_ui_modes[lab->ui_mode]);
    lv_label_set_text_static(g_lab.status, lab->core ? "Saved for Lab X" : "Lab X only");
    bool idle = lab->improved_schedule && !lab->adaptive && !config_get()->stream.smooth_ms;
    lv_label_set_text_static(g_lab.schedule_note, idle ? "Needs smoothing" : g_context[LAB_SCHEDULE]);
    lv_obj_set_style_text_color(g_lab.schedule_note, C(idle ? COL_WARN : COL_SUBTLE), 0);
    bool paused = lab->extended_stats && !lab->logging;
    lv_label_set_text_static(g_lab.stats_note, paused ? "Logging paused" : g_context[LAB_STATS]);
    lv_obj_set_style_text_color(g_lab.stats_note, C(paused ? COL_WARN : COL_SUBTLE), 0);
    for (int i = 0; i < LAB_COUNT; i++) {
        lab_cell_t *cell = &g_lab.cell[i];
        if (!cell->flag) continue;
        bool on = *cell->flag;
        lv_label_set_text_static(cell->value, on ? "On" : "Off");
        bool saved =
            (lab->core && i >= ROUTE && i < RESTORE) || (i == LAB_STATS && paused) || (i == LAB_SCHEDULE && idle);
        lv_obj_set_style_bg_color(cell->track, C(!on ? COL_DIM : saved ? COL_PSN_DEEP : COL_ACCENT), 0);
        lv_obj_set_x(cell->knob, on ? LAB_TRACK - LAB_INSET - LAB_KNOB : LAB_INSET);
    }
    lab_help(g_lab.focus);
}

static void cell_focus(int i, bool on, uint32_t ms) {
    if (i < 0 || i >= LAB_COUNT) return;
    lv_obj_t *box = g_lab.cell[i].box;
    bool action = i == LAB_TEST || i == LAB_OPTIMIZE;
    lv_opa_t bg = action ? (on ? LV_OPA_COVER : LV_OPA_60) : (on ? LV_OPA_20 : LAB_IDLE_OPA);
    motion_to(box, MO_OUTLINE_OPA, on ? LV_OPA_COVER : LV_OPA_TRANSP, ms, 0, NULL);
    motion_to(box, MO_BG_OPA, bg, ms, 0, NULL);
}

void home_lab_focus(int row) {
    if (row < 0 || row >= LAB_COUNT) row = -1;
    if (g_lab.focus == row) return;
    int mode = config_get()->lab.ui_mode;
    uint32_t ms = mode == UI_MINIMAL ? 0 : mode == UI_LITE ? LAB_LITE_FOCUS_MS : LAB_FOCUS_MS;
    cell_focus(g_lab.focus, false, ms);
    cell_focus(row, true, ms);
    g_lab.focus = row;
    lab_help(row);
}

static void apply_ui_mode(void) {
    /* A quick OK can change the mode while a previous focus transition is still running. */
    for (int i = 0; i < LAB_COUNT; ++i) cell_focus(i, i == g_lab.focus, 0);
    home_ui_mode_changed();
}

static void lab_save(void) {
    app_settings_changed();
    home_settings_lab_changed();
}

/* Both profiles and their shared effects stay visible, including before a touch selection. */
enum { OPT_NORMAL, OPT_AGGRESSIVE, OPT_CANCEL, OPT_COUNT };
static struct {
    lv_obj_t *root, *card, *row[OPT_COUNT];
    int selected;
} g_opt;

static void optimize_focus(int selected) {
    g_opt.selected = selected;
    for (int i = 0; i < OPT_COUNT; ++i) {
        bool on = i == selected;
        lv_obj_set_style_outline_opa(g_opt.row[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(g_opt.row[i], C(on ? COL_PSN_DEEP : COL_FROST), 0);
        lv_obj_set_style_bg_opa(g_opt.row[i], on ? LV_OPA_COVER : LV_OPA_10, 0);
    }
}

static void optimize_row(int mode, const char *name, const char *ui, const char *detail) {
    lv_obj_t *row = g_opt.row[mode] = ctl_rect(g_opt.card, OPT_ROW_W, OPT_ROW_H, R_MD, COL_FROST, LV_OPA_10);
    lv_obj_set_pos(row, OPT_PAD, OPT_ROW_Y + mode * (OPT_ROW_H + OPT_ROW_GAP));
    ctl_outline(row, LAB_RING_W, LAB_RING_PAD);
    lv_obj_set_pos(ctl_label(row, FONT_HEADING, COL_TEXT, name), SP_XL, SP_L);
    lv_obj_align(ctl_label(row, FONT_CAPTION, COL_TEXT, ui), LV_ALIGN_TOP_RIGHT, -SP_XL, SP_XL);
    lv_obj_align(ctl_label(row, FONT_BODY, COL_TEXT, detail), LV_ALIGN_BOTTOM_LEFT, SP_XL, -SP_XL);
}

static void optimize_open(void) {
    ui_tap_cancel();
    g_opt.root = ctl_rect(g_lab.parent, LV_PCT(100), LV_PCT(100), 0, COL_SHADE, LV_OPA_70);
    lv_obj_t *card = g_opt.card = ctl_rect(g_opt.root, OPT_W, OPT_H, SP_2XL, COL_SHEET, LV_OPA_COVER);
    lv_obj_center(card);
    lv_obj_set_pos(ctl_label(card, FONT_TITLE, COL_TEXT, "Optimize"), OPT_PAD, SP_2XL);
    lv_obj_align(ctl_label(card, FONT_CAPTION, COL_PSN_HI, "OK / Cross   Select     Back   Cancel"), LV_ALIGN_TOP_RIGHT,
                 -OPT_PAD, OPT_PAD);
    lv_obj_t *summary = ctl_label(card, FONT_BODY, COL_SUBTLE,
                                  "Both modes turn on Adaptive menu refresh and Adaptive idle sleep.\n"
                                  "Your engine, connection, video quality and diagnostics stay the same.");
    lv_obj_set_pos(summary, OPT_PAD, OPT_SUMMARY_Y);
    optimize_row(OPT_NORMAL, "Normal", "Lite UI" BULLET "Shorter transitions",
                 "Turn off Single framebuffer and Improved frame scheduling.");
    optimize_row(OPT_AGGRESSIVE, "Aggressive", "Minimal UI" BULLET "Instant transitions",
                 "Turn on Single framebuffer and Improved frame scheduling.");
    lv_obj_set_pos(ctl_label(card, FONT_BODY, COL_WARN, "Quit and reopen Hotaru if Single framebuffer changes."),
                   OPT_PAD, OPT_CAUTION_Y);
    lv_obj_set_pos(
        ctl_label(card, FONT_BODY, COL_SUBTLE, "Frame scheduling needs Smooth playback or Adaptive smoothing."),
        OPT_PAD, OPT_CAUTION_Y + OPT_PAD);
    lv_obj_t *cancel = g_opt.row[OPT_CANCEL] = ctl_rect(card, OPT_CANCEL_W, OPT_CANCEL_H, R_MD, COL_FROST, LV_OPA_10);
    lv_obj_align(cancel, LV_ALIGN_TOP_MID, 0, OPT_CANCEL_Y);
    ctl_outline(cancel, LAB_RING_W, LAB_RING_PAD);
    lv_obj_center(ctl_label(cancel, FONT_BODY, COL_TEXT, "Cancel"));
    optimize_focus(OPT_NORMAL);
}

bool home_lab_menu_open(void) { return g_opt.root != NULL; }

void home_lab_menu_close(void) {
    if (!g_opt.root) return;
    ui_tap_cancel();
    lv_obj_del(g_opt.root);
    g_opt.root = NULL;
}

static void optimize_choose(int mode) {
    home_lab_menu_close();
    if (mode == OPT_CANCEL) return;
    lab_settings_t *lab = &config_get()->lab;
    bool aggressive = mode == OPT_AGGRESSIVE;
    lab->ui_mode = aggressive ? UI_MINIMAL : UI_LITE;
    lab->adaptive_menu = true;
    lab->idle_sleep = true;
    lab->single_framebuffer = aggressive;
    lab->improved_schedule = aggressive;
    apply_ui_mode();
    lab_save();
}

static void restore_lab(void *user) {
    (void)user;
    config_reset_lab();
    apply_ui_mode();
    lab_save();
}

static void activate(int i) {
    if (i == LAB_OPTIMIZE) {
        optimize_open();
        return;
    }
    if (i == LAB_TEST) {
        ui_bench_open();
        return;
    }
    if (i == RESTORE) {
        ui_confirm_restore(
            "Restore Lab defaults?",
            "Restore Lab X, logging and Normal UI. Turn off UI monitor and all five performance options. "
            "Keep pairings, accounts and manual stream settings. Restart for buffer changes.",
            restore_lab);
        return;
    }
    lab_settings_t *lab = &config_get()->lab;
    if (i == ENGINE) lab->core = !lab->core;
    else if (i == ROUTE) lab->route = (lab->route + 1) % (int)(sizeof(g_routes) / sizeof(g_routes[0]));
    else if (i == REORDER)
        lab->reorder_ms = (lab->reorder_ms + 8) % (8 * (int)(sizeof(g_windows) / sizeof(g_windows[0])));
    else if (i == LAB_UI_MODE) {
        lab->ui_mode = lab->ui_mode == UI_MINIMAL ? UI_NORMAL : lab->ui_mode + 1;
        apply_ui_mode();
    } else *g_lab.cell[i].flag = !*g_lab.cell[i].flag;
    lab_save();
}

/* Match the centres of the seven network rows and five taller performance cards. */
static int nearest_row(int index, int from_h, int to_h) {
    int centre = index * (from_h + LAB_GAP) + from_h / 2;
    return (centre + LAB_GAP / 2) / (to_h + LAB_GAP);
}

bool home_lab_key(int *row, uint32_t key) {
    if (home_lab_menu_open()) {
        if (key == LV_KEY_UP && g_opt.selected > OPT_NORMAL) optimize_focus(g_opt.selected - 1);
        else if (key == LV_KEY_DOWN && g_opt.selected < OPT_CANCEL) optimize_focus(g_opt.selected + 1);
        else if (key == LV_KEY_ENTER) optimize_choose(g_opt.selected);
        else if (key == LV_KEY_ESC) home_lab_menu_close();
        return true;
    }
    int i = *row;
    if (i < 0 || i >= LAB_COUNT) return false;
    if (key == LV_KEY_ENTER) activate(i);
    else if (i == LAB_OPTIMIZE) {
        if (key == LV_KEY_UP) *row = LOGGING;
        else if (key == LV_KEY_RIGHT) *row = LAB_TEST;
    } else if (i >= LAB_BUFFER) {
        if (key == LV_KEY_UP) {
            if (i == LAB_BUFFER) return false;
            --*row;
        } else if (key == LV_KEY_DOWN) *row = i == LAB_STATS ? LAB_UI_MONITOR : i + 1;
        else if (key == LV_KEY_LEFT) *row = ROUTE + nearest_row(i - LAB_BUFFER, LAB_PERF_H, LAB_H);
    } else if (i >= LAB_TEST) {
        if (key == LV_KEY_UP) *row = i == LAB_TEST ? LOGGING : RESTORE;
        else if (key == LV_KEY_RIGHT && i < LAB_UI_MONITOR) ++*row;
        else if (key == LV_KEY_LEFT) *row = i == LAB_TEST ? LAB_OPTIMIZE : i - 1;
    } else if (key == LV_KEY_UP) {
        if (i % LAB_ROWS == 0) return false;
        --*row;
    } else if (key == LV_KEY_DOWN) {
        *row = i == LOGGING ? LAB_TEST : i == RESTORE ? LAB_UI_MODE : i + 1;
    } else if (key == LV_KEY_LEFT && i >= LAB_ROWS) *row -= LAB_ROWS;
    else if (key == LV_KEY_RIGHT)
        *row = i < LAB_ROWS ? i + LAB_ROWS : LAB_BUFFER + nearest_row(i - ROUTE, LAB_H, LAB_PERF_H);
    return true;
}

int home_lab_tap(lv_coord_t x, lv_coord_t y) {
    if (home_lab_menu_open()) {
        for (int i = 0; i < OPT_COUNT; ++i) {
            if (!ui_tap_hit(g_opt.row[i], x, y)) continue;
            optimize_choose(i);
            return -2;
        }
        if (!ui_tap_hit(g_opt.card, x, y)) home_lab_menu_close();
        return -2; /* Never pass a tap through to a control beneath the popup. */
    }
    for (int i = 0; i < LAB_COUNT; ++i) {
        if (!ui_tap_hit(g_lab.cell[i].box, x, y)) continue;
        activate(i); /* Restore still opens its confirmation dialog. */
        return i;
    }
    return -1;
}
