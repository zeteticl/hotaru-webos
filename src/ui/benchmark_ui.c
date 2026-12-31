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

#define AREA_W     HOME_PANEL_W
#define AREA_H     (1080 - 2 * HOME_SAFE_Y)
#define HALF_W     ((AREA_W - SP_XL) / 2)
#define SECOND_X   (HALF_W + SP_XL)
#define BACK_W     254
#define BTN_H      76
#define CARD_R     24
#define TITLE_Y    35
#define MODES_Y    132
#define MODE_H     186
#define PAIR_Y     346
#define TIMELINE_Y 452
#define STICKS_Y   549
#define STICK_H    112
#define WARNING_Y  696
#define ACTION_Y   878
#define ACTION_W   388
#define FOCUS_MS   110

#define STRIP_H         164
#define STRIP_W         (AREA_W - 368)
#define CANCEL_W        268
#define BAR_H           9
#define STRIP_OPA       224
#define WARM_SECONDS    10u
#define MEASURE_SECONDS (BENCH_WINDOWS * 10u)
#define PAUSE_SECONDS   (BENCH_PAUSE_MS / 1000u)
#define RUN_SECONDS     (WARM_SECONDS + MEASURE_SECONDS + PAUSE_SECONDS)

#define BEST_Y    114
#define BEST_H    142
#define COL_Y     328
#define FIRST_Y   368
#define ROW_H     54
#define ROW_STEP  60
#define PAGE_SIZE 8
#define RANK_X    24
#define ENGINE_X  139
#define VIDEO_X   344
#define PACING_X  770
#define DELAY_X   938
#define GAPS_X    1142
#define FPS_X     1334
#define RX_X      1540
#define FPS_BAR_W 136

typedef enum { CLOSED, SETUP, PROGRESS, REPORT } view_t;
typedef enum {
    A_QUICK,
    A_FULL,
    A_MOVE,
    A_PAN,
    A_START,
    A_RESULTS,
    A_EXIT,
    A_PREVIOUS,
    A_NEXT,
    A_CANCEL,
    A_ACTIONS
} action_t;

static struct {
    view_t view;
    action_t focus;
    bool full, used_move, used_pan;
    bool standby, comparable;
    int page, rows, order[BENCH_COUNT];
    bench_phase_t phase;
    int index;
    unsigned seconds, retry;
    struct {
        lv_obj_t *root, *panel, *action[A_ACTIONS], *radio[2], *state[2], *start, *message;
        lv_obj_t *phase, *profile, *motion, *fill;
        ctl_toggle_t stick[2];
    } w;
} g;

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
    bool primary = id == A_START;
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

static void mode_card(int i) {
    lv_obj_t *o = control(i ? A_FULL : A_QUICK, i ? SECOND_X : 0, MODES_Y, HALF_W, MODE_H, COL_TRACK, LV_OPA_COVER);
    lv_obj_t *ring = ctl_rect(o, 28, 28, R_PILL, COL_SUBTLE, LV_OPA_COVER);
    lv_obj_set_pos(ring, SP_2XL, 33);
    lv_obj_center(ctl_rect(ring, 22, 22, R_PILL, COL_TRACK, LV_OPA_COVER));
    g.w.radio[i] = ctl_rect(ring, 14, 14, R_PILL, COL_PSN_HI, LV_OPA_COVER);
    lv_obj_center(g.w.radio[i]);
    label(o, 80, SP_XL, FONT_TITLE, COL_TEXT, i ? "Full test" : "Quick test");
    unsigned runs = i ? BENCH_COUNT : 8u;
    /* No pause follows the final run. Reconnects and retries add time. */
    unsigned minutes = (runs * RUN_SECONDS - PAUSE_SECONDS + 30u) / 60u;
    char duration[48];
    snprintf(duration, sizeof(duration), "%u runs   /   %u min+", runs, minutes);
    lv_obj_t *time = ctl_label(o, FONT_BODY, COL_PSN_HI, duration);
    lv_obj_align(time, LV_ALIGN_TOP_RIGHT, -SP_2XL, 30);
    label(o, SP_2XL, 85, FONT_BODY, COL_TEXT,
          i ? "720p60 or 1080p60" BULLET "H.264 or H.265" BULLET "10 or 20 Mbps"
            : "1080p60" BULLET "H.265" BULLET "20 Mbps");
    label(o, SP_2XL, 132, FONT_CAPTION, COL_SUBTLE,
          i ? "Compare all eight playback modes at each video setting."
            : "Compare eight playback modes at one video setting.");
}

