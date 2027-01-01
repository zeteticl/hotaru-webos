/* ui/benchmark_ui.c - local test setup, a small in-game progress strip and this session's results. */
#include "benchmark_ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../app.h"
#include "../benchmark.h"
#include "controls.h"
#include "home_internal.h"
#include "motion.h"
#include "tap.h"
#include "ui.h"

#ifdef HOTARU_HAVE_LIBCHIAKI
#define TEST_LABEL "TEST MODE   /   LAN ONLY"
#else
#define TEST_LABEL "TEST MODE   /   SIMULATED DATA"
#endif

#define AREA_W        HOME_PANEL_W
#define AREA_H        (1080 - 2 * HOME_SAFE_Y)
#define HALF_W        ((AREA_W - SP_XL) / 2)
#define SECOND_X      (HALF_W + SP_XL)
#define BACK_W        254
#define BTN_H         76
#define CARD_R        24
#define TITLE_Y       35
#define MODES_Y       112
#define MODE_H        152
#define MODE_W        ((AREA_W - 3 * SP_XL) / 4)
#define EXTRA_Y       (MODES_Y + MODE_H + SP_L)
#define EXTRA_H       100
#define EXTRA_INFO_X  382
#define PAIR_Y        398
#define PAIR_PACING_X 408
#define PAIR_SMOOTH_X 902
#define TIMELINE_Y    476
#define STICKS_Y      549
#define STICK_H       112
#define WARNING_Y     696
#define ACTION_Y      878
#define ACTION_W      388
#define FOCUS_MS      110

#define STRIP_H         164
#define STRIP_W         (AREA_W - 368)
#define CANCEL_W        268
#define CANCEL_X        (AREA_W - CANCEL_W - SP_2XL)
#define CANCEL_Y        44
#define CANCEL_BAR_W    (CANCEL_W - 2 * SP_XL)
#define CANCEL_STEP_MS  40u
#define BAR_H           9
#define STRIP_OPA       224
#define WARM_SECONDS    10u
#define MEASURE_SECONDS (BENCH_WINDOWS * 10u)
#define PAUSE_SECONDS   (BENCH_PAUSE_MS / 1000u)
#define RUN_SECONDS     (WARM_SECONDS + MEASURE_SECONDS + PAUSE_SECONDS)

#define BEST_Y       114
#define BEST_H       142
#define COL_Y        328
#define FIRST_Y      368
#define ROW_H        54
#define ROW_STEP     60
#define PAGE_SIZE    8
#define RANK_X       20
#define ENGINE_X     108
#define VIDEO_X      250
#define PACING_X     600
#define DELAY_X      752
#define GAPS_X       930
#define FPS_X        1076
#define RX_X         1240
#define AUDIO_X      1368
#define QUEUE_X      1554
#define AUDIO_NOTE_Y 846
#define FPS_BAR_W    136
#define GOAL_X       688
#define GOAL_STEP    250
#define GOAL_W       (GOAL_STEP - SP_L)
#define PAGE_BTN_W   166
#define PAGE_NEXT_X  340
#define METRICS_X    522
#define METRICS_W    230

typedef enum { CLOSED, SETUP, PROGRESS, REPORT, DETAILS, METRICS, CONFIRM } view_t;
typedef enum {
    A_QUICK,
    A_FULL,
    A_PRESET,
    A_REPEAT,
    A_LATENCY,
    A_EXTENDED,
    A_MOVE,
    A_PAN,
    A_START,
    A_RESULTS,
    A_EXIT,
    A_PREVIOUS,
    A_NEXT,
    A_PERFORMANCE,
    A_BALANCED,
    A_QUALITY,
    A_BUFFER,
    A_DETAILS,
    A_METRICS,
    A_SUMMARY,
    A_APPLY,
    A_DISMISS,
    A_SAVE,
    A_CANCEL,
    A_ACTIONS
} action_t;

static struct {
    view_t view;
    action_t focus;
    bench_mode_t mode;
    bench_goal_t goal;
    bool used_move, used_pan, summary;
    int saved, recommendation, median[6];
    bool standby, comparable;
    int page, rows, order[BENCH_COUNT];
    bench_phase_t phase;
    int index;
    unsigned seconds, retry;
    struct {
        lv_obj_t *root, *panel, *action[A_ACTIONS], *radio[BENCH_MODE_COUNT], *state[2], *start, *message;
        lv_obj_t *pacing, *smooth, *sweep;
        lv_obj_t *phase, *profile, *motion, *fill, *cancel_fill;
        ctl_toggle_t stick[2];
    } w;
} g = { .saved = -1 };

typedef struct {
    Uint32 start;
    bool down;
} hold_t;

/* Never add time from different controls, controllers or gestures. */
static struct {
    hold_t back, circle, touch;
    unsigned serial, drawn;
    bool completed;
} g_cancel;

static lv_obj_t *label(lv_obj_t *parent, int x, int y, const lv_font_t *font, uint32_t color, const char *text) {
    lv_obj_t *o = ctl_label(parent, font, color, text);
    lv_obj_set_pos(o, x, y);
    return o;
}

static lv_obj_t *eyebrow(lv_obj_t *parent, int x, int y, const char *text) {
    lv_obj_t *o = label(parent, x, y, FONT_CAPTION, COL_PSN_HI, text);
    lv_obj_set_style_text_letter_space(o, 2, 0);
    return o;
}

static void reset_view(view_t view) {
    ui_tap_cancel();
    memset(&g_cancel, 0, sizeof(g_cancel));
    if (g.w.root) lv_obj_del(g.w.root);
    memset(&g.w, 0, sizeof(g.w));
    g.view = view;
    if (view == CLOSED) return;
    if (view == PROGRESS) {
        g.w.root = ctl_rect(lv_layer_top(), AREA_W, STRIP_H, CARD_R, COL_SHEET, STRIP_OPA);
        lv_obj_align(g.w.root, LV_ALIGN_BOTTOM_MID, 0, -HOME_SAFE_Y);
        g.w.panel = g.w.root;
        return;
    }
    g.w.root = ctl_rect(lv_layer_top(), LV_PCT(100), LV_PCT(100), 0, COL_BG_TOP, LV_OPA_COVER);
    ctl_grad(g.w.root, COL_BG_TOP, COL_BG_BOTTOM);
    g.w.panel = ctl_obj(g.w.root);
    lv_obj_set_size(g.w.panel, AREA_W, AREA_H);
    lv_obj_set_pos(g.w.panel, HOME_SAFE_X, HOME_SAFE_Y);
}

static lv_obj_t *control(action_t id, int x, int y, int w, int h, uint32_t color, lv_opa_t opa) {
    lv_obj_t *o = ctl_rect(g.w.panel, w, h, R_MD, color, opa);
    g.w.action[id] = o;
    lv_obj_set_pos(o, x, y);
    ctl_outline(o, 3, 3);
    return o;
}

static lv_obj_t *button(action_t id, int x, int y, int w, const char *text) {
    bool primary = id == A_START || id == A_APPLY || id == A_SAVE;
    lv_obj_t *box = control(id, x, y, w, BTN_H, primary ? COL_ACCENT : COL_TRACK, LV_OPA_COVER);
    lv_obj_t *title = ctl_label(box, FONT_BODY, id == A_CANCEL ? COL_DANGER_TEXT : COL_TEXT, text);
    lv_obj_center(title);
    return title;
}

static void focus(action_t id) {
    if (!g.w.action[id]) return;
    if (g.focus != id && g.w.action[g.focus])
        motion_to(g.w.action[g.focus], MO_OUTLINE_OPA, LV_OPA_TRANSP, FOCUS_MS, 0, NULL);
    g.focus = id;
    motion_to(g.w.action[id], MO_OUTLINE_OPA, LV_OPA_COVER, FOCUS_MS, 0, NULL);
}

static const char *const mode_name[BENCH_MODE_COUNT] = { "Quick",         "Full",    "Preset",
                                                         "Preset Repeat", "Latency", "Extended" };
static const char *const goal_name[BENCH_GOAL_COUNT] = { "Performance", "Balanced", "Quality", "Lowest buffering" };
_Static_assert(A_EXTENDED - A_QUICK + 1 == BENCH_MODE_COUNT, "One control per test mode");
_Static_assert(A_BUFFER - A_PERFORMANCE + 1 == BENCH_GOAL_COUNT, "One control per recommendation");
#define MANUAL_LABEL "Manual up to 100 ms"
#define AUTO_LABEL   "Auto up to 200 ms (starts at 150 ms)"
#define OFF_LABEL    "Smoothing off (0 ms)"

static void mode_card(int i) {
    static const char *const first[] = { "1080p60 H.265 at 20 Mbps", "720p or 1080p at 10 or 20 Mbps",
                                         "720p H.264 at 10 Mbps",    "Six preset profiles, three passes",
                                         "1080p60 H.265 at 20 Mbps", "Full plus 150 and 200 ms caps" };
    static const char *const second[] = { "Five timings per engine",       "H.264 and H.265 on each engine",
                                          "1080p H.265 at 10 or 20 Mbps",  "Median runs and fps ranges",
                                          "No smoothing on either engine", "Nine timings per video target and engine" };
    bool extra = i >= BENCH_MODE_LATENCY;
    int x = extra ? (i - BENCH_MODE_LATENCY) * SECOND_X : i * (MODE_W + SP_XL);
    lv_obj_t *o = control((action_t)(A_QUICK + i), x, extra ? EXTRA_Y : MODES_Y, extra ? HALF_W : MODE_W,
                          extra ? EXTRA_H : MODE_H, COL_TRACK, LV_OPA_COVER);
    lv_obj_t *ring = ctl_rect(o, 28, 28, R_PILL, COL_SUBTLE, LV_OPA_COVER);
    lv_obj_set_pos(ring, SP_XL, 21);
    lv_obj_center(ctl_rect(ring, 22, 22, R_PILL, COL_TRACK, LV_OPA_COVER));
    g.w.radio[i] = ctl_rect(ring, 14, 14, R_PILL, COL_PSN_HI, LV_OPA_COVER);
    lv_obj_center(g.w.radio[i]);
    label(o, 68, 17, FONT_HEADING, COL_TEXT, mode_name[i]);
    unsigned runs = bench_mode_count((bench_mode_t)i);
    unsigned seconds = runs * RUN_SECONDS - PAUSE_SECONDS;
    char duration[60];
    snprintf(duration, sizeof(duration), "%u runs" BULLET "%u min %02u s", runs, seconds / 60, seconds % 60);
    label(o, SP_XL, 56, FONT_CAPTION, COL_PSN_HI, duration);
    label(o, extra ? EXTRA_INFO_X : SP_XL, extra ? 20 : 88, FONT_CAPTION, COL_TEXT, first[i]);
    label(o, extra ? EXTRA_INFO_X : SP_XL, extra ? 56 : 116, FONT_CAPTION, COL_SUBTLE, second[i]);
}

static void sweep_note(void) {
    const char *text = "Automatic movement is off. Turn on Pan to test camera movement after warm-up.";
    if (bench_pan_enabled()) {
        text =
            bench_move_enabled()
                ? "Pan holds right for 15 s, then left for 15 s at 80%. Move sweeps separately. Both reset at the end."
                : "Pan holds right for 15 s, then left for 15 s at 80%. It starts after warm-up and resets at the end.";
    } else if (bench_move_enabled()) {
        text = "Move alternates left and right at 50% with brief pauses. You control the right stick.";
    }
    lv_label_set_text_static(g.w.sweep, text);
}