static void mode_set(bool full) {
    g.full = full;
    for (int i = 0; i < 2; ++i) {
        bool selected = i == (int)full;
        lv_obj_set_style_bg_color(g.w.action[i], C(selected ? COL_ACCENT_DEEP : COL_TRACK), 0);
        lv_obj_set_style_bg_opa(g.w.radio[i], selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    }
    lv_label_set_text_static(g.w.start, full ? "Start full test" : "Start quick test");
}

static void stick_card(int i) {
    lv_obj_t *o = control(i ? A_PAN : A_MOVE, i ? SECOND_X : 0, STICKS_Y, HALF_W, STICK_H, COL_FROST, LV_OPA_10);
    label(o, SP_2XL, 18, FONT_HEADING, COL_TEXT, i ? "Right stick (Pan)" : "Left stick (Move)");
    label(o, SP_2XL, 62, FONT_CAPTION, COL_SUBTLE,
          i ? "Turn the camera left and right" : "Move the character left and right");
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
        problem ? problem : "Starting a new test replaces the last results. Results are cleared when you quit Hotaru.");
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
    mode_card(0);
    mode_card(1);
    eyebrow(p, 0, PAIR_Y, "ENGINE");
    label(p, 0, PAIR_Y + 36, FONT_BODY, COL_TEXT, "Lab X  /  Core #54");
    eyebrow(p, 486, PAIR_Y, "IMPROVED FRAME PACING");
    label(p, 486, PAIR_Y + 36, FONT_BODY, COL_TEXT, "Off  /  On");
    eyebrow(p, 1104, PAIR_Y, "SMOOTHING");
    label(p, 1104, PAIR_Y + 36, FONT_BODY, COL_TEXT, "Fixed 100 ms  /  Auto 150-200 ms");
    timeline();
    stick_card(0);
    stick_card(1);
    label(p, 0, WARNING_Y, FONT_BODY, COL_WARN,
          "Prepare a safe single-player scene. Stick movement can move your character or trigger other game actions.");
    label(p, 0, WARNING_Y + 40, FONT_BODY, COL_TEXT,
          "Enabled sticks sweep left and right only during measurement. Both switches turn off when the test ends.");
    g.w.start = button(A_START, 0, ACTION_Y, ACTION_W, "");
    const bench_state_t *s = app_bench_state();
    if (s->phase == BENCH_END && s->count > 0)
        button(A_RESULTS, ACTION_W + SP_XL, ACTION_Y, ACTION_W, "View last results");
    g.w.message = label(p, 0, 805, FONT_CAPTION, COL_SUBTLE, "");
    lv_obj_set_width(g.w.message, AREA_W);
    char timing[112];
    snprintf(timing, sizeof(timing), "Allow %u s per run plus time to connect to the PS5.", RUN_SECONDS);
    label(p, 882, ACTION_Y + SP_S, FONT_CAPTION, COL_SUBTLE, timing);
    snprintf(timing, sizeof(timing), "If Remote Play is in use, Hotaru retries the same run after %u s, then %u s.",
             PAUSE_SECONDS, 2u * PAUSE_SECONDS);
    label(p, 882, ACTION_Y + 42, FONT_CAPTION, COL_SUBTLE, timing);
    setup_note(app_bench_unavailable());
    mode_set(g.full);
    focus(g.full ? A_FULL : A_QUICK);
}

static const char *sticks(bool move, bool pan) {
    if (move) return pan ? "Move + Pan" : "Move only";
    return pan ? "Pan only" : "Sticks off";
}

static const char *engine(const bench_row_t *r) { return r->core ? "Core #54" : "Lab X"; }
static const char *smoothing(const bench_row_t *r) { return r->adaptive ? "Auto 150-200 ms" : "Fixed 100 ms"; }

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
    button(A_CANCEL, AREA_W - CANCEL_W - SP_2XL, 44, CANCEL_W, "Cancel test");
    lv_obj_t *back = ctl_label(p, FONT_CAPTION, COL_SUBTLE, "Back also cancels");
    lv_obj_align(back, LV_ALIGN_TOP_RIGHT, -78, 126);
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
    lv_obj_set_width(g.w.fill, STRIP_W * (s->index * RUN_SECONDS + elapsed) / (RUN_SECONDS * s->count));
    if (!new_phase) return;
    video(mode, sizeof(mode), r);
    if (s->phase == BENCH_PAUSE && !s->retry && r->reason)
        snprintf(detail, sizeof(detail), "%s" BULLET "%s" BULLET "%s", engine(r), mode, r->reason);
    else
        snprintf(detail, sizeof(detail), "%s" BULLET "%s" BULLET "Improved pacing %s" BULLET "%s", engine(r), mode,
                 r->improved ? "on" : "off", smoothing(r));
    lv_label_set_text(g.w.profile, detail);
    const char *motion = sticks(g.used_move, g.used_pan);
    if ((g.used_move || g.used_pan) && s->phase != BENCH_MEASURE)
        lv_label_set_text_fmt(g.w.motion, "%s   /   Idle", motion);
    else lv_label_set_text(g.w.motion, motion);
}

static void best_value(lv_obj_t *box, int x, const char *value, const char *unit) {
    label(box, x, 28, FONT_DISPLAY, COL_TEXT, value);
    label(box, x, 89, FONT_CAPTION, COL_PSN_HI, unit);
}

static const char *best_reason(const bench_state_t *s) {
    const bench_row_t *a = &s->row[g.order[0]], *b = &s->row[g.order[1]];
    if (a->gaps_min != b->gaps_min) return "Fewest gaps per minute";
    if (a->accepted_fps != b->accepted_fps) return "Tie won on accepted fps";
    if (a->stream.height != b->stream.height) return "Tie won on resolution";
    if (a->max_gap_ms != b->max_gap_ms) return b->max_gap_ms < 0 ? "Longest gap available" : "Smaller peak gap";
    return "First of the tied runs";
}

static void recommendation(const bench_state_t *s) {
    lv_obj_t *box = ctl_rect(g.w.panel, AREA_W, BEST_H, CARD_R, COL_PSN_DEEP, LV_OPA_50);
    lv_obj_set_y(box, BEST_Y);
    if (!g.comparable) {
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
    const bench_row_t *r = &s->row[g.order[0]];
    char text[190], mode[80];
    eyebrow(box, SP_2XL, 16, "RECOMMENDED   /   BEST MEASURED");
    label(box, 548, 16, FONT_CAPTION, COL_TEXT, best_reason(s));
    video(mode, sizeof(mode), r);
    snprintf(text, sizeof(text), "%s" BULLET "%s", engine(r), mode);
    label(box, SP_2XL, 51, FONT_HEADING, COL_TEXT, text);
    snprintf(text, sizeof(text), "Improved pacing %s" BULLET "%s" BULLET "Settings unchanged",
             r->improved ? "on" : "off", smoothing(r));
    label(box, SP_2XL, 97, FONT_CAPTION, COL_SUBTLE, text);
    snprintf(text, sizeof(text), "%.2f", r->gaps_min);
    best_value(box, 940, text, "Gaps / min");
    snprintf(text, sizeof(text), "%.2f", r->accepted_fps);
    best_value(box, 1215, text, "Accepted fps");
    if (r->max_gap_ms >= 0) snprintf(text, sizeof(text), "%d ms", r->max_gap_ms);
    else snprintf(text, sizeof(text), "--");
    best_value(box, 1474, text, "Longest gap");
}

static void result_row(const bench_row_t *r, int index, int position) {
    int y = FIRST_Y + (position % PAGE_SIZE) * ROW_STEP;
    bool ok = r->result == BENCH_OK;
    bool first = g.comparable && position == 0;
    lv_obj_t *box = ctl_rect(g.w.panel, AREA_W, ROW_H, R_SM, first ? COL_PSN_DEEP : COL_FROST,
                             first          ? LV_OPA_50
                             : position % 2 ? LV_OPA_10
                                            : 14);
    lv_obj_set_y(box, y);
    char text[96];
    if (g.comparable) snprintf(text, sizeof(text), "#%d", position + 1);
    else snprintf(text, sizeof(text), "%d", index + 1);
    label(box, RANK_X, 13, FONT_BODY, first ? COL_PSN_HI : COL_SUBTLE, text);
    label(box, ENGINE_X, 13, FONT_BODY, COL_TEXT, engine(r));
    video(text, sizeof(text), r);
    label(box, VIDEO_X, 15, FONT_CAPTION, COL_TEXT, text);
    label(box, PACING_X, 15, FONT_CAPTION, COL_SUBTLE, r->improved ? "On" : "Off");
    label(box, DELAY_X, 15, FONT_CAPTION, COL_SUBTLE, r->adaptive ? "Auto" : "100 ms");
    if (!ok) {
        const char *reason = r->reason ? r->reason : r->result == BENCH_CANCELLED ? "Cancelled" : "Failed";
        label(box, GAPS_X, 15, FONT_CAPTION, COL_WARN, reason);
        return;
    }
    if (!isfinite(r->accepted_fps) || !isfinite(r->gaps_min) || !isfinite(r->mbps) || r->accepted_fps <= 0 ||
        r->gaps_min < 0 || r->mbps <= 0) {
        label(box, GAPS_X, 15, FONT_CAPTION, COL_WARN, "Invalid measurement");
        return;
    }
    snprintf(text, sizeof(text), "%.2f", r->gaps_min);
    label(box, GAPS_X, 13, FONT_BODY, COL_PSN_HI, text);
    snprintf(text, sizeof(text), "%.2f", r->accepted_fps);
    label(box, FPS_X, SP_S, FONT_CAPTION, COL_TEXT, text);
    lv_obj_t *bar = ctl_rect(box, FPS_BAR_W, 4, R_PILL, COL_LINE, LV_OPA_COVER);
    lv_obj_set_pos(bar, FPS_X, 39);
    int width = (int)(LV_MIN(r->accepted_fps, 60.0) * FPS_BAR_W / 60.0);
    ctl_rect(bar, width, 4, R_PILL, COL_ACCENT_HI, LV_OPA_COVER);
    snprintf(text, sizeof(text), "%.2f", r->mbps);
    label(box, RX_X, 13, FONT_BODY, COL_TEXT, text);
}

static int page_count(void) { return LV_MAX(1, (g.rows + PAGE_SIZE - 1) / PAGE_SIZE); }

static void report(int page) {
    const bench_state_t *s = app_bench_state();
    reset_view(REPORT);
    g.page = page;
    lv_obj_t *p = g.w.panel;
    eyebrow(p, 0, 0, TEST_LABEL);
    label(p, 0, TITLE_Y, FONT_HERO, COL_TEXT, "Benchmark results");
    char text[160];
    snprintf(text, sizeof(text), "%s" BULLET "%d of %d passed" BULLET "%s",
             s->count == BENCH_COUNT ? "Full test" : "Quick test", s->passed, s->count,
             sticks(g.used_move, g.used_pan));
    label(p, 880, SP_S, FONT_BODY, COL_PSN_HI, text);
    if (!g.comparable && s->passed == s->count) label(p, 880, 50, FONT_BODY, COL_TEXT, "Results could not be matched.");
    else if (s->note) label(p, 880, 50, FONT_BODY, COL_TEXT, s->note);
    recommendation(s);
    label(p, 0, 268, FONT_CAPTION, COL_TEXT,
          "Gaps/min = gaps of 50 ms or more between frames accepted by the TV decoder x 60 / measured seconds.");
    label(p, 0, 296, FONT_CAPTION, COL_SUBTLE,
          g.comparable ? "Fewer gaps win. Ties favor higher accepted fps, then 1080p, then a smaller peak gap. "
                         "The blue bar shows decoder input against 60 fps."
                       : "The blue bar shows decoder input against 60 fps. "
                         "RX Mbps is the video data received in megabits per second.");
    const int x[] = { RANK_X, ENGINE_X, VIDEO_X, PACING_X, DELAY_X, GAPS_X, FPS_X, RX_X };
    const char *const titles[] = { g.comparable ? "Rank" : "Run",
                                   "Engine",
                                   "Video target",
                                   "Pacing",
                                   "Smoothing",
                                   "Gaps/min",
                                   "Accepted fps",
                                   "RX Mbps" };
    for (size_t i = 0; i < sizeof(x) / sizeof(x[0]); ++i)
        label(p, x[i], COL_Y + SP_S, FONT_CAPTION, COL_MUTED, titles[i]);
    for (int i = page * PAGE_SIZE; i < g.rows && i < (page + 1) * PAGE_SIZE; ++i)
        result_row(&s->row[g.order[i]], g.order[i], i);
    if (page > 0) button(A_PREVIOUS, 0, ACTION_Y, BACK_W, LV_SYMBOL_LEFT "   Previous");
    snprintf(text, sizeof(text), "Page %d / %d", page + 1, page_count());
    lv_obj_t *number = label(p, BACK_W, ACTION_Y + SP_XL, FONT_BODY, COL_TEXT, text);
    lv_obj_set_width(number, 492 - BACK_W);
    lv_obj_set_style_text_align(number, LV_TEXT_ALIGN_CENTER, 0);
    if (page + 1 < page_count()) button(A_NEXT, 492, ACTION_Y, BACK_W, "Next   " LV_SYMBOL_RIGHT);
    label(p, 810, ACTION_Y + 26, FONT_CAPTION, COL_SUBTLE,
          g.comparable ? "All runs completed. Settings unchanged." : "Shown in test order. Settings unchanged.");
    button(A_EXIT, AREA_W - BACK_W, ACTION_Y, BACK_W, "Back to setup");
    focus(A_EXIT);
}

static void sticks_off(void) {
    bench_move_set(false);
    bench_pan_set(false);
}

static void show_results(void) {
    sticks_off();
    const bench_state_t *s = app_bench_state();
    g.comparable = bench_comparison_ready(s);
    if (g.comparable) g.rows = bench_rank_rows(s, g.order);
    else {
        /* Keep incomplete data in its original order, without implying a winner. */
        g.rows = 0;
        for (int i = 0; i < s->count && i < BENCH_COUNT; ++i)
            if (s->row[i].result != BENCH_EMPTY) g.order[g.rows++] = i;
    }
    report(0);
}

void ui_bench_open(void) {
    if (g.view != CLOSED || app_bench_running()) return;
    sticks_off();
    g.full = false;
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
        case PROGRESS:
            app_bench_cancel();
            ui_bench_tick();
            break;
        case REPORT: setup(); break;
        case CLOSED: break;
    }
}