static void mode_set(bench_mode_t mode) {
    g.mode = mode;
    for (int i = 0; i < BENCH_MODE_COUNT; ++i) {
        bool selected = i == (int)mode;
        lv_obj_set_style_bg_color(g.w.action[i], C(selected ? COL_ACCENT_DEEP : COL_TRACK), 0);
        lv_obj_set_style_bg_opa(g.w.radio[i], selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
    bool preset = mode == BENCH_MODE_PRESET || mode == BENCH_MODE_REPEAT;
    bool latency = mode == BENCH_MODE_LATENCY;
    lv_label_set_text_static(g.w.pacing, preset ? "On (#49)" : latency ? "Off" : "Off or on with smoothing");
    lv_label_set_text_static(g.w.smooth, preset                        ? MANUAL_LABEL
                                         : latency                     ? "Off (0 ms)"
                                         : mode == BENCH_MODE_EXTENDED ? "Off, 100, 150 or 200 ms, or " AUTO_LABEL
                                                                       : "Off, 100 ms or " AUTO_LABEL);
    lv_label_set_text_fmt(g.w.start, "Start %s", mode_name[mode]);
    sweep_note();
}

static void stick_card(int i) {
    lv_obj_t *o = control(i ? A_PAN : A_MOVE, i ? SECOND_X : 0, STICKS_Y, HALF_W, STICK_H, COL_FROST, LV_OPA_10);
    label(o, SP_2XL, 18, FONT_HEADING, COL_TEXT, i ? "Right stick (Pan)" : "Left stick (Move)");
    label(o, SP_2XL, 62, FONT_CAPTION, COL_SUBTLE,
          i ? "80% right for 15 s, then left for 15 s" : "50% left and right in short sweeps");
    bool on = i ? bench_pan_enabled() : bench_move_enabled();
    ctl_toggle_create(&g.w.stick[i], o, on);
    lv_obj_align(g.w.stick[i].track, LV_ALIGN_RIGHT_MID, -SP_2XL, 0);
    g.w.state[i] = ctl_label(o, FONT_BODY, COL_TEXT, on ? "On" : "Off");
    lv_obj_align(g.w.state[i], LV_ALIGN_RIGHT_MID, -174, 0);
}

static void stick_set(int i) {
    bool on = !g.w.stick[i].val;
    if (i) bench_pan_set(on);
    else bench_move_set(on);
    ctl_toggle_set(&g.w.stick[i], on);
    lv_label_set_text_static(g.w.state[i], on ? "On" : "Off");
    sweep_note();
}

static void timeline(void) {
    char pause_label[40];
    snprintf(pause_label, sizeof(pause_label), "%u s between runs", PAUSE_SECONDS);
    const char *const names[] = { "10 s warm-up", "30 s measurement", pause_label };
    const uint32_t colors[] = { COL_ACCENT_HI, COL_PSN_HI, COL_MUTED };
    const int available = AREA_W - 2 * SP_S;
    const int warm = available * WARM_SECONDS / RUN_SECONDS, pause = available * PAUSE_SECONDS / RUN_SECONDS;
    const int widths[] = { warm, available - warm - pause, pause };
    int x = 0;
    for (int i = 0; i < 3; ++i) {
        lv_obj_set_pos(ctl_rect(g.w.panel, widths[i], BAR_H, R_PILL, colors[i], LV_OPA_COVER), x, TIMELINE_Y);
        lv_obj_t *l = label(g.w.panel, x, TIMELINE_Y + SP_XL, FONT_BODY, COL_SUBTLE, names[i]);
        lv_obj_set_width(l, widths[i]);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        x += widths[i] + SP_S;
    }
}

static void setup_note(const char *problem) {
    lv_obj_set_style_text_color(g.w.message, C(problem ? COL_WARN : COL_SUBTLE), 0);
    lv_label_set_text(
        g.w.message,
        problem ? problem
                : "Press OK to select a test. Starting replaces the last results. Quitting Hotaru clears them.");
    lv_obj_set_style_bg_color(g.w.action[A_START], C(problem ? COL_TRACK : COL_ACCENT), 0);
}

static void setup(void) {
    reset_view(SETUP);
    lv_obj_t *p = g.w.panel;
    eyebrow(p, 0, 0, TEST_LABEL);
    label(p, 0, TITLE_Y, FONT_HERO, COL_TEXT, "Stream benchmark");
    const app_host_t *host = app_host(app_selected());
    g.standby = host && host->state == HOST_STANDBY;
    if (host && host->name) {
        lv_obj_t *name = label(p, 758, TITLE_Y + SP_M, FONT_BODY, COL_SUBTLE, host->name);
        lv_obj_set_width(name, 658);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    }
    button(A_EXIT, AREA_W - BACK_W, SP_M, BACK_W, "Back to Lab");
    for (int i = 0; i < BENCH_MODE_COUNT; ++i) mode_card(i);
    eyebrow(p, 0, PAIR_Y, "ENGINES    /    60 FPS SDR");
    label(p, 0, PAIR_Y + 36, FONT_BODY, COL_TEXT, "Lab X  /  Core #54");
    eyebrow(p, PAIR_PACING_X, PAIR_Y, "IMPROVED FRAME PACING");
    g.w.pacing = label(p, PAIR_PACING_X, PAIR_Y + 36, FONT_BODY, COL_TEXT, "");
    eyebrow(p, PAIR_SMOOTH_X, PAIR_Y, "SMOOTHING");
    g.w.smooth = label(p, PAIR_SMOOTH_X, PAIR_Y + 36, FONT_BODY, COL_TEXT, "");
    timeline();
    stick_card(0);
    stick_card(1);
    label(p, 0, WARNING_Y, FONT_BODY, COL_WARN,
          "Use a safe single-player scene. Your controller and automatic stick movements can trigger game actions.");
    g.w.sweep = label(p, 0, WARNING_Y + 40, FONT_BODY, COL_TEXT, "");
    label(p, 0, WARNING_Y + 76, FONT_CAPTION, COL_SUBTLE,
          "Move a stick to take over. Release to resume. Tap Circle for the game. Hold Back, Circle or Cancel for 1.2 "
          "s to stop.");
    g.w.start = button(A_START, 0, ACTION_Y, ACTION_W, "");
    const bench_state_t *s = app_bench_state();
    if (s->phase == BENCH_END && s->count > 0)
        button(A_RESULTS, ACTION_W + SP_XL, ACTION_Y, ACTION_W, "View last results");
    g.w.message = label(p, 0, 805, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_set_width(g.w.message, AREA_W);
    char timing[112];
    label(p, 882, ACTION_Y + SP_S, FONT_CAPTION, COL_SUBTLE, "Add time for each PS5 connection and any retries.");
    snprintf(timing, sizeof(timing), "If Remote Play is in use, Hotaru retries the same run after %u s, then %u s.",
             PAUSE_SECONDS, 2u * PAUSE_SECONDS);
    label(p, 882, ACTION_Y + 42, FONT_CAPTION, COL_SUBTLE, timing);
    setup_note(app_bench_unavailable());
    mode_set(g.mode);
    focus((action_t)(A_QUICK + g.mode));
}

static const char *sticks(bool move, bool pan) {
    if (move) return pan ? "Move + Pan" : "Move only";
    return pan ? "Pan only" : "Manual controls";
}

static const char *engine(const bench_row_t *r) { return r->core ? "Core #54" : "Lab X"; }
static const char *smoothing(const bench_row_t *r) {
    if (r->adaptive) return AUTO_LABEL;
    switch (r->stream.smooth_ms) {
        case 0: return OFF_LABEL;
        case 100: return MANUAL_LABEL;
        case 150: return "Manual up to 150 ms";
        case 200: return "Manual up to 200 ms";
        default: return "Smoothing unknown";
    }
}

static void video(char *buf, size_t n, const bench_row_t *r) {
    snprintf(buf, n, "%dp%d" BULLET "%s" BULLET "%d Mbps", r->stream.height, r->stream.fps,
             r->stream.codec == CODEC_H264 ? "H.264" : "H.265", r->stream.bitrate_kbps / 1000);
}

static void progress(void) {
    reset_view(PROGRESS);
    lv_obj_t *p = g.w.panel;
    g.w.phase = label(p, SP_2XL, SP_XL, FONT_TITLE, COL_TEXT, "");
    g.w.motion = ctl_label(p, FONT_BODY, COL_PSN_HI, "");
    lv_obj_align(g.w.motion, LV_ALIGN_TOP_RIGHT, -336, 30);
    g.w.profile = label(p, SP_2XL, 78, FONT_BODY, COL_SUBTLE, "");
    lv_obj_t *track = ctl_rect(p, STRIP_W, BAR_H, R_PILL, COL_TRACK, LV_OPA_COVER);
    lv_obj_set_pos(track, SP_2XL, 130);
    g.w.fill = ctl_rect(track, 0, BAR_H, R_PILL, COL_PSN_HI, LV_OPA_COVER);
    button(A_CANCEL, CANCEL_X, CANCEL_Y, CANCEL_W, "Hold to cancel");
    lv_obj_t *cancel = ctl_rect(g.w.action[A_CANCEL], CANCEL_BAR_W, BAR_H, R_PILL, COL_INSET, LV_OPA_COVER);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, 0, -SP_S);
    g.w.cancel_fill = ctl_rect(cancel, 0, BAR_H, R_PILL, COL_DANGER_TEXT, LV_OPA_COVER);
    lv_obj_t *back = ctl_label(p, FONT_CAPTION, COL_SUBTLE, "1.2 s / Back or Circle");
    lv_obj_align_to(back, g.w.action[A_CANCEL], LV_ALIGN_OUT_BOTTOM_MID, 0, SP_S);
    g.index = -1;
    ui_bench_tick();
}

static void update_progress(const bench_state_t *s) {
    bool new_phase = g.phase != s->phase || g.index != s->index || g.retry != s->retry;
    if (!new_phase && g.seconds == s->seconds) return;
    g.phase = s->phase;
    g.index = s->index;
    g.seconds = s->seconds;
    g.retry = s->retry;
    if (s->index < 0 || s->index >= s->count || s->index >= BENCH_COUNT) return;
    const bench_row_t *r = &s->row[s->index];
    char desc[100], title[160], detail[256], mode[80];
    unsigned elapsed = 0;
    switch (s->phase) {
        case BENCH_CONNECT:
            if (s->retry)
                snprintf(desc, sizeof(desc), "Connecting" BULLET "Attempt %u of 3" BULLET "%u s", s->retry + 1,
                         s->seconds);
            else snprintf(desc, sizeof(desc), "Connecting" BULLET "%u s", s->seconds);
            break;
        case BENCH_WARM:
            elapsed = LV_MIN(WARM_SECONDS, s->seconds);
            snprintf(desc, sizeof(desc), "Warm-up" BULLET "%u s", s->seconds);
            break;
        case BENCH_MEASURE:
            elapsed = WARM_SECONDS + LV_MIN(MEASURE_SECONDS, s->seconds);
            snprintf(desc, sizeof(desc), "Measuring" BULLET "%u s", s->seconds);
            break;
        case BENCH_PAUSE: {
            unsigned wait = (s->pause_ms + 999u) / 1000u;
            unsigned left = wait - LV_MIN(wait, s->seconds);
            if (s->retry) {
                /* This profile has no result yet. A retry must not advance the progress bar. */
                snprintf(desc, sizeof(desc), "Remote Play in use" BULLET "Retry %u of 2 in %u s", s->retry, left);
            } else {
                elapsed = WARM_SECONDS + MEASURE_SECONDS + LV_MIN(PAUSE_SECONDS, s->seconds);
                snprintf(desc, sizeof(desc), "%s" BULLET "Next in %u s", r->result == BENCH_OK ? "Complete" : "Failed",
                         left);
            }
            break;
        }
        default: return;
    }
    snprintf(title, sizeof(title), "Run %d / %d" BULLET "%s", s->index + 1, s->count, desc);
    lv_label_set_text(g.w.phase, title);
    unsigned total = RUN_SECONDS * s->count - PAUSE_SECONDS;
    unsigned done = LV_MIN(total, s->index * RUN_SECONDS + elapsed);
    lv_obj_set_width(g.w.fill, STRIP_W * done / total);
    const char *motion = sticks(g.used_move, g.used_pan);
    if (s->phase == BENCH_MEASURE && g.used_pan) {
        if (s->seconds >= MEASURE_SECONDS) lv_label_set_text_static(g.w.motion, "Idle");
        else {
            unsigned remain = BENCH_PAN_SECONDS - s->seconds % BENCH_PAN_SECONDS;
            lv_label_set_text_fmt(g.w.motion, "Auto %sPan %s %d%%" BULLET "%u s", g.used_move ? "Move + " : "",
                                  s->seconds < BENCH_PAN_SECONDS ? "right" : "left", BENCH_PAN_PERCENT, remain);
        }
    } else if (new_phase) {
        if (s->phase == BENCH_WARM || (s->phase == BENCH_MEASURE && !g.used_move && !g.used_pan))
            lv_label_set_text_static(g.w.motion, "Manual control");
        else if ((g.used_move || g.used_pan) && s->phase != BENCH_MEASURE)
            lv_label_set_text_fmt(g.w.motion, "%s   /   Idle", motion);
        else lv_label_set_text(g.w.motion, motion);
    }
    if (!new_phase) return;
    video(mode, sizeof(mode), r);
    if (s->phase == BENCH_PAUSE && !s->retry && r->reason)
        snprintf(detail, sizeof(detail), "%s" BULLET "%s" BULLET "%s", engine(r), mode, r->reason);
    else
        snprintf(detail, sizeof(detail), "%s" BULLET "%s" BULLET "Improved pacing %s" BULLET "%s", engine(r), mode,
                 r->improved ? "on" : "off", smoothing(r));
    lv_label_set_text(g.w.profile, detail);
}

static void bounded(lv_obj_t *p, int x, int y, int width, const lv_font_t *font, uint32_t color, const char *value) {
    lv_obj_t *o = label(p, x, y, font, color, value);
    lv_obj_set_width(o, width);
    lv_obj_set_height(o, font->line_height);
    lv_label_set_long_mode(o, LV_LABEL_LONG_DOT);
}

static void best_value(lv_obj_t *box, int x, const char *value, const char *unit) {
    bounded(box, x, 28, 226, FONT_DISPLAY, COL_TEXT, value);
    label(box, x, 89, FONT_CAPTION, COL_PSN_HI, unit);
}

static bool same_profile(const bench_row_t *a, const bench_row_t *b) {
    const stream_settings_t *x = &a->stream, *y = &b->stream;
    return a->core == b->core && a->improved == b->improved && a->adaptive == b->adaptive && x->width == y->width &&
           x->height == y->height && x->fps == y->fps && x->codec == y->codec && x->hdr == y->hdr &&
           x->bitrate_kbps == y->bitrate_kbps && x->smooth_ms == y->smooth_ms;
}

/* Repeat cycles through the presets in different orders. For each profile, keep
 * the second occurrence in performance order. Never average unrelated trials. */
static bool group_repeat(const bench_state_t *s) {
    int n = 0;
    for (int i = 0; i < g.rows; ++i) {
        int prior = 0, index = g.order[i];
        for (int j = 0; j < i; ++j)
            if (same_profile(&s->row[index], &s->row[g.order[j]])) ++prior;
        if (prior == 1 && n < 6) g.median[n++] = index;
    }
    return n == 6;
}

static bool all_audio_excluded(const bench_state_t *s) {
    if (!s->count || s->passed != s->count || s->count > BENCH_COUNT) return false;
    for (int i = 0; i < s->count; ++i)
        if (bench_profile_audio(s, i) != BENCH_AUDIO_EXCLUDED) return false;
    return true;
}

static void recommendation(const bench_state_t *s) {
    lv_obj_t *box = ctl_rect(g.w.panel, AREA_W, BEST_H, CARD_R, COL_PSN_DEEP, LV_OPA_50);
    lv_obj_set_y(box, BEST_Y);
    if (!g.comparable) {
        if (all_audio_excluded(s)) {
            label(box, SP_2XL, SP_XL, FONT_TITLE, COL_WARN, "No profile met the audio limit");
            label(box, SP_2XL, 82, FONT_BODY, COL_TEXT,
                  "Every profile exceeded 1% audio rejection in a 10 s sample. Check sound in a regular stream and "
                  "retry.");
            return;
        }
        label(box, SP_2XL, SP_XL, FONT_TITLE, COL_WARN,
              s->passed ? "Comparison incomplete" : "No completed run to recommend");
        const char *why;
        if (!s->passed) why = "No run finished successfully. Start a new test when the PS5 is ready.";
        else if (s->passed < s->count)
            why = "Some runs are missing or failed. Both engines must finish every setting for a fair comparison.";
        else why = "Both engines need valid results at each matching setting. Start a new test to compare them.";
        label(box, SP_2XL, 82, FONT_BODY, COL_TEXT, why);
        return;
    }
    int index = g.recommendation;
    if (index < 0) {
        label(box, SP_2XL, SP_XL, FONT_TITLE, COL_WARN, "No buffering comparison");
        label(box, SP_2XL, 82, FONT_BODY, COL_TEXT,
              "No eligible run has a measured smoothing wait. Check Run metrics or choose another goal.");
        return;
    }
    const bench_row_t *r = &s->row[index];
    char text[180], mode[80];
    snprintf(text, sizeof(text), "BEST MEASURED   /   %s   /   %s %d", goal_name[g.goal],
             s->mode == BENCH_MODE_REPEAT ? "Median run" : "Run", index + 1);
    eyebrow(box, SP_2XL, 16, text);
    video(mode, sizeof(mode), r);
    snprintf(text, sizeof(text), "%s" BULLET "%s", engine(r), mode);
    label(box, SP_2XL, 51, FONT_HEADING, COL_TEXT, text);
    bool unknown = bench_profile_audio(s, index) == BENCH_AUDIO_UNKNOWN;
    char audio[64];
    if (unknown) snprintf(audio, sizeof(audio), "Audio unknown");
    else snprintf(audio, sizeof(audio), "Audio rejected %u / %u", r->audio_rejects, r->audio_attempts);
    snprintf(text, sizeof(text), "Pacing #49 %s" BULLET "%s" BULLET "%s", r->improved ? "on" : "off", smoothing(r),
             audio);
    label(box, SP_2XL, 97, FONT_CAPTION, unknown ? COL_WARN : COL_SUBTLE, text);
    snprintf(text, sizeof(text), "%.2f", r->gaps_min);
    best_value(box, 940, text, "Gaps / min");
    snprintf(text, sizeof(text), "%.2f", r->accepted_fps);
    best_value(box, 1215, text, "Accepted fps");
    if (g.goal == BENCH_GOAL_BUFFER) {
        snprintf(text, sizeof(text), "%.2f", r->wait_avg_ms);
        best_value(box, 1474, text, "Mean wait (ms)");
    } else if (s->mode == BENCH_MODE_REPEAT) {
        snprintf(text, sizeof(text), "%.2f", bench_spread(s, index));
        best_value(box, 1474, text, "FPS range");
    } else {
        snprintf(text, sizeof(text), "%d ms", r->max_gap_ms);
        best_value(box, 1474, text, "Longest gap");
    }
}

static void result_row(const bench_row_t *r, int index, int position) {
    int y = FIRST_Y + (position % PAGE_SIZE) * ROW_STEP;
    bool ok = r->result == BENCH_OK;
    bench_audio_t audio = bench_profile_audio(app_bench_state(), index);
    bool excluded = audio == BENCH_AUDIO_EXCLUDED;
    bool selected = g.comparable && index == g.recommendation;
    lv_obj_t *box = ctl_rect(g.w.panel, AREA_W, ROW_H, R_SM, selected ? COL_PSN_DEEP : COL_FROST,
                             selected       ? LV_OPA_50
                             : position % 2 ? LV_OPA_10
                                            : 14);
    lv_obj_set_y(box, y);
    char text[96];
    if (g.comparable && excluded) snprintf(text, sizeof(text), "Out");
    else if (g.comparable) snprintf(text, sizeof(text), "#%d", position + 1);
    else snprintf(text, sizeof(text), "%d", index + 1);
    label(box, RANK_X, 13, FONT_BODY, excluded ? COL_WARN : selected ? COL_PSN_HI : COL_SUBTLE, text);
    label(box, ENGINE_X, 13, FONT_BODY, COL_TEXT, engine(r));
    video(text, sizeof(text), r);
    label(box, VIDEO_X, 15, FONT_CAPTION, COL_TEXT, text);
    if (g.summary) {
        snprintf(text, sizeof(text), "%d", index + 1);
        label(box, PACING_X, 15, FONT_CAPTION, COL_SUBTLE, text);
        snprintf(text, sizeof(text), "%.2f", bench_spread(app_bench_state(), index));
        bounded(box, DELAY_X, 15, GAPS_X - DELAY_X - SP_M, FONT_CAPTION, COL_TEXT, text);
    } else {
        snprintf(text, sizeof(text), "%d / %s", index + 1, r->improved ? "On" : "Off");
        label(box, PACING_X, 15, FONT_CAPTION, COL_SUBTLE, text);
        if (r->adaptive) snprintf(text, sizeof(text), "Auto 200 ms");
        else if (r->stream.smooth_ms > 0) snprintf(text, sizeof(text), "Manual %d ms", r->stream.smooth_ms);
        else snprintf(text, sizeof(text), "Off (0 ms)");
        label(box, DELAY_X, 15, FONT_CAPTION, COL_SUBTLE, text);
    }
    if (!ok) {
        const char *reason = r->reason ? r->reason : r->result == BENCH_CANCELLED ? "Cancelled" : "Failed";
        bounded(box, GAPS_X, 15, AREA_W - GAPS_X - SP_L, FONT_CAPTION, COL_WARN, reason);
        return;
    }
    if (!isfinite(r->accepted_fps) || !isfinite(r->gaps_min) || !isfinite(r->mbps) || r->accepted_fps <= 0 ||
        r->gaps_min < 0 || r->mbps <= 0) {
        label(box, GAPS_X, 15, FONT_CAPTION, COL_WARN, "Invalid measurement");
        return;
    }
    snprintf(text, sizeof(text), "%.2f", r->gaps_min);
    bounded(box, GAPS_X, 13, FPS_X - GAPS_X - SP_M, FONT_BODY, COL_PSN_HI, text);
    snprintf(text, sizeof(text), "%.2f", r->accepted_fps);
    bounded(box, FPS_X, SP_S, RX_X - FPS_X - SP_M, FONT_CAPTION, COL_TEXT, text);
    lv_obj_t *bar = ctl_rect(box, FPS_BAR_W, 4, R_PILL, COL_LINE, LV_OPA_COVER);
    lv_obj_set_pos(bar, FPS_X, 39);
    int width = (int)(LV_MIN(r->accepted_fps, 60.0) * FPS_BAR_W / 60.0);
    ctl_rect(bar, width, 4, R_PILL, COL_ACCENT_HI, LV_OPA_COVER);
    snprintf(text, sizeof(text), "%.2f", r->mbps);
    bounded(box, RX_X, 13, AUDIO_X - RX_X - SP_M, FONT_BODY, COL_TEXT, text);
    if (!r->audio_attempts || r->audio_missing || (g.summary && audio == BENCH_AUDIO_UNKNOWN))
        snprintf(text, sizeof(text), "Audio unknown");
    else snprintf(text, sizeof(text), "%u / %u", r->audio_rejects, r->audio_attempts);
    bounded(box, AUDIO_X, 15, QUEUE_X - AUDIO_X - SP_M, FONT_CAPTION,
            audio == BENCH_AUDIO_MEASURED ? COL_TEXT : COL_WARN, text);
    if (!r->audio_attempts && !r->audio_drops && !r->skips) snprintf(text, sizeof(text), "--");
    else snprintf(text, sizeof(text), "%u / %u", r->audio_drops, r->skips);
    bounded(box, QUEUE_X, 15, AREA_W - QUEUE_X - SP_L, FONT_CAPTION, r->audio_drops ? COL_WARN : COL_SUBTLE, text);
}

static int count_rows(void) { return g.summary && g.view == REPORT ? 6 : g.rows; }
static int page_count(void) { return LV_MAX(1, (count_rows() + PAGE_SIZE - 1) / PAGE_SIZE); }

static void footer(int page) {
    char text[48];
    if (page > 0) button(A_PREVIOUS, 0, ACTION_Y, PAGE_BTN_W, LV_SYMBOL_LEFT "  Previous");
    snprintf(text, sizeof(text), "Page %d / %d", page + 1, page_count());
    lv_obj_t *number = label(g.w.panel, PAGE_BTN_W, ACTION_Y + SP_XL, FONT_CAPTION, COL_TEXT, text);
    lv_obj_set_width(number, PAGE_NEXT_X - PAGE_BTN_W);
    lv_obj_set_style_text_align(number, LV_TEXT_ALIGN_CENTER, 0);
    if (page + 1 < page_count()) button(A_NEXT, PAGE_NEXT_X, ACTION_Y, PAGE_BTN_W, "Next  " LV_SYMBOL_RIGHT);
    button(A_METRICS, METRICS_X, ACTION_Y, METRICS_W, g.view == METRICS ? "Results" : "Run metrics");
    button(A_DETAILS, 770, ACTION_Y, 230, g.view == DETAILS ? "Results" : "Motion details");
    if (g.comparable && g.view == REPORT) {
        if (app_bench_state()->mode == BENCH_MODE_REPEAT)
            button(A_SUMMARY, 1016, ACTION_Y, 180, g.summary ? "All runs" : "Medians");
        if (g.recommendation >= 0) button(A_APPLY, 1214, ACTION_Y, 236, "Apply settings");
    }
    button(A_EXIT, AREA_W - BACK_W, ACTION_Y, BACK_W, "Back to setup");
    focus(A_EXIT);
}

static void report(int page) {
    const bench_state_t *s = app_bench_state();
    reset_view(REPORT);
    g.page = page;
    lv_obj_t *p = g.w.panel;
    char text[180];
    snprintf(text, sizeof(text), TEST_LABEL BULLET "%s" BULLET "%d/%d done", mode_name[s->mode], s->passed, s->count);
    bounded(p, 0, 0, GOAL_X - SP_S, FONT_CAPTION, COL_PSN_HI, text);
    label(p, 0, TITLE_Y, FONT_HERO, COL_TEXT, "Benchmark results");
    g.recommendation = g.comparable ? bench_recommend(s, g.goal) : -1;
    if (g.recommendation >= s->count) g.recommendation = -1;
    if (g.comparable) {
        for (int i = 0; i < BENCH_GOAL_COUNT; ++i) {
            action_t id = (action_t)(A_PERFORMANCE + i);
            button(id, GOAL_X + i * GOAL_STEP, SP_M, i == BENCH_GOAL_BUFFER ? AREA_W - GOAL_X - i * GOAL_STEP : GOAL_W,
                   goal_name[i]);
            if ((int)g.goal == i) lv_obj_set_style_bg_color(g.w.action[id], C(COL_ACCENT_DEEP), 0);
        }
    } else if (s->note) {
        bounded(p, 784, 44, 925, FONT_BODY, COL_SUBTLE, s->note);
    }
    recommendation(s);
    static const char *const why[BENCH_GOAL_COUNT] = {
        "Performance favors fewer, shorter long gaps, then steadier decoder input. CPU and memory can break ties.",
        "Balanced favors 1080p at 10 Mbps when stability and decoder input are tied.",
        "Quality favors 1080p at a higher target bitrate when stability and decoder input are tied.",
        "Among runs with wait data, complete audio comes first, then lower mean wait. Performance breaks ties."
    };
    if (g.saved >= 0 && config_temporary_storage())
        snprintf(text, sizeof(text), "%s applied to temporary storage. Settings may be lost when the TV restarts.",
                 goal_name[g.saved]);
    else if (g.saved >= 0) snprintf(text, sizeof(text), "%s saved. %s", goal_name[g.saved], why[g.goal]);
    else if (g.recommendation >= 0 && bench_profile_audio(s, g.recommendation) == BENCH_AUDIO_UNKNOWN)
        snprintf(text, sizeof(text), "Audio unknown. %s Settings unchanged.", why[g.goal]);
    else if (g.comparable) snprintf(text, sizeof(text), "%s Settings unchanged.", why[g.goal]);
    else
        snprintf(text, sizeof(text), "Shown in test order. Settings unchanged. Failed or cancelled runs have no rank.");
    label(p, 0, 268, FONT_CAPTION, g.saved >= 0 ? COL_OK : COL_TEXT, text);
    label(
        p, 0, 296, FONT_CAPTION, COL_SUBTLE,
        g.summary ? "Each row is the middle of three runs ranked by performance. FPS range = highest minus lowest "
                    "accepted fps."
        : g.comparable && g.goal == BENCH_GOAL_BUFFER
            ? "Rank follows Performance. Wait covers smoothing only. It does not measure controller or screen delay."
        : g.recommendation >= 0 && bench_profile_audio(s, g.recommendation) == BENCH_AUDIO_UNKNOWN
            ? "Gaps/min counts video input gaps of at least 50 ms. A full bar means 60 fps."
        : g.comparable
            ? "Rank follows Performance. Complete audio data ranks first. Gaps/min counts video input gaps of at least "
              "50 ms. A full bar means 60 fps."
            : "Gaps/min counts decoder input gaps of 50 ms or more per minute. RX Mbps is the received video rate.");
    const struct {
        int x;
        const char *title;
    } columns[] = { { RANK_X, g.comparable ? "Rank" : "Run" },
                    { ENGINE_X, "Engine" },
                    { VIDEO_X, "Video target" },
                    { PACING_X, g.summary ? "Median run" : "Run / #49" },
                    { DELAY_X, g.summary ? "FPS range" : "Smoothing cap" },
                    { GAPS_X, "Gaps/min" },
                    { FPS_X, "Accepted fps" },
                    { RX_X, "RX Mbps" },
                    { AUDIO_X, "Audio rejects" },
                    { QUEUE_X, "Drop / skip" } };
    for (size_t i = 0; i < sizeof(columns) / sizeof(columns[0]); ++i)
        label(p, columns[i].x, COL_Y + SP_S, FONT_CAPTION, COL_MUTED, columns[i].title);
    for (int i = page * PAGE_SIZE; i < count_rows() && i < (page + 1) * PAGE_SIZE; ++i) {
        int index = g.summary ? g.median[i] : g.order[i];
        result_row(&s->row[index], index, i);
    }
    if (g.summary) {
        label(p, 0, 757, FONT_BODY, COL_TEXT,
              "All six profiles use pacing #49 and manual smoothing up to 100 ms. Rank follows Performance.");
        label(p, 0, 802, FONT_CAPTION, COL_SUBTLE,
              "Select All runs for the 18 measurements. One audio sample over the limit excludes all three runs of "
              "that profile.");
    }
    label(p, 0, AUDIO_NOTE_Y, FONT_CAPTION, COL_SUBTLE,
          "Audio rejects / submissions. Over 1% in any measured 10 s rules out the profile. Drop / skip counts audio "
          "queue drops / intentional skips.");
    footer(page);
}

/* Right/left samples describe incoming video while a stick command was active.
 * They cannot tell whether a game accepted the command or turned the camera. */
static const int detail_x[] = { 20, 100, 253, 408, 632, 844, 990, 1130, 1342, 1480, AREA_W };
static void detail_cell(lv_obj_t *row, int col, const char *text, uint32_t color) {
    bounded(row, detail_x[col], 15, detail_x[col + 1] - detail_x[col] - SP_M, FONT_CAPTION, color, text);
}

static void traffic(lv_obj_t *row, int col, double mbps, unsigned ms, bool measured) {
    char value[48] = "--";
    if (ms && measured && isfinite(mbps) && mbps >= 0)
        snprintf(value, sizeof(value), "%.2f / %.1f s", mbps, ms / 1000.0);
    else if (ms) snprintf(value, sizeof(value), "-- / %.1f s", ms / 1000.0);
    detail_cell(row, col, value, COL_TEXT);
}

static void detail_row(const bench_row_t *r, int index, int position) {
    lv_obj_t *box = ctl_rect(g.w.panel, AREA_W, ROW_H, R_SM, COL_FROST, position % 2 ? LV_OPA_10 : 14);
    lv_obj_set_y(box, FIRST_Y + (position % PAGE_SIZE) * ROW_STEP);
    char text[96];
    snprintf(text, sizeof(text), "%d", index + 1);
    detail_cell(box, 0, text, COL_PSN_HI);
    detail_cell(box, 1, engine(r), COL_TEXT);
    if (isfinite(r->warm_mbps) && r->warm_mbps > 0) snprintf(text, sizeof(text), "%.2f", r->warm_mbps);
    else snprintf(text, sizeof(text), "--");
    detail_cell(box, 2, text, COL_TEXT);
    bool measured = g.used_pan && r->result == BENCH_OK && r->windows == BENCH_WINDOWS;
    traffic(box, 3, r->right_mbps, r->right_ms, measured);
    traffic(box, 4, r->left_mbps, r->left_ms, measured);
    if (r->result != BENCH_OK) {
        const char *reason = r->reason ? r->reason : "Incomplete measurement";
        bounded(box, detail_x[5], 15, 610, FONT_CAPTION, COL_WARN, reason);
        if (r->motion == BENCH_MOTION_STALLED) detail_cell(box, 9, "Video stall", COL_WARN);
        else if (r->manual_override) detail_cell(box, 9, "Manual override", COL_WARN);
        return;
    }
    snprintf(text, sizeof(text), "%.1f s", r->low_ms / 1000.0);
    detail_cell(box, 5, text, r->low_ms ? COL_WARN : COL_TEXT);
    if (isfinite(r->min_fps) && r->min_fps > 0) snprintf(text, sizeof(text), "%.2f", r->min_fps);
    else snprintf(text, sizeof(text), "--");
    detail_cell(box, 6, text, COL_TEXT);
    snprintf(text, sizeof(text), "%u%s / %u%s", r->p95_ms, r->p95_ms == 250 ? "+" : "", r->p99_ms,
             r->p99_ms == 250 ? "+" : "");
    detail_cell(box, 7, text, COL_TEXT);
    if (isfinite(r->stall_ms) && r->stall_ms >= 0) snprintf(text, sizeof(text), "%.0f", r->stall_ms);
    else snprintf(text, sizeof(text), "--");
    detail_cell(box, 8, text, COL_TEXT);
    if (r->manual_override && r->motion != BENCH_MOTION_STALLED) {
        detail_cell(box, 9, "Manual override", COL_WARN);
        return;
    }
    switch (r->motion) {
        case BENCH_MOTION_LIKELY: detail_cell(box, 9, "Likely motion", COL_PSN_HI); break;
        case BENCH_MOTION_LOW: detail_cell(box, 9, "Low variation", COL_WARN); break;
        case BENCH_MOTION_STALLED: detail_cell(box, 9, "Video stall", COL_WARN); break;
        default: detail_cell(box, 9, "Unknown", COL_SUBTLE); break;
    }
}

/* Show measured app work separately from video quality. A missing sample is
 * distinct from zero wait, especially for the no-smoothing runs. */
static const int metric_x[] = { 20, 100, 246, 404, 536, 750, 972, 1120, 1264, 1354, 1484, 1599, AREA_W };

static void metric_cell(lv_obj_t *row, int col, const char *text, uint32_t color) {
    bounded(row, metric_x[col], 15, metric_x[col + 1] - metric_x[col] - SP_M, FONT_CAPTION, color, text);
}

static void metric_pair(lv_obj_t *row, int col, double mean, double peak) {
    char a[24] = "--", b[24] = "--", value[56];
    if (isfinite(mean) && mean >= 0) snprintf(a, sizeof(a), "%.1f", mean);
    if (isfinite(peak) && peak >= 0) snprintf(b, sizeof(b), "%.1f", peak);
    snprintf(value, sizeof(value), "%s / %s", a, b);
    metric_cell(row, col, value, COL_TEXT);
}

static void metrics_row(const bench_row_t *r, int index, int position) {
    bool selected = g.comparable && index == g.recommendation;
    lv_obj_t *box = ctl_rect(g.w.panel, AREA_W, ROW_H, R_SM, selected ? COL_PSN_DEEP : COL_FROST,
                             selected       ? LV_OPA_50
                             : position % 2 ? LV_OPA_10
                                            : 14);
    lv_obj_set_y(box, FIRST_Y + (position % PAGE_SIZE) * ROW_STEP);
    char value[64];
    bool ok = r->result == BENCH_OK;
    snprintf(value, sizeof(value), "%d%s", index + 1, !ok ? "*" : r->manual_override ? "M" : "");
    metric_cell(box, 0, value, ok && !r->manual_override ? COL_PSN_HI : COL_WARN);
    metric_cell(box, 1, engine(r), COL_TEXT);
    const char *pacing = r->improved ? "On" : "Off";
    if (r->adaptive) snprintf(value, sizeof(value), "Auto / %s", pacing);
    else if (r->stream.smooth_ms > 0) snprintf(value, sizeof(value), "%d ms / %s", r->stream.smooth_ms, pacing);
    else snprintf(value, sizeof(value), "Off (0 ms)");
    metric_cell(box, 2, value, COL_SUBTLE);
    if (isfinite(r->wait_avg_ms) && r->wait_avg_ms >= 0) snprintf(value, sizeof(value), "%.2f", r->wait_avg_ms);
    else snprintf(value, sizeof(value), "--");
    metric_cell(box, 3, value, COL_PSN_HI);
    metric_pair(box, 4, r->cpu_avg, r->cpu_peak);
    metric_pair(box, 5, r->rss_avg_mib, r->rss_peak_mib);
    if (!r->pan_peak) {
        for (int i = 6; i <= 11; ++i) metric_cell(box, i, "--", COL_SUBTLE);
        return;
    }
    snprintf(value, sizeof(value), "%.3f s", r->right_ms / 1000.0);
    metric_cell(box, 6, value, COL_TEXT);
    snprintf(value, sizeof(value), "%.3f s", r->left_ms / 1000.0);
    metric_cell(box, 7, value, COL_TEXT);
    snprintf(value, sizeof(value), "%u%%", (r->pan_peak * 100u + 16383u) / 32767u);
    metric_cell(box, 8, value, COL_TEXT);
    snprintf(value, sizeof(value), "%u", r->pan_switches);
    metric_cell(box, 9, value, COL_TEXT);
    snprintf(value, sizeof(value), "%u", r->pan_interruptions);
    metric_cell(box, 10, value, r->pan_interruptions ? COL_WARN : COL_TEXT);
    snprintf(value, sizeof(value), "%u", r->pan_updates);
    metric_cell(box, 11, value, COL_TEXT);
}

static void metrics_header(lv_obj_t *p) {
    label(p, 0, 114, FONT_BODY, COL_TEXT,
          "Wait averages smoothing sleep per frame. Queue, controller and display delays are separate.");
    label(p, 0, 154, FONT_CAPTION, COL_SUBTLE,
          "CPU and RSS show average / peak during measurement. 100% CPU equals one core. RSS is the app's "
          "resident memory.");
    label(p, 0, 187, FONT_CAPTION, COL_SUBTLE,
          "Pan times exclude manual control of the right stick. Peak shows the largest automatic command as a "
          "percentage of full travel.");
    label(p, 0, 220, FONT_CAPTION, COL_SUBTLE,
          "Changes count reversals. Breaks count early returns to centre. Updates count Pan commands. "
          "They cannot verify a camera turn.");
    label(p, 0, 253, FONT_CAPTION, COL_SUBTLE,
          "Cap shows the smoothing limit. Auto starts at 150 ms and adjusts up to 200 ms. Off bypasses smoothing and "
          "pacing #49.");
    label(p, 0, 286, FONT_CAPTION, COL_WARN,
          "M marks manual override of an automatic stick. * marks a failed or cancelled run. Missing or unused "
          "readings show --.");
    static const char *const titles[] = { "Run",       "Engine",   "Cap / #49", "Wait ms", "CPU %",  "RSS MiB",
                                          "Pan right", "Pan left", "Peak",      "Changes", "Breaks", "Updates" };
    _Static_assert(sizeof(titles) / sizeof(titles[0]) + 1 == sizeof(metric_x) / sizeof(metric_x[0]),
                   "One metric column for each title");
    for (size_t i = 0; i < sizeof(titles) / sizeof(titles[0]); ++i)
        label(p, metric_x[i], COL_Y + SP_S, FONT_CAPTION, COL_MUTED, titles[i]);
}

static void motion_header(lv_obj_t *p) {
    label(p, 0, 114, FONT_BODY, COL_TEXT,
          "Warm covers the first 10 s. Right and Left show estimated Mbps for each 15 s half and automatic Pan time.");
    label(p, 0, 154, FONT_CAPTION, COL_SUBTLE,
          "Likely motion means either direction rose by at least 25% and 0.5 Mbps over warm-up. Video traffic cannot "
          "verify a camera turn.");
    bool manual = false;
    const bench_state_t *s = app_bench_state();
    for (int i = 0; i < s->count && i < BENCH_COUNT && !manual; ++i) manual = s->row[i].manual_override;
    label(
        p, 0, 187, FONT_CAPTION, COL_WARN,
        manual
            ? "Manual override means you took over an automatic stick. Leave both sticks centred for a fair comparison."
        : g.used_move && g.used_pan
            ? "Move can also change the picture. Try Pan alone to isolate the camera. Unknown means no reliable "
              "comparison."
            : "Try Pan alone in a detailed scene. Unknown means Pan was off or the warm-up was incomplete.");
    label(p, 0, 220, FONT_CAPTION, COL_SUBTLE,
          "Low RX counts time in 5 s intervals below 1 Mbps. Min fps is the lowest decoder input rate in a measured 10 "
          "s window.");
    label(p, 0, 253, FONT_CAPTION, COL_SUBTLE,
          "A P95 of 20 ms means 95% of decoder input gaps were 20 ms or shorter. P99 uses 99%. 250+ means at least 250 "
          "ms.");
    label(p, 0, 286, FONT_CAPTION, COL_SUBTLE,
          "Gap ms totals gaps of 50 ms or more. A gap over 500 ms during measurement fails the run. Missing readings "
          "appear as --.");
    const char *const titles[] = {
        "Run",     "Engine",       "Warm Mbps", "Right Mbps / time", "Left Mbps / time", "Low RX",
        "Min fps", "P95 / P99 ms", "Gap ms",    "Motion signal"
    };
    for (size_t i = 0; i < sizeof(titles) / sizeof(titles[0]); ++i)
        label(p, detail_x[i], COL_Y + SP_S, FONT_CAPTION, COL_MUTED, titles[i]);
}

static void details(int page, view_t view) {
    const bench_state_t *s = app_bench_state();
    reset_view(view);
    g.page = page;
    lv_obj_t *p = g.w.panel;
    eyebrow(p, 0, 0, TEST_LABEL);
    label(p, 0, TITLE_Y, FONT_HERO, COL_TEXT, view == METRICS ? "Run metrics" : "Motion details");
    char text[132];
    snprintf(text, sizeof(text), "%s" BULLET "%s" BULLET "%d of %d complete", mode_name[s->mode],
             sticks(g.used_move, g.used_pan), s->passed, s->count);
    label(p, 806, 46, FONT_BODY, COL_PSN_HI, text);
    if (view == METRICS) metrics_header(p);
    else motion_header(p);
    int pos = 0;
    for (int i = 0; i < s->count && i < BENCH_COUNT; ++i) {
        if (s->row[i].result == BENCH_EMPTY) continue;
        if (pos >= page * PAGE_SIZE && pos < (page + 1) * PAGE_SIZE) {
            if (view == METRICS) metrics_row(&s->row[i], i, pos);
            else detail_row(&s->row[i], i, pos);
        }
        ++pos;
    }
    footer(page);
}

static void confirm_settings(void) {
    const bench_state_t *s = app_bench_state();
    int index = bench_recommend(s, g.goal);
    if (!g.comparable || index < 0 || index >= s->count || index != g.recommendation) return;
    const bench_row_t *r = &s->row[index];
    reset_view(CONFIRM);
    lv_obj_t *p = g.w.panel;
    eyebrow(p, 226, 119, TEST_LABEL);
    label(p, 226, 170, FONT_HERO, COL_TEXT, "Apply settings?");
    lv_obj_t *card = ctl_rect(p, AREA_W - 452, 216, CARD_R, COL_PSN_DEEP, LV_OPA_50);
    lv_obj_set_pos(card, 226, 264);
    char text[160], mode[80];
    snprintf(text, sizeof(text), "%s" BULLET "Run %d", goal_name[g.goal], index + 1);
    eyebrow(card, SP_2XL, 25, text);
    video(mode, sizeof(mode), r);
    snprintf(text, sizeof(text), "%s" BULLET "%s" BULLET "SDR", engine(r), mode);
    label(card, SP_2XL, 74, FONT_TITLE, COL_TEXT, text);
    snprintf(text, sizeof(text), "Improved pacing #49 %s" BULLET "%s", r->improved ? "on" : "off", smoothing(r));
    label(card, SP_2XL, 143, FONT_BODY, COL_SUBTLE, text);
    label(p, 226, 515, FONT_BODY, COL_TEXT,
          "Saving replaces the engine, video, pacing and smoothing settings for future streams.");
    label(p, 226, 557, FONT_BODY, COL_SUBTLE,
          r->core ? "Core uses LAN only. Saving keeps your PS5 pairing and saved route preference."
                  : "Your PS5 pairing stays unchanged. Cancel keeps your current settings.");
    button(A_DISMISS, 400, 630, ACTION_W, "Cancel");
    button(A_SAVE, 940, 630, ACTION_W, "Save settings");
    const char *advice =
        r->motion == BENCH_MOTION_LOW ? "Video traffic changed little. Check Motion details before saving." : "";
    g.w.message = label(p, 226, 770, FONT_BODY, COL_WARN, advice);
    if (bench_profile_audio(s, index) == BENCH_AUDIO_UNKNOWN)
        label(p, 226, 812, FONT_BODY, COL_WARN,
              "Audio unknown. Check sound in a regular stream before relying on this profile.");
    focus(A_DISMISS);
}

static void sticks_off(void) {
    bench_move_set(false);
    bench_pan_set(false);
}

static void show_results(void) {
    sticks_off();
    const bench_state_t *s = app_bench_state();
    g.goal = BENCH_PERFORMANCE;
    g.comparable = bench_comparison_ready(s);
    g.summary = false;
    if (g.comparable) {
        g.rows = bench_rank_rows(s, g.order);
        if (s->mode == BENCH_MODE_REPEAT) g.comparable = g.summary = group_repeat(s);
    }
    if (!g.comparable) {
        /* Keep incomplete data in its original order, without implying a winner. */
        g.rows = 0;
        for (int i = 0; i < s->count && i < BENCH_COUNT; ++i)
            if (s->row[i].result != BENCH_EMPTY) g.order[g.rows++] = i;
    }
    report(0);
}

/* A remote Enter can be queued before SDL reports a focus loss and delivered by
 * LVGL afterwards. Disarm setup as well as cancelling an active comparison. */
static bool g_background, g_hidden, g_unfocused;
static bool inactive(void) { return g_background || g_hidden || g_unfocused; }

static Uint32 held_ms(const hold_t *hold, Uint32 now) { return hold->down ? now - hold->start : 0; }

static void hold_change(hold_t *hold, bool down, Uint32 now) {
    if (down == hold->down) return;
    if (down) hold->start = now;
    /* A release can arrive just before the tick that would finish a valid hold. */
    else if (held_ms(hold, now) >= BENCH_CANCEL_HOLD_MS) g_cancel.completed = true;
    hold->down = down;
}

bool ui_bench_remote_back(bool down, bool repeat) {
    /* Keep consuming repeats while the result page replaces the progress strip. */
    static bool captured;
    if (!app_bench_running()) {
        bool consume = captured && (repeat || !down);
        if (!down || !repeat) captured = false;
        return consume;
    }
    captured = down;
    if (!inactive() && (!repeat || !down)) hold_change(&g_cancel.back, down, SDL_GetTicks());
    return true;
}

void ui_bench_contact(bench_contact_t event, int x, int y) {
    if (g.view != PROGRESS || !app_bench_running() || inactive()) return;
    if (event == BENCH_CONTACT_DOWN) lv_obj_update_layout(g.w.root);
    if (event == BENCH_CONTACT_CANCEL || !ui_tap_hit(g.w.action[A_CANCEL], x, y)) {
        g_cancel.touch.down = false;
    } else if (event == BENCH_CONTACT_DOWN || event == BENCH_CONTACT_UP) {
        /* Moving back inside after leaving the button never rearms a hold. */
        hold_change(&g_cancel.touch, event == BENCH_CONTACT_DOWN, SDL_GetTicks());
    }
}

static void cancel_tick(void) {
    input_pad_t pad;
    Uint32 now = SDL_GetTicks();
    unsigned serial = input_pad_serial();
    if (serial != g_cancel.serial) {
        g_cancel.serial = serial;
        g_cancel.circle.down = false;
    }
    if (input_pad_get(&pad)) hold_change(&g_cancel.circle, (pad.buttons & PAD_BTN_CIRCLE) != 0, now);
    else g_cancel.circle.down = false;
    Uint32 elapsed = LV_MAX(held_ms(&g_cancel.back, now), held_ms(&g_cancel.circle, now));
    elapsed = LV_MAX(elapsed, held_ms(&g_cancel.touch, now));
    if (g_cancel.completed || elapsed >= BENCH_CANCEL_HOLD_MS) {
        app_bench_cancel();
        return;
    }
    /* Redraw just the small hold bar, independently of the one-second clock. */
    unsigned step = elapsed / CANCEL_STEP_MS;
    if (step == g_cancel.drawn) return;
    g_cancel.drawn = step;
    lv_obj_set_width(g.w.cancel_fill, CANCEL_BAR_W * step * CANCEL_STEP_MS / BENCH_CANCEL_HOLD_MS);
}

void ui_bench_lifecycle(const SDL_Event *event) {
    bool blocked = inactive();
    switch (event->type) {
        case SDL_APP_WILLENTERBACKGROUND:
        case SDL_APP_DIDENTERBACKGROUND: g_background = true; break;
        case SDL_APP_DIDENTERFOREGROUND: g_background = false; break;
        case SDL_WINDOWEVENT:
            switch (event->window.event) {
                case SDL_WINDOWEVENT_FOCUS_LOST: g_unfocused = true; break;
                case SDL_WINDOWEVENT_FOCUS_GAINED: g_unfocused = false; break;
                case SDL_WINDOWEVENT_HIDDEN:
                case SDL_WINDOWEVENT_MINIMIZED: g_hidden = true; break;
                case SDL_WINDOWEVENT_SHOWN:
                case SDL_WINDOWEVENT_RESTORED: g_hidden = false; break;
                default: return;
            }
            break;
        default: return;
    }
    if (blocked || !inactive()) return;
    if (app_bench_running()) app_bench_cancel();
    sticks_off();
    if (g.view == SETUP) setup();
    else if (g.view == CONFIRM) ui_bench_back();
    else ui_bench_tick();
}

void ui_bench_open(void) {
    if (inactive() || g.view != CLOSED || app_bench_running()) return;
    sticks_off();
    g.mode = BENCH_MODE_QUICK;
    ui_cover(true);
    setup();
}

bool ui_bench_visible(void) { return g.view != CLOSED; }

void ui_bench_tick(void) {
    if (g.view == SETUP) {
        const app_host_t *host = app_host(app_selected());
        bool standby = host && host->state == HOST_STANDBY;
        if (standby != g.standby) {
            g.standby = standby;
            setup_note(app_bench_unavailable());
        }
        return;
    }
    if (g.view != PROGRESS) return;
    if (app_bench_running()) cancel_tick();
    const bench_state_t *s = app_bench_state();
    if (s->phase == BENCH_END) show_results();
    else update_progress(s);
}

void ui_bench_back(void) {
    switch (g.view) {
        case SETUP:
            sticks_off();
            reset_view(CLOSED);
            ui_cover(false);
            break;
        case PROGRESS: break; /* Only a timed hold or a lifecycle event can cancel a test. */
        case CONFIRM:
            report(g.page);
            focus(A_APPLY);
            break;
        case METRICS:
        case DETAILS: {
            action_t source = g.view == METRICS ? A_METRICS : A_DETAILS;
            report(g.summary ? 0 : g.page);
            focus(source);
            break;
        }
        case REPORT: setup(); break;
        case CLOSED: break;
    }
}

static void activate(action_t id) {
    if (!g.w.action[id]) return;
    switch (id) {
        case A_QUICK:
        case A_FULL:
        case A_PRESET:
        case A_REPEAT:
        case A_LATENCY:
        case A_EXTENDED:
            mode_set((bench_mode_t)(id - A_QUICK));
            focus(id);
            break;
        case A_MOVE:
        case A_PAN:
            stick_set(id == A_PAN);
            focus(id);
            break;
        case A_START: {
            bool move = bench_move_enabled(), pan = bench_pan_enabled();
            if (app_bench_start_mode(g.mode)) {
                g.saved = -1;
                g.used_move = move;
                g.used_pan = pan;
                progress();
            } else {
                const char *reason = app_bench_unavailable();
                setup_note(reason ? reason : "Check the local PS5 pairing and try again.");
            }
            break;
        }
        case A_RESULTS: show_results(); break;
        case A_PERFORMANCE:
        case A_BALANCED:
        case A_QUALITY:
        case A_BUFFER:
            g.goal = (bench_goal_t)(id - A_PERFORMANCE);
            report(g.page);
            focus(id);
            break;
        case A_PREVIOUS:
        case A_NEXT: {
            int page = g.page + (id == A_NEXT ? 1 : -1);
            if (g.view == DETAILS || g.view == METRICS) details(page, g.view);
            else report(page);
            break;
        }
        case A_METRICS:
        case A_DETAILS: {
            view_t view = id == A_METRICS ? METRICS : DETAILS;
            if (g.view == view) ui_bench_back();
            else details(g.summary && g.view == REPORT ? 0 : g.page, view);
            break;
        }
        case A_SUMMARY:
            g.summary = !g.summary;
            report(0);
            focus(A_SUMMARY);
            break;
        case A_APPLY: confirm_settings(); break;
        case A_DISMISS: ui_bench_back(); break;
        case A_SAVE:
            if (g.view != CONFIRM) break;
            if (bench_recommend(app_bench_state(), g.goal) == g.recommendation && app_bench_apply(g.goal)) {
                g.saved = g.goal;
                report(g.page);
            } else {
                lv_label_set_text_static(g.w.message, "Could not save. Your previous settings are still in use.");
                focus(A_DISMISS);
            }
            break;
        case A_EXIT:
            if (g.view == DETAILS || g.view == METRICS) setup();
            else ui_bench_back();
            break;
        case A_CANCEL: break; /* The touch router tracks this button from down to release. */
        default: break;
    }
}

void ui_bench_key(uint32_t key) {
    if (inactive() || g.view == CLOSED) return;
    if (key == LV_KEY_ESC) {
        ui_bench_back();
        return;
    }
    if (g.view == PROGRESS) return;
    if (key == LV_KEY_PREV) key = LV_KEY_UP;
    if (key == LV_KEY_NEXT) key = LV_KEY_DOWN;
    if (key == LV_KEY_ENTER) {
        activate(g.focus);
        return;
    }
    bool right = key == LV_KEY_RIGHT, horizontal = key == LV_KEY_LEFT || right;
    if (g.view == CONFIRM) {
        if (horizontal) focus(right ? A_SAVE : A_DISMISS);
        return;
    }
    if (g.view == REPORT || g.view == DETAILS || g.view == METRICS) {
        bool goals = g.focus >= A_PERFORMANCE && g.focus <= A_BUFFER;
        bool has_goals = g.w.action[A_PERFORMANCE] != NULL;
        if (horizontal) {
            if (g.focus == A_EXIT) activate(right ? A_NEXT : A_PREVIOUS);
            else if (goals) {
                if (right && g.focus < A_BUFFER) activate((action_t)(g.focus + 1));
                if (!right && g.focus > A_PERFORMANCE) activate((action_t)(g.focus - 1));
            } else if (g.focus == A_METRICS && right) focus(A_DETAILS);
            else if (g.focus == A_DETAILS) {
                if (!right) focus(A_METRICS);
                else focus(g.w.action[A_SUMMARY] ? A_SUMMARY : g.w.action[A_APPLY] ? A_APPLY : A_EXIT);
            } else if (g.focus == A_SUMMARY) focus(right ? (g.w.action[A_APPLY] ? A_APPLY : A_EXIT) : A_DETAILS);
            else if (g.focus == A_APPLY) focus(right ? A_EXIT : g.w.action[A_SUMMARY] ? A_SUMMARY : A_DETAILS);
        } else if (key == LV_KEY_UP) {
            if (goals) focus(A_EXIT);
            else if (has_goals) focus((action_t)(A_PERFORMANCE + g.goal));
            else focus(g.focus == A_EXIT ? A_DETAILS : A_EXIT);
        } else if (key == LV_KEY_DOWN) {
            focus(g.focus == A_EXIT || goals ? A_DETAILS : A_EXIT);
        }
        return;
    }
    action_t mode = (action_t)(A_QUICK + g.mode);
    action_t stick = g.mode == BENCH_MODE_QUICK || g.mode == BENCH_MODE_LATENCY ? A_MOVE : A_PAN;
    if (horizontal) {
        if (g.focus <= A_EXTENDED) {
            if (right && g.focus < A_EXTENDED) activate((action_t)(g.focus + 1));
            if (!right && g.focus > A_QUICK) activate((action_t)(g.focus - 1));
        } else if (g.focus == A_MOVE || g.focus == A_PAN) focus(right ? A_PAN : A_MOVE);
        else if (g.focus == A_START || g.focus == A_RESULTS) focus(right ? A_RESULTS : A_START);
    } else if (key == LV_KEY_UP) {
        if (g.focus == A_START || g.focus == A_RESULTS) focus(stick);
        else if (g.focus == A_MOVE || g.focus == A_PAN || g.focus == A_EXIT) focus(mode);
        else if (g.focus == A_LATENCY) focus(mode == A_FULL ? A_FULL : A_QUICK);
        else if (g.focus == A_EXTENDED) focus(mode == A_REPEAT ? A_REPEAT : A_PRESET);
        else focus(A_EXIT);
    } else if (key == LV_KEY_DOWN) {
        if (g.focus == A_EXIT) focus(mode);
        else if (g.focus <= A_REPEAT) focus(g.focus <= A_FULL ? A_LATENCY : A_EXTENDED);
        else if (g.focus <= A_EXTENDED) focus(stick);
        else if (g.focus == A_MOVE || g.focus == A_PAN) focus(A_START);
    }
}

void ui_bench_tap(int x, int y) {
    if (inactive() || !g.w.root) return;
    lv_obj_update_layout(g.w.root);
    for (int i = 0; i < A_ACTIONS; ++i) {
        if (!ui_tap_hit(g.w.action[i], x, y)) continue;
        activate((action_t)i);
        return;
    }
}