static void activate(action_t id) {
    if (!g.w.action[id]) return;
    switch (id) {
        case A_QUICK:
        case A_FULL:
            mode_set(id == A_FULL);
            focus(id);
            break;
        case A_MOVE:
        case A_PAN:
            stick_set(id == A_PAN);
            focus(id);
            break;
        case A_START: {
            bool move = bench_move_enabled(), pan = bench_pan_enabled();
            if (app_bench_start(g.full)) {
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
        case A_PREVIOUS: report(g.page - 1); break;
        case A_NEXT: report(g.page + 1); break;
        case A_CANCEL:
        case A_EXIT: ui_bench_back(); break;
        default: break;
    }
}

void ui_bench_key(uint32_t key) {
    if (g.view == CLOSED) return;
    if (key == LV_KEY_ESC) {
        ui_bench_back();
        return;
    }
    if (g.view == PROGRESS) return;
    if (key == LV_KEY_PREV) key = LV_KEY_UP;
    if (key == LV_KEY_NEXT) key = LV_KEY_DOWN;
    if (g.view == REPORT) {
        if (key == LV_KEY_LEFT || key == LV_KEY_UP) activate(A_PREVIOUS);
        else if (key == LV_KEY_RIGHT || key == LV_KEY_DOWN) activate(A_NEXT);
        else if (key == LV_KEY_ENTER) ui_bench_back();
        return;
    }
    if (key == LV_KEY_ENTER) {
        activate(g.focus);
        return;
    }
    bool right = key == LV_KEY_RIGHT;
    if (key == LV_KEY_LEFT || right) {
        if (g.focus == A_QUICK || g.focus == A_FULL) activate(right ? A_FULL : A_QUICK);
        else if (g.focus == A_MOVE || g.focus == A_PAN) focus(right ? A_PAN : A_MOVE);
        else if (g.focus == A_START || g.focus == A_RESULTS) focus(right ? A_RESULTS : A_START);
    } else if (key == LV_KEY_UP) {
        if (g.focus == A_START || g.focus == A_RESULTS) focus(g.full ? A_PAN : A_MOVE);
        else if (g.focus == A_MOVE || g.focus == A_PAN || g.focus == A_EXIT) focus(g.full ? A_FULL : A_QUICK);
        else focus(A_EXIT);
    } else if (key == LV_KEY_DOWN) {
        if (g.focus == A_EXIT) focus(g.full ? A_FULL : A_QUICK);
        else if (g.focus == A_QUICK || g.focus == A_FULL) focus(g.full ? A_PAN : A_MOVE);
        else if (g.focus == A_MOVE || g.focus == A_PAN) focus(A_START);
    }
}

void ui_bench_tap(int x, int y) {
    if (!g.w.root) return;
    lv_obj_update_layout(g.w.root);
    for (int i = 0; i < A_ACTIONS; ++i) {
        if (!ui_tap_hit(g.w.action[i], x, y)) continue;
        activate((action_t)i);
        return;
    }
}
