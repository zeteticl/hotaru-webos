/* chiaki/session_real.c - the real libchiaki backend (see session.h).
 *
 * Compiled only when HOTARU_HAVE_LIBCHIAKI is set (libchiaki is linked, see
 * CHIAKI_LIB_STAGING in CMakeLists.txt); the simulated backend is session.c.
 *
 * Threading: libchiaki runs the session and the registration on its own
 * threads, so every callback only queues a copy of the event; session_poll()
 * and session_reg_poll() drain the queues on the main thread. No LVGL or app
 * state is ever touched from a libchiaki thread.
 *
 * Media: libchiaki delivers the video frames and the Opus packets on its network
 * receive thread, which must never block or the stream socket overflows. Both go
 * through media/feeder.h: one worker thread feeds NDL the video, another decodes
 * the Opus and plays the PCM. While streaming, session_poll() logs a stats line
 * every STATS_MS (frame rate, bitrate, losses, socket drops, queue depth). PSN runs on detached SDL
 * threads (the OAuth token exchange with libcurl/json-c, and the device list via
 * chiaki_holepunch_list_devices); every result carries an operation id and stale
 * ones are dropped. The PSN connection (holepunch connect, with the regist the
 * library runs inside its session thread) and access-token refresh are
 * implemented. Discovery runs chiaki_discovery_service; its callback copies the
 * host list under the lock for session_discovery_list().
 */
#include "session.h"

#ifdef HOTARU_HAVE_LIBCHIAKI

#include <SDL.h>
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "../net/psn_transfer.h"
#include <json-c/json.h>

#include <chiaki/audioreceiver.h>
#include <chiaki/common.h>
#include <chiaki/controller.h>
#include <chiaki/discovery.h>
#include <chiaki/discoveryservice.h>
#include <chiaki/log.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/orientation.h>
#include <chiaki/regist.h>
#include <chiaki/session.h>

#include "../input/haptic.h"
#include "../input/input.h"
#include "bench_session.h"
#include "startup.h"
#include "lab_metrics.h"
#include "socket_drops.h"
#ifdef HOTARU_HAVE_CORE
#include "core_loader.h"
#endif
#include "../log.h"
#include "../media/feeder.h"
#include "../media/ndl.h"
#include "../media/pacer.h"

#define EV_QUEUE      32
#define VIDEO_SLOTS   48                /* 0.8 s of 60 fps video: the smoothing delay waits here */
#define AUDIO_SLOTS   64                /* 0.64 s of 10 ms Opus packets */
#define STREAM_RCVBUF (4 * 1024 * 1024) /* Linux caps it at net.core.rmem_max (512 KB on the TV) */
#define STATS_MS      10000
#define LIVE_MS       1000 /* the live rate the stream menu shows: a window this long, */
#define LIVE_SMOOTH   0.35 /* smoothed into the value it displayed before (session_stats) */

/* Sony's OAuth endpoint, exactly as chiaki-ng gui/include/psnaccountid.h builds it */
#define PSN_CLIENT_ID "ba495a24-818c-472b-b12d-ff231c1b5745"
#define PSN_REDIRECT  "https://remoteplay.dl.playstation.net/remoteplay/redirect"
#define PSN_SCOPE                                                                                                      \
    "psn:clientapp%20referenceDataService:countryConfig.read%20"                                                       \
    "pushNotification:webSocket.desktop.connect%20sessionManager:remotePlaySession.system.update"
#define PSN_AUTH_URL                                                                                                   \
    "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize"                                                \
    "?service_entity=urn:service-entity:psn&response_type=code&client_id=" PSN_CLIENT_ID "&redirect_uri=" PSN_REDIRECT \
    "&scope=" PSN_SCOPE "&request_locale=en_US&ui=pr"                                                                  \
    "&service_logo=ps&layout_type=popup&smcid=remoteplay&prompt=always&PlatformPrivacyWs1=minimal&"
#define PSN_TOKEN_URL     "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token"
#define PSN_CLIENT_SECRET "mvaiZkRsAsI1IBkY" /* chiaki-ng gui/include/psnaccountid.h */
#define PSN_SCOPE_PLAIN                                                                                                \
    "psn:clientapp referenceDataService:countryConfig.read "                                                           \
    "pushNotification:webSocket.desktop.connect sessionManager:remotePlaySession.system.update"

static SDL_mutex *g_lock;
static bool g_lib_init;
static ChiakiLog g_log;

static ChiakiSession g_session;
static atomic_bool g_session_active;

/* the pad's motion turned into an orientation, as chiaki-ng does for an evdev motion node (Setsu). The tracker
 * starts fresh whenever motion comes back: after a forward without it (the menu, a lost pad), after a session
 * ended, and when the count went backwards (a node that was opened again). A fresh start points straight ahead,
 * so it is kept for those: a gap over MOTION_GAP_US in the same node's samples (a late forward) only moves the
 * tracker's clock on, so one old sample is never integrated over the gap and the orientation does not jump. */
#define MOTION_GAP_US 100000u
static ChiakiOrientationTracker g_orient;
static ChiakiAccelNewZero g_accel_zero;
static uint32_t g_motion_seq, g_motion_ts;
static bool g_motion_was;

/* why this sample cannot follow the last one the tracker took, or NULL when it can */
static const char *motion_jumped(const session_pad_t *pad) {
    if (!g_motion_was) return "motion came back";
    if (pad->motion_seq == g_motion_seq) return NULL; /* the same sample again: nothing new */
    return (int32_t)(pad->motion_seq - g_motion_seq) < 0 ? "the sample count went back" : NULL;
}

static config_host_t g_host;
static bool g_using_core; /* session owner, main thread only */
/* Only the main thread selects a profile and reads completed intervals. The
 * feeders use the existing atomic playback snapshot and locked counters. */
static const char *const g_lab_vars[] = { "HOTARU_LAB_FEEDBACK", "HOTARU_LAB_AUDIO_FEC", "HOTARU_LAB_REORDER" };
enum { LAB_VAR_COUNT = sizeof(g_lab_vars) / sizeof(g_lab_vars[0]) };
static struct {
    bool active;
    stream_settings_t stream;
    lab_settings_t lab;
    bench_window_t window;
    unsigned previous_restarts;
    char *saved_env[LAB_VAR_COUNT];
} g_bench;

static const lab_settings_t *active_lab(void) { return g_bench.active ? &g_bench.lab : &config_get()->lab; }
static int active_smooth_ms(void) { return g_bench.active ? g_bench.stream.smooth_ms : config_get()->stream.smooth_ms; }

#ifdef HOTARU_HAVE_CORE
static const session_core_api_t *g_core;
#endif
static session_pad_t g_last_pad;               /* last pad state, for tests/diagnostics */
static int8_t g_lab_touch_ids[2] = { -1, -1 }; /* previous Lab X snapshot, main thread only */
static session_event_t g_sessq[EV_QUEUE];
static unsigned g_sess_head, g_sess_tail;

static ChiakiRegist g_regist;
static bool g_regist_active;
static unsigned g_reg_gen;    /* bumped per operation; stale queued results are dropped */
static unsigned g_regist_gen; /* generation of the running chiaki_regist */
static bool g_psn_fetching;
static unsigned g_fetch_gen;      /* generation of the in-flight device fetch */
static bool g_psn_connect_active; /* a PSN holepunch connect is being set up on a worker */
static bool g_psn_cancel;         /* the user disconnected during that setup */

static bool psn_ensure_token(int ai); /* refresh the access token if it has expired (defined below) */
static char g_regist_addr[64];
static session_reg_event_t g_regq[EV_QUEUE];
static unsigned g_reg_head, g_reg_tail;

static void lock_init(void) {
    if (!g_lock) g_lock = SDL_CreateMutex();
}

/* Only numeric Lab records and the generic error marker can reach the file.
 * Filter before formatting a second copy of all libchiaki protocol traffic. */
static void log_cb(ChiakiLogLevel level, const char *msg, void *user) {
    (void)user;
    if (level == CHIAKI_LOG_INFO && !strncmp(msg, "HL ", 3)) lab_record(msg, SDL_GetTicks());
    if (level == CHIAKI_LOG_INFO && !strncmp(msg, "Switched to profile ", 20)) {
        int index;
        unsigned w, h;
        if (sscanf(msg, "Switched to profile %d, resolution: %ux%u", &index, &w, &h) == 3) {
            char out[100];
            snprintf(out, sizeof(out), "HL display profile=%d width=%u height=%u", index, w, h);
            lab_record(out, SDL_GetTicks());
            log_msg("HL display profile=%d width=%u height=%u", index, w, h);
        }
    }
    if (level != CHIAKI_LOG_ERROR && (level != CHIAKI_LOG_INFO || strncmp(msg, "HL ", 3))) return;
    log_msg("chiaki: [%c] %s", chiaki_log_level_char(level), msg);
}

static void lib_init(void) {
    lock_init();
    if (g_lib_init) return;
    chiaki_lib_init();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    chiaki_log_init(&g_log, CHIAKI_LOG_DEBUG | CHIAKI_LOG_INFO | CHIAKI_LOG_WARNING | CHIAKI_LOG_ERROR, log_cb, NULL);
    g_lib_init = true;
}

/* ---------- event queue ---------- */

static void sess_push_locked(const session_event_t *ev) {
    if (g_psn_connect_active && g_psn_cancel) return;
    if (ev->type == SESSION_EV_RUMBLE || ev->type == SESSION_EV_TRIGGERS || ev->type == SESSION_EV_TRIGGER_POWER) {
        /* coalesce: only the latest level or effect matters, and a stall must not fill the queue with old
         * ones (a full queue drops the newest, which can be the one that turns the motors or the triggers off) */
        for (unsigned i = g_sess_tail; i != g_sess_head; i--) {
            unsigned slot = (i - 1) % EV_QUEUE;
            if (g_sessq[slot].type == ev->type) {
                g_sessq[slot] = *ev;
                return;
            }
        }
    }
    if (g_sess_tail - g_sess_head < EV_QUEUE) g_sessq[g_sess_tail++ % EV_QUEUE] = *ev;
    else if (ev->type == SESSION_EV_QUIT) g_sessq[(g_sess_tail - 1) % EV_QUEUE] = *ev; /* full: a quit wins */
}

static void sess_push(const session_event_t *ev) {
    if (g_lock) SDL_LockMutex(g_lock);
    sess_push_locked(ev);
    if (g_lock) SDL_UnlockMutex(g_lock);
}

/* a session that is over leaves no rumble level or trigger effect queued to turn the motors or the
 * resistance back on after the app has freed them (conn_close) */
static void sess_drop_feedback_locked(void) {
    unsigned w = g_sess_head;
    for (unsigned i = g_sess_head; i != g_sess_tail; i++) {
        session_event_t ev = g_sessq[i % EV_QUEUE];
        if (ev.type != SESSION_EV_RUMBLE && ev.type != SESSION_EV_TRIGGERS && ev.type != SESSION_EV_TRIGGER_POWER)
            g_sessq[w++ % EV_QUEUE] = ev;
    }
    g_sess_tail = w;
}

/* ---------- rumble from a PS5's haptics (input/haptic.h) ----------
 * The session says it has a DualSense, so a PS5 sends its haptics stream, which plays as rumble. When
 * the stream stops the motors stop: session_poll() sends a release after HAPTIC_IDLE_MS without a frame.
 * libchiaki calls haptics_frame_cb() on its receive thread; g_lock guards the state it shares with
 * session_poll(), and its queue push happens in the same critical section, so a release cannot overtake
 * a level that was just queued. */
#define HAPTIC_IDLE_MS 150
static haptic_acc_t g_haptic; /* guarded by g_lock */
static bool g_haptic_logged;  /* receive thread, before its first frame */
static bool g_haptic_live;    /* guarded by g_lock: at least one frame since the last release */
static bool g_haptic_on;      /* guarded by g_lock: a level above 0 is playing */
static uint32_t g_haptic_at;  /* guarded by g_lock: SDL_GetTicks() of the last frame */

/* forget the stream: its partial batch too, so the next burst does not average it in */
static void haptics_clear(void) {
    if (g_lock) SDL_LockMutex(g_lock);
    haptic_reset(&g_haptic);
    g_haptic_live = false;
    g_haptic_on = false;
    g_haptic_at = 0;
    sess_drop_feedback_locked();
    if (g_lock) SDL_UnlockMutex(g_lock);
}

static void haptics_frame_cb(uint8_t *buf, size_t size, void *user) {
    (void)user;
    if (!g_haptic_logged) {
        g_haptic_logged = true;
        log_msg("session: haptics from the console (%zu bytes a frame), played as rumble", size);
    }
    uint8_t level;
    if (g_lock) SDL_LockMutex(g_lock);
    g_haptic_live = true;
    g_haptic_at = SDL_GetTicks();
    if (haptic_feed(&g_haptic, buf, size, &level)) {
        g_haptic_on = level > 0;
        session_event_t ev = { .type = SESSION_EV_RUMBLE, .rumble_left = level, .rumble_right = level };
        sess_push_locked(&ev);
    }
    if (g_lock) SDL_UnlockMutex(g_lock);
}

static void reg_push(const session_reg_event_t *ev) {
    if (g_lock) SDL_LockMutex(g_lock);
    if (g_reg_tail - g_reg_head < EV_QUEUE) g_regq[g_reg_tail++ % EV_QUEUE] = *ev;
    else if (ev->type != REG_EV_PROGRESS) g_regq[(g_reg_tail - 1) % EV_QUEUE] = *ev; /* full: a result wins */
    if (g_lock) SDL_UnlockMutex(g_lock);
}

/* ---------- stream stats (counted on libchiaki's threads, logged by session_poll) ---------- */

static struct {
    startup_trace_t startup;
    bool connected; /* counting starts at the active engine's connected event */
    session_socket_t socket_id;
    unsigned report_id;
    uint32_t since_ms;
    bool window_started;
    unsigned frames, frames_lost, recovered, fec_failures, idr_requests;
    uint64_t bytes;
    uint32_t last_frame_ms;                          /* arrival of the previous frame */
    unsigned gap_max_ms;                             /* the longest wait between two frames arriving */
    unsigned push_max_ms;                            /* the longest NDL_DirectVideoPlay call */
    unsigned video_query_max_ms, audio_query_max_ms; /* longest individual NDL queue status calls */
    unsigned video_wait_max_ms;                      /* time in the feeder before this frame's own pacing wait */
    int vbuf_max, abuf_max_ms;                       /* NDL's render queue (frames) and unplayed audio, -1 unknown */
    unsigned video_accepted, video_rejects, audio_rejects; /* NDL calls, not hardware decode completion */
    unsigned audio_attempts, audio_drops;                  /* PCM submissions and refused Opus packets, respectively */
    bool have_accepted;
    uint32_t last_accepted_ms; /* retained across report windows, reset by media_begin */
    int accepted_submit_gap_max;
    unsigned accepted_submit_gap_ge50, audio_skips;
    /* Only benchmark sessions collect these, under the same lock as the window counters. */
    bool benchmark;
    uint64_t first_bytes;
    uint64_t wait_ms; /* elapsed video pacing sleeps, attributed on submission */
    unsigned stall_ms, hist[BENCH_HIST_MAX_MS + 1];
    unsigned pace_restarts; /* smoothing: stalls longer than the delay (pacer_t.restarts) */
    /* session_stats(): monotonic totals and the live window over them, for the stream menu */
    uint64_t total_frames, total_bytes;
    uint32_t live_ms; /* when the live window started, 0 = not yet */
    uint64_t live_bytes, live_frames;
    bool live_valid; /* at least one window has closed */
    double live_mbps, live_fps;
} g_stats;

/* ---------- media: off libchiaki's receive thread (media/feeder.h) ---------- */

enum { AUDIO_HEADER, AUDIO_FRAME };

static feeder_t *g_video_feed, *g_audio_feed;
static ChiakiOpusDecoder g_opus;
static ChiakiAudioSink g_opus_sink; /* the decoder's own sink, driven from the audio feeder thread */
static uint32_t g_audio_channels = 2;

/* Smooth playback (stream.smooth_ms, read live): the video feeder holds every frame until its
 * slot on an even cadence (media/pacer.h), and the audio feeder keeps the same delay queued so
 * picture and sound stay together and a stall drains the queue instead of NDL running dry. */
static pacer_t g_vpace; /* video feeder thread only */
static double g_frame_ms = 1000.0 / 60;
static SDL_atomic_t g_av_delay_ms; /* the video delay the pacer adds right now, for the audio side */
/* Only the main thread reads the live settings. Both feeders see an atomic snapshot. */
enum { PACE_LIMIT = 511, PACE_AUTO = 512, PACE_IMPROVED = 1024, PACE_SCHEDULE = 2048, PACE_STATS = 4096 };
static SDL_atomic_t g_pace;
static void sync_playback(void) {
    const lab_settings_t *lab = active_lab();
    int bits = (active_smooth_ms() & PACE_LIMIT) | (lab->adaptive ? PACE_AUTO : 0) |
               (lab->improved ? PACE_IMPROVED : 0) | (lab->improved_schedule ? PACE_SCHEDULE : 0) |
               (lab->logging && lab->extended_stats ? PACE_STATS : 0);
    if (SDL_AtomicGet(&g_pace) != bits) SDL_AtomicSet(&g_pace, bits);
}
static bool g_audio_refill = true; /* audio feeder thread: build the queue up before playing */

/* g_lock held. Measure successful NDL call completions, not presentation.
 * A gap belongs to the window where its second submission succeeded. */
static void video_submission_locked(bool accepted, uint32_t now) {
    startup_submit(&g_stats.startup, now, accepted);
    if (!accepted) {
        ++g_stats.video_rejects;
        return;
    }
    ++g_stats.video_accepted;
    if (g_stats.have_accepted) {
        uint32_t delta = now - g_stats.last_accepted_ms;
        int gap = delta > INT_MAX ? INT_MAX : (int)delta;
        if (gap > g_stats.accepted_submit_gap_max) g_stats.accepted_submit_gap_max = gap;
        if (gap >= 50) ++g_stats.accepted_submit_gap_ge50;
        if (g_stats.benchmark) {
            ++g_stats.hist[delta < BENCH_HIST_MAX_MS ? delta : BENCH_HIST_MAX_MS];
            if (gap >= 50) g_stats.stall_ms += delta;
        }
    }
    g_stats.last_accepted_ms = now;
    g_stats.have_accepted = true;
}

/* video feeder thread: the still-encoded NAL units go to the TV's hardware decoder */
static void video_feed_cb(int tag, uint8_t *data, size_t len, uint32_t pushed_ms, void *user) {
    (void)tag;
    (void)user;
    int mode = SDL_AtomicGet(&g_pace);
    unsigned queue_wait = mode & PACE_STATS ? SDL_GetTicks() - pushed_ms : 0;
    uint32_t before_wait = 0;
    bool slept = false;
    if (mode & (PACE_AUTO | PACE_LIMIT)) {
        double due = pacer_schedule_ex(&g_vpace, pushed_ms, g_frame_ms, mode & PACE_LIMIT, (mode & PACE_IMPROVED) != 0,
                                       (mode & PACE_AUTO) != 0, (mode & PACE_SCHEDULE) != 0);
        SDL_AtomicSet(&g_av_delay_ms, (int)g_vpace.delay_ms);
        before_wait = SDL_GetTicks();
        int32_t wait = (int32_t)(due - (double)before_wait);
        if (wait > 0) {
            slept = true;
            SDL_Delay((Uint32)wait);
        }
    } else if (g_vpace.next_ms > 0) {
        pacer_reset(&g_vpace);
        SDL_AtomicSet(&g_av_delay_ms, 0);
    }
    uint32_t t0 = SDL_GetTicks();
    bool accepted = ndl_push_video(data, len, 0);
    uint32_t submitted = SDL_GetTicks();
    unsigned took = submitted - t0;
    /* Publish the submission before the status query can block across a window boundary. */
    if (g_lock) SDL_LockMutex(g_lock);
    video_submission_locked(accepted, submitted);
    /* Reuse the clocks bracketing SDL_Delay. Count actual wake-up time,
     * including oversleep, without charging queue residence or the NDL call. */
    if (g_stats.benchmark && slept) g_stats.wait_ms += t0 - before_wait;
    if (took > g_stats.push_max_ms) g_stats.push_max_ms = took;
    if (queue_wait > g_stats.video_wait_max_ms) g_stats.video_wait_max_ms = queue_wait;
    g_stats.pace_restarts = g_vpace.restarts;
    if (g_lock) SDL_UnlockMutex(g_lock);
    uint32_t query_start = mode & PACE_STATS ? SDL_GetTicks() : 0;
    int queued = ndl_video_buffered();
    unsigned query_ms = mode & PACE_STATS ? SDL_GetTicks() - query_start : 0;
    lab_video(accepted, queued, submitted);
    if (g_lock) SDL_LockMutex(g_lock);
    if (queued > g_stats.vbuf_max) g_stats.vbuf_max = queued;
    if (query_ms > g_stats.video_query_max_ms) g_stats.video_query_max_ms = query_ms;
    if (g_lock) SDL_UnlockMutex(g_lock);
}

/* Time the same queries used for pacing and queue depth. Never query NDL just for diagnostics. */
static int audio_buffered_ms(int mode, unsigned *peak_ms) {
    uint32_t start = mode & PACE_STATS ? SDL_GetTicks() : 0;
    int ms = ndl_audio_buffered_ms();
    if (mode & PACE_STATS) {
        unsigned elapsed = SDL_GetTicks() - start;
        if (elapsed > *peak_ms) *peak_ms = elapsed;
    }
    return ms;
}

/* audio feeder thread, smoothing on: keep the packets the video delay asks for queued (NDL
 * itself holds NDL_AUDIO_HELD_MS and blocks the feeder when full, which paces it). After NDL ran
 * dry, wait for the queue to refill first; drop a packet when far more than that piled up.
 * false = skip this packet */
#define NDL_AUDIO_HELD_MS   80
#define AUDIO_PACKET_MS     10
#define AUDIO_REFILL_MAX_MS 400
static bool audio_pace(int mode, unsigned *peak_ms) {
    int delay = SDL_AtomicGet(&g_av_delay_ms) - NDL_AUDIO_HELD_MS;
    unsigned want = delay > 0 ? (unsigned)(delay / AUDIO_PACKET_MS) : 0;
    if (!(mode & (PACE_AUTO | PACE_LIMIT)) || !want) {
        g_audio_refill = true;
        return true;
    }
    int held = audio_buffered_ms(mode, peak_ms);
    if (held >= 0 && held < AUDIO_PACKET_MS) g_audio_refill = true; /* NDL ran dry: a stall emptied the queue */
    if (g_audio_refill) {
        for (int waited = 0; feeder_depth(g_audio_feed) < want && waited < AUDIO_REFILL_MAX_MS; waited += 2)
            SDL_Delay(2);
        g_audio_refill = false;
        return true;
    }
    return feeder_depth(g_audio_feed) <= want + 6; /* 60 ms over: catch up by one packet */
}

/* audio feeder thread: Opus -> PCM (opus_frame_cb), in packet order */
static void audio_feed_cb(int tag, uint8_t *data, size_t len, uint32_t pushed_ms, void *user) {
    (void)pushed_ms;
    (void)user;
    if (tag == AUDIO_HEADER && len == sizeof(ChiakiAudioHeader)) {
        ChiakiAudioHeader h;
        memcpy(&h, data, sizeof(h));
        g_opus_sink.header_cb(&h, g_opus_sink.user);
    } else if (tag == AUDIO_FRAME) {
        int mode = SDL_AtomicGet(&g_pace);
        unsigned peak_ms = 0;
        bool play = audio_pace(mode, &peak_ms);
        int ms = -1;
        if (play) {
            g_opus_sink.frame_cb(data, len, g_opus_sink.user);
            ms = audio_buffered_ms(mode, &peak_ms);
        }
        if (g_lock) SDL_LockMutex(g_lock);
        if (!play) ++g_stats.audio_skips; /* deliberately skipped to catch up */
        if (ms > g_stats.abuf_max_ms) g_stats.abuf_max_ms = ms;
        if (peak_ms > g_stats.audio_query_max_ms) g_stats.audio_query_max_ms = peak_ms;
        if (g_lock) SDL_UnlockMutex(g_lock);
    }
}

static void opus_settings_cb(uint32_t channels, uint32_t rate, void *user) {
    (void)user;
    g_audio_channels = channels ? channels : 2;
    log_msg("audio: %u channel(s) @ %u Hz", channels, rate);
}

static void opus_frame_cb(int16_t *buf, size_t samples_count, void *user) {
    (void)user;
    bool accepted = ndl_push_audio((const uint8_t *)buf, samples_count * g_audio_channels * sizeof(int16_t), 0);
    if (g_lock) SDL_LockMutex(g_lock);
    ++g_stats.audio_attempts;
    if (!accepted) ++g_stats.audio_rejects;
    if (g_lock) SDL_UnlockMutex(g_lock);
}

/* the feeders, the decoder and NDL for one session; the libchiaki callbacks below fall back to
 * running the work inline if a feeder could not be started */
static bool media_begin(const stream_settings_t *stream) {
#ifdef HOTARU_HAVE_NDL
    if (!ndl_open(stream)) return false; /* no feeders or decoder acquired yet */
#endif
    chiaki_opus_decoder_init(&g_opus, &g_log);
    chiaki_opus_decoder_set_cb(&g_opus, opus_settings_cb, opus_frame_cb, NULL);
    chiaki_opus_decoder_get_sink(&g_opus, &g_opus_sink);
    pacer_reset(&g_vpace);
    g_frame_ms = 1000.0 / (stream->fps > 0 ? stream->fps : 60);
    SDL_AtomicSet(&g_av_delay_ms, 0);
    g_audio_refill = true;
    g_video_feed = feeder_start("chiaki-video", VIDEO_SLOTS, video_feed_cb, NULL);
    g_audio_feed = feeder_start("chiaki-audio", AUDIO_SLOTS, audio_feed_cb, NULL);
    if (!g_video_feed || !g_audio_feed) log_msg("media: feeder thread failed, decoding on the receive thread");
    if (g_lock) SDL_LockMutex(g_lock);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.benchmark = g_bench.active;
    g_stats.accepted_submit_gap_max = -1;
    g_stats.vbuf_max = g_stats.abuf_max_ms = -1;
    if (g_lock) SDL_UnlockMutex(g_lock);
    return true;
}

/* only once libchiaki's threads are joined: nothing may push any more */
static void media_end(void) {
    feeder_stop(g_video_feed);
    feeder_stop(g_audio_feed);
    g_video_feed = g_audio_feed = NULL;
    ndl_close();
    chiaki_opus_decoder_fini(&g_opus);
    if (g_lock) SDL_LockMutex(g_lock);
    g_stats.connected = false;
    if (g_lock) SDL_UnlockMutex(g_lock);
}

/* libchiaki sizes the stream socket's receive buffer to its 100 KB takion window: a large frame
 * arriving while the receive thread is busy overflows it and the kernel drops the packets */
static void stream_socket_tune(void) {
    chiaki_socket_t s = g_session.stream_connection.takion.sock;
    int before = 0, after = 0, want = STREAM_RCVBUF;
    socklen_t len = sizeof(before);
    getsockopt(s, SOL_SOCKET, SO_RCVBUF, &before, &len);
    if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) != 0) {
        log_msg("stream: socket receive buffer resize failed (%d bytes before)", before);
        return;
    }
    len = sizeof(after);
    getsockopt(s, SOL_SOCKET, SO_RCVBUF, &after, &len);
    log_msg("stream: socket receive buffer %d -> %d bytes", before, after);
}

/* ---------- libchiaki callbacks (their threads: queue only) ---------- */

static bool video_sample_cb(uint8_t *buf, size_t buf_size, int32_t frames_lost, bool frame_recovered, void *user) {
    (void)user;
    uint32_t now = SDL_GetTicks();
    if (g_lock) SDL_LockMutex(g_lock);
    if (g_stats.last_frame_ms && now - g_stats.last_frame_ms > g_stats.gap_max_ms)
        g_stats.gap_max_ms = now - g_stats.last_frame_ms;
    g_stats.last_frame_ms = now;
    startup_receive(&g_stats.startup, now, buf_size);
    g_stats.frames++;
    g_stats.bytes += buf_size;
    /* An arrival can precede the window boundary while waiting for the lock.
     * Count it at the start of the same window as its bytes, including early warm-up. */
    if (g_stats.benchmark && (!g_stats.window_started || (int32_t)(now - g_stats.since_ms) < STATS_MS / 2))
        g_stats.first_bytes += buf_size;
    g_stats.total_frames++;
    g_stats.total_bytes += buf_size;
    if (frames_lost > 0) g_stats.frames_lost += (unsigned)frames_lost;
    if (frame_recovered) g_stats.recovered++;
    if (g_lock) SDL_UnlockMutex(g_lock);
    if (!g_video_feed) {
        bool accepted = ndl_push_video(buf, buf_size, 0);
        uint32_t submitted = SDL_GetTicks();
        lab_video(accepted, -1, submitted);
        if (g_lock) SDL_LockMutex(g_lock);
        video_submission_locked(accepted, submitted);
        if (g_lock) SDL_UnlockMutex(g_lock);
        return accepted;
    }
    /* a full queue refuses the frame; returning false keeps libchiaki from using it as a reference */
    return feeder_push(g_video_feed, 0, buf, buf_size);
}

static void audio_header_cb(ChiakiAudioHeader *header, void *user) {
    (void)user;
    if (g_audio_feed) feeder_push(g_audio_feed, AUDIO_HEADER, header, sizeof(*header));
    else g_opus_sink.header_cb(header, g_opus_sink.user);
}

/* Both engines count only refused audio packets here. Headers carry no playout time. */
static bool enqueue_audio_frame(const uint8_t *data, size_t size) {
    if (feeder_push(g_audio_feed, AUDIO_FRAME, data, size)) return true;
    if (g_lock) SDL_LockMutex(g_lock);
    ++g_stats.audio_drops;
    if (g_lock) SDL_UnlockMutex(g_lock);
    return false;
}

static void audio_frame_cb(uint8_t *buf, size_t buf_size, void *user) {
    (void)user;
    if (g_audio_feed) enqueue_audio_frame(buf, buf_size);
    else g_opus_sink.frame_cb(buf, buf_size, g_opus_sink.user);
}

static void session_event_cb(ChiakiEvent *event, void *user) {
    (void)user;
    session_event_t ev = { 0 };
    switch (event->type) {
        case CHIAKI_EVENT_CONNECTED: {
            log_msg("HL connection connected=1");
            stream_socket_tune(); /* the session thread, before the video starts */
            session_socket_t id = session_socket_id(g_session.stream_connection.takion.sock);
            if (g_lock) SDL_LockMutex(g_lock);
            g_stats.socket_id = id;
            startup_begin(&g_stats.startup, SDL_GetTicks());
            g_stats.connected = true;
            if (g_lock) SDL_UnlockMutex(g_lock);
            ev.type = SESSION_EV_CONNECTED;
            ev.progress = 100;
            break;
        }
        case CHIAKI_EVENT_VIDEO_IDR_RETRY_SENT:
            lab_idr_sent(SDL_GetTicks());
            if (g_lock) SDL_LockMutex(g_lock);
            g_stats.idr_requests++;
            if (g_lock) SDL_UnlockMutex(g_lock);
            log_msg("HL recovery retry=1 sent=1");
            return;
        case CHIAKI_EVENT_VIDEO_FEC_FAILURE:
            if (event->video_fec_failure.idr_request_sent) lab_idr_sent(SDL_GetTicks());
            if (g_lock) SDL_LockMutex(g_lock);
            g_stats.fec_failures++;
            if (event->video_fec_failure.idr_request_sent) g_stats.idr_requests++;
            if (g_lock) SDL_UnlockMutex(g_lock);
            return;
        case CHIAKI_EVENT_LOGIN_PIN_REQUEST: ev.type = SESSION_EV_LOGIN_PIN; break;
        case CHIAKI_EVENT_RUMBLE:
            ev.type = SESSION_EV_RUMBLE;
            ev.rumble_left = event->rumble.left;
            ev.rumble_right = event->rumble.right;
            break;
        case CHIAKI_EVENT_TRIGGER_EFFECTS:
            ev.type = SESSION_EV_TRIGGERS;
            ev.trigger_left[0] = event->trigger_effects.type_left;
            memcpy(ev.trigger_left + 1, event->trigger_effects.left, 10);
            ev.trigger_right[0] = event->trigger_effects.type_right;
            memcpy(ev.trigger_right + 1, event->trigger_effects.right, 10);
            break;
        case CHIAKI_EVENT_TRIGGER_INTENSITY: {
            /* libchiaki's values: Off 0, Strong 1, Medium 2, Weak 3; sent when the console's setting is
             * not Strong at the start, and when it changes */
            static const int power[] = { TRIG_POWER_OFF, TRIG_POWER_STRONG, TRIG_POWER_MEDIUM, TRIG_POWER_WEAK };
            static const char *const name[] = { "Off", "Strong", "Medium", "Weak" };
            unsigned v = (unsigned)event->intensity;
            if (v > 3) return;
            log_msg("session: the console's trigger effect intensity is %s", name[v]);
            ev.type = SESSION_EV_TRIGGER_POWER;
            ev.trigger_power = power[v];
            break;
        }
        case CHIAKI_EVENT_QUIT: {
            if (g_lock) SDL_LockMutex(g_lock);
            g_stats.connected = false;
            if (g_lock) SDL_UnlockMutex(g_lock);
            log_msg("HL connection connected=0 reason=%d", (int)event->quit.reason);
            ev.type = SESSION_EV_QUIT;
            ev.busy = event->quit.reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE;
            const char *reason =
                event->quit.reason_str ? event->quit.reason_str : chiaki_quit_reason_string(event->quit.reason);
            /* A refused local session falls in the same reason as a console that never answered: an
             * unmapped application reason (0x80108bff is the console saying no) ends up as UNKNOWN,
             * like a connect that timed out. Both keep the PSN fallback (a quiet console may be
             * elsewhere), and the message names both because the app cannot tell them apart; the
             * reason code itself is in libchiaki's own log lines. */
            bool local = !g_session.holepunch_session;
            if (local && event->quit.reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_UNKNOWN)
                reason = "The console refused or did not answer: if it is on, pair it again with its PIN";
            snprintf(ev.reason, sizeof(ev.reason), "%s", reason);
            ev.unreachable = local && (event->quit.reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED ||
                                       event->quit.reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_UNKNOWN);
            break;
        }
        default: return; /* keyboard/dualsense/etc. events are not used by the UI yet */
    }
    sess_push(&ev);
}

static void regist_cb(ChiakiRegistEvent *event, void *user) {
    (void)user;
    session_reg_event_t ev = { .op = g_regist_gen, .from_regist = true };
    switch (event->type) {
        case CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS: {
            const ChiakiRegisteredHost *rh = event->registered_host;
            ev.type = REG_EV_SUCCESS;
            snprintf(ev.host.nickname, sizeof(ev.host.nickname), "%s", rh->server_nickname);
            if (!ev.host.nickname[0]) snprintf(ev.host.nickname, sizeof(ev.host.nickname), "%s", g_regist_addr);
            snprintf(ev.host.addr, sizeof(ev.host.addr), "%s", g_regist_addr);
            ev.host.is_ps5 = chiaki_target_is_ps5(rh->target);
            memcpy(ev.host.server_mac, rh->server_mac, sizeof(ev.host.server_mac));
            memcpy(ev.host.rp_regist_key, rh->rp_regist_key, sizeof(ev.host.rp_regist_key));
            memcpy(ev.host.rp_key, rh->rp_key, sizeof(ev.host.rp_key));
            break;
        }
        case CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED: ev.type = REG_EV_CANCELED; break;
        default:
            ev.type = REG_EV_FAILED;
            snprintf(ev.reason, sizeof(ev.reason), "The console did not accept the registration");
            break;
    }
    reg_push(&ev);
}

/* ---------- session ---------- */

bool session_available(void) { return true; }

bool session_media_h264_only(void) { return ndl_h264_only(); }

/* The TV's media library is only known at runtime (the app no longer links it): a webOS 5 set
 * answers with the v2 API and a webOS 4 one with the v1 API, which media/ndl.c picks apart by
 * symbol. Only a set that answers to neither is refused: the v2 calls this app makes do not exist
 * there, and the v1 ones do not either. A build without NDL at all (the simulator with real
 * libchiaki, or a TV build whose headers were missing) has no answer to give and streams without a
 * picture, as it did before. */
const char *session_media_reason(void) {
#ifdef HOTARU_HAVE_NDL
    if (ndl_available()) return "";
    static bool logged;
    if (!logged) {
        logged = true;
        log_msg("media: no NDL at all (%s): neither the v2 nor the v1 API", ndl_unavailable_detail());
    }
    return SESSION_MEDIA_WHY;
#else
    return "";
#endif
}

static ChiakiTarget target_of(bool ps5) { return ps5 ? CHIAKI_TARGET_PS5_1 : CHIAKI_TARGET_PS4_10; }

/* the video profile both the LAN and the PSN path build */
static void fill_video_profile(ChiakiConnectInfo *info, const config_host_t *host, const stream_settings_t *stream) {
    ChiakiVideoResolutionPreset res =
        stream->width <= 1280 ? CHIAKI_VIDEO_RESOLUTION_PRESET_720p : CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
    chiaki_connect_video_profile_preset(&info->video_profile, res,
                                        stream->fps >= 60 ? CHIAKI_VIDEO_FPS_PRESET_60 : CHIAKI_VIDEO_FPS_PRESET_30);
    info->video_profile.bitrate = (unsigned int)stream->bitrate_kbps;
    /* a PS4 does not stream H.265 (chiaki-ng always decodes PS4 as H.264); only a PS5 takes the setting.
     * HDR is negotiated when the HDR switch is on or the codec is H.265 HDR (both mean HDR10 on a PS5). */
    ChiakiCodec codec;
    if (!host->is_ps5 || ndl_h264_only()) codec = CHIAKI_CODEC_H264; /* a v1 media TV has no H.265 */
    else if (stream->hdr || stream->codec == CODEC_H265_HDR) codec = CHIAKI_CODEC_H265_HDR;
    else codec = (ChiakiCodec)stream->codec;
    if (ndl_h264_only() && (stream->hdr || stream->codec != CODEC_H264)) {
        static bool told;
        if (!told) {
            told = true;
            log_event(LOG_WARN, "NDL", "this TV's media API has no H.265 or HDR: the session uses H.264 SDR");
        }
    }
    info->video_profile.codec = codec;
    char requested[80];
    snprintf(requested, sizeof(requested), "HL profile kbps=%u codec=%d", (unsigned)info->video_profile.bitrate,
             (int)codec);
    lab_record(requested, SDL_GetTicks());
    log_msg("HL profile kbps=%u width=%d height=%d fps=%d codec=%d", (unsigned)info->video_profile.bitrate,
            stream->width, stream->height, stream->fps, (int)codec);
}

/* A synchronous start failure normally triggers a route fallback. Enqueue the
 * terminal local error instead, as on the asynchronous PSN path. */
static const session_event_t g_media_refused = { .type = SESSION_EV_QUIT,
                                                 .media_refused = true,
                                                 .reason = SESSION_MEDIA_REFUSED_WHY };

typedef enum { BEGIN_OK, BEGIN_FAILED, BEGIN_MEDIA_REFUSED } begin_t;

/* Both failures leave libchiaki finalised. media_end requires a successful media_begin. */
static begin_t session_begin(const stream_settings_t *stream, bool require_feeders) {
    if (!media_begin(stream)) {
        chiaki_session_fini(&g_session);
        return BEGIN_MEDIA_REFUSED;
    }
    /* Inline fallback bypasses the pacer. Never score such a run against Core. */
    if (require_feeders && (!g_video_feed || !g_audio_feed)) {
        chiaki_session_fini(&g_session);
        media_end();
        return BEGIN_FAILED;
    }
    ChiakiAudioSink sink = { .user = NULL, .header_cb = audio_header_cb, .frame_cb = audio_frame_cb };
    chiaki_session_set_audio_sink(&g_session, &sink);
    chiaki_session_set_event_cb(&g_session, session_event_cb, NULL);
    chiaki_session_set_video_sample_cb(&g_session, video_sample_cb, NULL);
    g_haptic_logged = false;
    haptics_clear();
    if (g_session.connect_info.enable_dualsense) {
        ChiakiAudioSink haptics = { .user = NULL, .header_cb = NULL, .frame_cb = haptics_frame_cb };
        chiaki_session_set_haptics_sink(&g_session, &haptics);
    }
    ChiakiErrorCode err = chiaki_session_start(&g_session);
    if (err != CHIAKI_ERR_SUCCESS) {
        log_event(LOG_ERR, "NET", "chiaki_session_start failed: %s", chiaki_error_string(err));
        chiaki_session_fini(&g_session);
        media_end();
        return BEGIN_FAILED;
    }
    return BEGIN_OK;
}

static bool session_start_lan(const config_host_t *host, const stream_settings_t *stream) {
    memset(&g_session, 0, sizeof(g_session));

    ChiakiConnectInfo info = { 0 };
    info.ps5 = host->is_ps5;
    info.host = host->addr;
    memcpy(info.regist_key, host->rp_regist_key, sizeof(info.regist_key)); /* 16, \0-padded */
    memcpy(info.morning, host->rp_key, sizeof(info.morning));              /* the console's rp_key, as chiaki-ng does */
    int account = config_psn_find(host->psn_account_id);                   /* the account the pairing was made with */
    if (account >= 0) memcpy(info.psn_account_id, config_psn_at(account)->account_id, CHIAKI_PSN_ACCOUNT_ID_SIZE);
    info.video_profile_auto_downgrade = true;
    info.enable_idr_on_fec_failure = true;
    info.enable_dualsense = info.ps5; /* a PS5 sends a DualSense's rumble as haptics (haptics_frame_cb) */
    fill_video_profile(&info, host, stream);
    /* Wi-Fi only: let congestion control trim the bitrate rather than never seeing loss (chiaki-ng default) */
    info.packet_loss_max = 0.05;

    ChiakiErrorCode err = chiaki_session_init(&g_session, &info, &g_log);
    if (err != CHIAKI_ERR_SUCCESS) {
        log_event(LOG_ERR, "NET", "chiaki_session_init failed: %s", chiaki_error_string(err));
        return false;
    }
    begin_t begun = session_begin(stream, g_bench.active);
    if (begun == BEGIN_MEDIA_REFUSED) {
        sess_push(&g_media_refused);
        return true;
    }
    if (begun != BEGIN_OK) return false;

    g_host = *host;
    g_host.nickname[sizeof(g_host.nickname) - 1] = '\0';
    g_host.addr[sizeof(g_host.addr) - 1] = '\0';
    g_session_active = true;
    log_msg("session: started with %s (%s)", g_host.nickname, g_host.addr);
    return true;
}

/* ---------- PSN connect (holepunch) ---------- */

static void conn_progress(int p) {
    session_event_t ev = { .type = SESSION_EV_PROGRESS, .progress = p };
    sess_push(&ev);
}

static void conn_failf(const char *fmt, ...) {
    session_event_t ev = { .type = SESSION_EV_QUIT };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.reason, sizeof(ev.reason), fmt, ap);
    va_end(ap);
    sess_push(&ev);
}

static bool psn_cancelled(void) {
    bool c = false;
    if (g_lock) SDL_LockMutex(g_lock);
    c = g_psn_cancel;
    if (g_lock) SDL_UnlockMutex(g_lock);
    return c;
}

typedef struct {
    config_host_t host;
    stream_settings_t stream;
    uint8_t psn_id[CHIAKI_PSN_ACCOUNT_ID_SIZE];
    char token[256];
    char nickname[64];
} psn_conn_job;

/* The holepunch handshake is the blocking part (UPnP, PSN session create/start, STUN), so it
 * runs here on its own thread; libchiaki then runs the PSN regist and the data holepunch on
 * its session thread as usual. Mirror of chiaki-ng StreamSession::Initiate/ConnectPsnConnection. */
static int psn_conn_thread(void *data) {
    psn_conn_job *job = data;
    ChiakiHolepunchSession hp = NULL;
    ChiakiErrorCode err;
    bool announced = false, media_refused = false;

    conn_progress(5);
    hp = chiaki_holepunch_session_init(job->token, &g_log);
    if (!hp) {
        conn_failf("Could not create the PSN session");
        goto done;
    }
    chiaki_holepunch_session_force_port_guessing(hp, true);
    if (psn_cancelled()) goto cleanup;
    if (chiaki_holepunch_upnp_discover(hp) != CHIAKI_ERR_SUCCESS) log_msg("psn: UPnP discovery failed, continuing");
    if (psn_cancelled()) goto cleanup;

    conn_progress(20);
    err = chiaki_holepunch_session_create(hp);
    if (err != CHIAKI_ERR_SUCCESS) {
        conn_failf("PSN could not create the session (%s)", chiaki_error_string(err));
        goto cleanup;
    }
    err = holepunch_session_create_offer(hp);
    if (err != CHIAKI_ERR_SUCCESS) {
        conn_failf("PSN could not create the connection offer");
        goto cleanup;
    }
    const ChiakiHolepunchConsoleType type =
        job->host.is_ps5 ? CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5 : CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4;
    err = chiaki_holepunch_session_start(hp, job->host.psn_uid, type);
    if (err != CHIAKI_ERR_SUCCESS) {
        conn_failf("PSN could not start the session for this console (%s)", chiaki_error_string(err));
        goto cleanup;
    }
    conn_progress(40);
    err = chiaki_holepunch_session_punch_hole(hp, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL);
    if (err != CHIAKI_ERR_SUCCESS) {
        conn_failf("Could not reach the console over PSN (%s)", chiaki_error_string(err));
        goto cleanup;
    }
    if (psn_cancelled()) goto cleanup;
    conn_progress(60);

    ChiakiConnectInfo info = { 0 };
    info.ps5 = job->host.is_ps5;
    info.holepunch_session = hp;
    info.video_profile_auto_downgrade = true;
    info.enable_idr_on_fec_failure = true;
    info.enable_dualsense = info.ps5; /* a PS5 sends a DualSense's rumble as haptics (haptics_frame_cb) */
    fill_video_profile(&info, &job->host, &job->stream);
    info.packet_loss_max = 0.05;
    memcpy(info.psn_account_id, job->psn_id, sizeof(info.psn_account_id));

    memset(&g_session, 0, sizeof(g_session));
    err = chiaki_session_init(&g_session, &info, &g_log);
    hp = NULL; /* the session owns it now; chiaki_session_fini() frees it (init's error path too) */
    if (err != CHIAKI_ERR_SUCCESS) {
        conn_failf("Could not initialise the session (%s)", chiaki_error_string(err));
        goto done;
    }
    begin_t begun = session_begin(&job->stream, false);
    if (begun == BEGIN_MEDIA_REFUSED) {
        media_refused = true;
        goto done;
    }
    if (begun != BEGIN_OK) {
        conn_failf("The console did not start the session");
        goto done;
    }

    g_host = job->host;
    g_host.nickname[sizeof(g_host.nickname) - 1] = '\0';
    g_host.addr[sizeof(g_host.addr) - 1] = '\0';
    if (g_lock) SDL_LockMutex(g_lock);
    bool cancelled = g_psn_cancel;
    g_session_active = !cancelled;
    g_psn_connect_active = cancelled; /* keep other starts out until teardown is complete */
    if (g_lock) SDL_UnlockMutex(g_lock);
    announced = true;
    if (cancelled) {
        chiaki_session_stop(&g_session);
        chiaki_session_join(&g_session);
        chiaki_session_fini(&g_session);
        media_end();
        haptics_clear();
        if (g_lock) SDL_LockMutex(g_lock);
        g_session_active = false;
        g_psn_connect_active = false;
        if (g_lock) SDL_UnlockMutex(g_lock);
        log_msg("session: PSN connect cancelled");
    } else {
        log_msg("session: PSN session started with %s", g_host.nickname);
    }
    goto done;

cleanup:
    if (hp) chiaki_holepunch_session_fini(hp);
done:
    if (!announced) {
        if (g_lock) SDL_LockMutex(g_lock);
        /* Drop a cancelled attempt's event and release the busy flag atomically. */
        if (media_refused) sess_push_locked(&g_media_refused);
        g_psn_connect_active = false;
        if (g_lock) SDL_UnlockMutex(g_lock);
    }
    free(job);
    return 0;
}

static bool session_start_psn(const config_host_t *host, const stream_settings_t *stream) {
    int ai = config_psn_find(host->psn_account_id);
    if (ai < 0) {
        log_event(LOG_ERR, "NET", "This console is paired with a PSN account that is not signed in");
        return false;
    }
    psn_ensure_token(ai); /* refresh an expired access token before the holepunch handshake */
    const config_psn_t *psn = config_psn_at(ai);
    if (!psn->access_token[0]) {
        log_event(LOG_ERR, "NET", "Sign in to PSN again to connect to %s", host->nickname);
        return false;
    }
    psn_conn_job *job = malloc(sizeof(*job));
    if (!job) return false;
    memset(job, 0, sizeof(*job));
    job->host = *host;
    job->stream = *stream;
    memcpy(job->psn_id, psn->account_id, sizeof(job->psn_id));
    snprintf(job->token, sizeof(job->token), "%s", psn->access_token);
    snprintf(job->nickname, sizeof(job->nickname), "%s", host->nickname);

    g_psn_cancel = false;
    g_psn_connect_active = true;
    SDL_Thread *t = SDL_CreateThread(psn_conn_thread, "psn-connect", job);
    if (!t) {
        g_psn_connect_active = false;
        free(job);
        return false;
    }
    SDL_DetachThread(t);
    log_msg("session: PSN connect started for %s", host->nickname);
    return true;
}

#ifdef HOTARU_HAVE_CORE
static void core_event(const session_event_t *event) {
    SDL_LockMutex(g_lock);
    if (event->type == SESSION_EV_CONNECTED) {
        if (!g_stats.connected) log_msg("HL connection connected=1 core=1");
        if (g_stats.connected) {
            SDL_UnlockMutex(g_lock);
            return;
        }
        startup_begin(&g_stats.startup, SDL_GetTicks());
        g_stats.connected = true;
    }
    if (event->type == SESSION_EV_QUIT) g_stats.connected = false;
    sess_push_locked(event);
    SDL_UnlockMutex(g_lock);
}

static atomic_bool audio_ready;

static void stream_progress(int progress, void *token) {
    (void)token;
    session_event_t ev = { .type = SESSION_EV_PROGRESS, .progress = progress };
    core_event(&ev);
}

static void stream_event(Result result, int detail, void *token) {
    (void)token;
    session_event_t ev = { 0 };
    if (result == LIVE) {
        ev.type = SESSION_EV_CONNECTED;
        ev.progress = 100;
    } else if (result == LOGIN_PIN || result == BAD_LOGIN_PIN) {
        ev.type = SESSION_EV_LOGIN_PIN;
    } else {
        ev.type = SESSION_EV_QUIT;
        ev.busy = result == RP_IN_USE;
        ev.unreachable = result == RP_TIMEOUT || result == RP_REFUSED;
        const char *why = "The session ended";
        switch (result) {
            case RP_IN_USE: why = "Remote Play is in use"; break;
            case RP_VERSION: why = "The console needs a different Remote Play version"; break;
            case RP_TIMEOUT: why = "The console did not answer"; break;
            case RP_REFUSED: why = "The console refused the connection"; break;
            case REQUEST_FAILED: why = "Could not start Remote Play"; break;
            case VIDEO_FAIL: why = "The media stream failed"; break;
            default: break;
        }
        snprintf(ev.reason, sizeof(ev.reason), "%s", why);
        log_msg("HL connection core=1 result=%d detail=%d", (int)result, detail);
    }
    core_event(&ev);
}

static bool stream_video(const uint8_t *data, size_t size, int32_t lost, bool repaired, uint16_t frame, void *token) {
    (void)frame;
    (void)token;
    return video_sample_cb((uint8_t *)data, size, lost, repaired, NULL);
}

static void stream_format(CoreAudioFormat format, void *token) {
    (void)token;
    audio_ready = false;
    if (format.raw_pcm || format.channels != 2 || format.rate != 48000 || !format.frames || format.frames > 5760)
        return;
    ChiakiAudioHeader h = { 0 };
    chiaki_audio_header_set(&h, 2, 16, 48000, format.frames);
    audio_ready = feeder_push(g_audio_feed, AUDIO_HEADER, (const uint8_t *)&h, sizeof(h));
}

static bool stream_audio(const uint8_t *data, size_t size, void *token) {
    (void)token;
    return audio_ready && enqueue_audio_frame(data, size);
}

static void stream_haptics(const uint8_t *data, size_t size, void *token) {
    (void)token;
    haptics_frame_cb((uint8_t *)data, size, NULL);
}

static void stream_rumble(uint8_t left, uint8_t right, void *token) {
    (void)token;
    session_event_t ev = { .type = SESSION_EV_RUMBLE, .rumble_left = left, .rumble_right = right };
    core_event(&ev);
}

static void stream_triggers(const TriggerEffects *effects, void *token) {
    (void)token;
    session_event_t ev = { .type = SESSION_EV_TRIGGERS };
    memcpy(ev.trigger_left, effects->left, sizeof(ev.trigger_left));
    memcpy(ev.trigger_right, effects->right, sizeof(ev.trigger_right));
    core_event(&ev);
}

static void stream_power(unsigned level, void *token) {
    (void)token;
    static const int power[] = { TRIG_POWER_OFF, TRIG_POWER_STRONG, TRIG_POWER_MEDIUM, TRIG_POWER_WEAK };
    if (level >= sizeof(power) / sizeof(*power)) return;
    session_event_t ev = { .type = SESSION_EV_TRIGGER_POWER, .trigger_power = power[level] };
    core_event(&ev);
}

static Pair pairing(const config_host_t *h) {
    Pair p = { 0 };
    snprintf(p.ip, sizeof(p.ip), "%s", h->addr);
    memcpy(p.mac, h->server_mac, sizeof(p.mac));
    memcpy(p.account, h->psn_account_id, sizeof(p.account));
    memcpy(p.registration, h->rp_regist_key, sizeof(p.registration));
    memcpy(p.key, h->rp_key, sizeof(p.key));
    return p;
}

/* Core #54 gets a volatile copy of a local pairing. Never use its persistent PSN stores. */
static bool start_core(const config_host_t *host, const stream_settings_t *stream) {
    if (!g_lock || !session_core_eligible(host)) {
        log_event(LOG_ERR, "NET",
                  "Core needs a local PIN pairing and a numeric LAN address. Lab X still supports PSN.");
        return false;
    }
    g_core = session_core_local();
    if (!g_core) {
        log_event(LOG_ERR, "NET", "Core #54 could not load. Select Lab X in Settings > Lab.");
        return false;
    }
    static const CoreCallbacks sink = { .event = stream_event,
                                        .progress = stream_progress,
                                        .video = stream_video,
                                        .format = stream_format,
                                        .audio = stream_audio,
                                        .haptics = stream_haptics,
                                        .rumble = stream_rumble,
                                        .triggers = stream_triggers,
                                        .trigger_power = stream_power };
    Pair local = pairing(host);
    g_core->set_ps4(!host->is_ps5);
    audio_ready = false;
    stream_settings_t effective = *stream;
    if (!host->is_ps5 || ndl_h264_only()) effective.codec = CODEC_H264;
    else if (stream->hdr) effective.codec = CODEC_H265_HDR;
    effective.hdr = effective.codec == CODEC_H265_HDR;
    g_haptic_logged = false;
    haptics_clear();
    char msg[148];
    snprintf(msg, sizeof(msg), "HL profile kbps=%d width=%d height=%d fps=%d codec=%d", effective.bitrate_kbps,
             effective.width, effective.height, effective.fps, (int)effective.codec);
    lab_record(msg, SDL_GetTicks());
    log_msg("HL profile kbps=%d width=%d height=%d fps=%d codec=%d", effective.bitrate_kbps, effective.width,
            effective.height, effective.fps, (int)effective.codec);
    if (!media_begin(&effective)) {
        sess_push(&g_media_refused);
        return true; /* no Core session started, nothing to stop */
    }
    Result result = IO_ERROR;
    if (g_video_feed && g_audio_feed)
        result = g_core->start(&local, effective.height, effective.fps, effective.bitrate_kbps, effective.codec, &sink,
                               NULL);
    if (result != WAIT) {
        media_end();
        SDL_LockMutex(g_lock);
        g_sess_head = g_sess_tail;
        SDL_UnlockMutex(g_lock);
        log_msg("HL connection core=1 start_error=%d", (int)result);
        log_event(LOG_ERR, "NET", "Core #54 could not start. Check the local pairing or select Lab X.");
        return false;
    }
    g_host = *host;
    g_using_core = true;
    g_session_active = true;
    log_msg("session: started with Core LAN");
    return true;
}
#endif

bool session_bench_available(void) {
#if defined(HOTARU_HAVE_CORE) && defined(HOTARU_HAVE_NDL)
    return ndl_available() && !ndl_h264_only() && session_core_local() != NULL;
#else
    return false;
#endif
}

/* Lab X reads these process variables while it sets up the connection.
 * Save their exact state before applying any override, including unset variables. */
static bool bench_begin(const stream_settings_t *stream, const lab_settings_t *lab) {
    if (!lab->core) {
        for (int i = 0; i < LAB_VAR_COUNT; ++i) {
            const char *value = getenv(g_lab_vars[i]);
            if (value && !(g_bench.saved_env[i] = strdup(value))) {
                for (int j = 0; j < i; ++j) free(g_bench.saved_env[j]);
                memset(&g_bench, 0, sizeof(g_bench));
                return false;
            }
        }
    }
    g_bench.active = true;
    g_bench.stream = *stream;
    g_bench.lab = *lab;
    g_bench.lab.route = LAB_LAN_ONLY;
    return true;
}

/* Only after the engine and its feeders have stopped, or before they started. */
static void bench_end(void) {
    if (!g_bench.active) return;
    if (!g_bench.lab.core) {
        for (int i = 0; i < LAB_VAR_COUNT; ++i) {
            char *value = g_bench.saved_env[i];
            int rc = value ? SDL_setenv(g_lab_vars[i], value, 1) : unsetenv(g_lab_vars[i]);
            if (rc) log_event(LOG_ERR, "NET", "Could not restore Lab settings. Restart Hotaru.");
            free(value);
        }
    }
    memset(&g_bench, 0, sizeof(g_bench));
    SDL_AtomicSet(&g_av_delay_ms, 0);
    sync_playback();
    lab_reset(false);
}

static bool start_profile(const config_host_t *host, const stream_settings_t *stream) {
    const lab_settings_t *lab = active_lab();
    sync_playback();
    g_using_core = false;
    lab_reset(!lab->core && lab->recovery);
    lab_playback(lab->core, 0, 0);
    log_msg("HL session core=%d improved=%d adaptive=%d udp_exact=%d smooth=%d improved_schedule=%d extended_stats=%d",
            lab->core, lab->improved, lab->adaptive, lab->udp_exact, stream->smooth_ms, lab->improved_schedule,
            lab->extended_stats);
    if (lab->core) {
#ifdef HOTARU_HAVE_CORE
        log_msg("HL route psn=0 policy=%d core=1", LAB_LAN_ONLY);
        return start_core(host, stream);
#else
        log_event(LOG_ERR, "NET", "This build has no Core module. Choose Lab X in Settings > Lab.");
        return false;
#endif
    }
    char wait[12];
    snprintf(wait, sizeof(wait), "%d", lab->reorder_ms);
    if (SDL_setenv(g_lab_vars[0], lab->feedback ? "1" : "0", 1) ||
        SDL_setenv(g_lab_vars[1], lab->audio_fec ? "1" : "0", 1) || SDL_setenv(g_lab_vars[2], wait, 1)) {
        log_event(LOG_ERR, "NET", "Could not apply Lab settings. Restart Hotaru and try again.");
        return false;
    }
    log_msg("HL route psn=%d policy=%d reorder_ms=%d feedback=%d audio_fec=%d recovery=%d",
            !!(host->via_psn && !host->addr[0]), lab->route, lab->reorder_ms, (int)lab->feedback, (int)lab->audio_fec,
            (int)lab->recovery);
    if (!g_bench.active && host->via_psn && !host->addr[0]) return session_start_psn(host, stream);
    return session_start_lan(host, stream);
}

static bool start_session(const config_host_t *host, const stream_settings_t *stream, const lab_settings_t *bench) {
    lib_init();
    if (!host || !stream || !g_lock) return false;
    SDL_LockMutex(g_lock);
    bool busy = g_session_active || g_psn_connect_active || g_bench.active;
    SDL_UnlockMutex(g_lock);
    if (busy) return false;
    if (!bench) return start_profile(host, stream);
    if (!bench_begin(stream, bench)) return false;
    config_host_t local = *host;
    local.via_psn = false;
    bool ok = start_profile(&local, &g_bench.stream);
    /* A local media refusal can leave a queued QUIT without an active engine. */
    if (!ok || !g_session_active) bench_end();
    return ok;
}

bool session_start(const config_host_t *host, const stream_settings_t *stream) {
    return start_session(host, stream, NULL);
}

bool session_start_bench(const config_host_t *host, const stream_settings_t *stream, const lab_settings_t *lab) {
    if (!host || !host->is_ps5 || !host->addr[0] || !stream || !lab || !session_bench_available()) return false;
#ifdef HOTARU_HAVE_CORE
    if (!session_core_eligible(host)) return false; /* both engines require the same local pairing */
#endif
    return start_session(host, stream, lab);
}

bool session_bench_window(bench_window_t *out) {
    if (!out) return false;
    if (!g_bench.active || !g_session_active || !g_bench.window.id) {
        *out = (bench_window_t){ .tail_ms = UINT_MAX };
        return false;
    }
    *out = g_bench.window;
    return true;
}

bool session_bench_video_fresh(uint32_t max_age_ms) {
    if (!g_bench.active || !g_session_active || !g_lock) return false;
    SDL_LockMutex(g_lock);
    int gap = g_stats.report_id ? g_stats.accepted_submit_gap_max : -1;
    bool fresh = g_stats.connected && g_stats.have_accepted &&
                 bench_fresh_sample(SDL_GetTicks() - g_stats.last_accepted_ms, gap, max_age_ms);
    SDL_UnlockMutex(g_lock);
    return fresh;
}

void session_stop(void) {
    if (g_lock) SDL_LockMutex(g_lock);
    g_sess_head = g_sess_tail;
    if (g_psn_connect_active) { /* the worker cleans itself up and stops the session if it got one */
        g_psn_cancel = true;
        if (g_lock) SDL_UnlockMutex(g_lock);
        return;
    }
    if (g_lock) SDL_UnlockMutex(g_lock);
    if (!g_session_active) return;
    log_msg("HL connection stop=1");
#ifdef HOTARU_HAVE_CORE
    if (g_using_core) g_core->stop();
    else
#endif
    {
        chiaki_session_stop(&g_session);
        chiaki_session_join(&g_session);
        chiaki_session_fini(&g_session);
    }
    g_using_core = false;
    media_end();
    if (g_lock) SDL_LockMutex(g_lock);
    g_sess_head = g_sess_tail; /* discard events queued during join before restart or fallback */
    if (g_lock) SDL_UnlockMutex(g_lock);
    log_msg("session: stopped with %s", g_host.nickname);
    g_session_active = false;
    haptics_clear();
    bench_end();
    g_motion_was = false; /* the next session's motion starts a fresh orientation */
    g_lab_touch_ids[0] = g_lab_touch_ids[1] = -1;
}

/* the kernel's drop counter for the stream socket (the last column of /proc/net/udp[6]): packets
 * that arrived while its receive buffer was full. -1 where there is no such file (macOS) */
static long legacy_socket_drops(void) {
    struct sockaddr_storage a;
    socklen_t len = sizeof(a);
    if (getsockname(g_session.stream_connection.takion.sock, (struct sockaddr *)&a, &len) != 0) return -1;
    unsigned port = a.ss_family == AF_INET6 ? ntohs(((struct sockaddr_in6 *)&a)->sin6_port)
                                            : ntohs(((struct sockaddr_in *)&a)->sin_port);
    FILE *f = fopen(a.ss_family == AF_INET6 ? "/proc/net/udp6" : "/proc/net/udp", "r");
    if (!f) return -1;
    char line[512];
    long drops = -1;
    while (drops < 0 && fgets(line, sizeof(line), f)) {
        unsigned lport = 0;
        if (sscanf(line, " %*d: %*[0-9A-Fa-f]:%x", &lport) != 1 || lport != port) continue;
        size_t n = strlen(line);
        while (n && isspace((unsigned char)line[n - 1])) line[--n] = '\0';
        const char *last = strrchr(line, ' ');
        if (last) drops = strtol(last + 1, NULL, 10);
    }
    fclose(f);
    return drops;
}

static int64_t stream_socket_drops(session_socket_t stream) {
    if (g_using_core) return -1;
    if (!active_lab()->udp_exact) return legacy_socket_drops();
    if (!stream.inode) return -1;
    FILE *f = fopen(stream.ipv6 ? "/proc/net/udp6" : "/proc/net/udp", "r");
    if (!f) return -1;
    int64_t drops = session_socket_drops(stream, f);
    fclose(f);
    return drops;
}

/* main thread: one line every STATS_MS while streaming */
static void stats_tick(void) {
    static int64_t sock_drops_prev = -1; /* the socket's drop counter at the previous line */
    if (!g_session_active || !g_lock) return;
    uint32_t now = SDL_GetTicks();
#ifdef HOTARU_HAVE_CORE
    if (g_using_core) {
        uint32_t target;
        int status = g_core->read_target(&target);
        if (status) {
            char line[112];
            snprintf(line, sizeof(line), "HL quality mask=%d target=%u core=1", status > 0, target);
            lab_record(line, now);
            log_msg("HL quality mask=%d target=%u core=1", status > 0, target);
        }
    }
#endif
    SDL_LockMutex(g_lock);
    startup_second_t sample;
    if (g_stats.connected && g_stats.startup.next < STARTUP_SECONDS) {
        /* Read the clock while holding the same lock as the connected event. */
        unsigned sec = startup_take(&g_stats.startup, SDL_GetTicks(), input_pad_capture(), &sample);
        if (sec) {
            SDL_UnlockMutex(g_lock);
            log_msg("HL startup sec=%u rx_mbps=%.4f rx_fps=%u accepted=%u rejects=%u gap_ms=%d pad=%d", sec,
                    (double)sample.bytes * 8.0 / 1e6, sample.frames, sample.accepted, sample.rejects, sample.gap_ms,
                    sample.capture);
            SDL_LockMutex(g_lock);
            now = SDL_GetTicks();
        }
    }
    /* A feeder may have published a later successful submission since stats_tick began. */
    if (g_stats.benchmark) now = SDL_GetTicks();
    session_socket_t stream = g_stats.socket_id;
    if (!g_stats.connected || !g_stats.window_started) {
        bool start = g_stats.connected;
        if (start) {
            g_stats.since_ms = now;
            g_stats.window_started = true;
        }
        SDL_UnlockMutex(g_lock);
        if (start) sock_drops_prev = stream_socket_drops(stream);
        return;
    }
    /* the live rate session_stats() hands the menu: a LIVE_MS window over the totals, smoothed */
    bool updated = false;
    if (!g_stats.live_ms) {
        g_stats.live_ms = now ? now : 1;
        g_stats.live_bytes = g_stats.total_bytes;
        g_stats.live_frames = g_stats.total_frames;
    } else if (now - g_stats.live_ms >= LIVE_MS) {
        double secs = (double)(now - g_stats.live_ms) / 1000.0;
        double mbps = (double)(g_stats.total_bytes - g_stats.live_bytes) * 8.0 / secs / 1e6;
        double fps = (double)(g_stats.total_frames - g_stats.live_frames) / secs;
        if (g_stats.live_valid) {
            g_stats.live_mbps += (mbps - g_stats.live_mbps) * LIVE_SMOOTH;
            g_stats.live_fps += (fps - g_stats.live_fps) * LIVE_SMOOTH;
        } else {
            g_stats.live_mbps = mbps;
            g_stats.live_fps = fps;
            g_stats.live_valid = true;
        }
        g_stats.live_ms = now;
        updated = true;
        g_stats.live_bytes = g_stats.total_bytes;
        g_stats.live_frames = g_stats.total_frames;
    }

    unsigned paced = g_stats.pace_restarts;
    uint32_t dt = now - g_stats.since_ms;
    if (dt < STATS_MS) {
        SDL_UnlockMutex(g_lock);
        if (updated) lab_playback(g_using_core, SDL_AtomicGet(&g_av_delay_ms), paced);
        return;
    }
    unsigned frames = g_stats.frames, lost = g_stats.frames_lost, rec = g_stats.recovered;
    unsigned fec = g_stats.fec_failures, idr = g_stats.idr_requests;
    uint64_t bytes = g_stats.bytes;
    unsigned gap = g_stats.gap_max_ms, push = g_stats.push_max_ms;
    int vbuf = g_stats.vbuf_max, abuf = g_stats.abuf_max_ms;
    unsigned restarts = g_stats.pace_restarts;
    unsigned vrej = g_stats.video_rejects, arej = g_stats.audio_rejects;
    unsigned audio_attempts = g_stats.audio_attempts, audio_drops = g_stats.audio_drops;
    unsigned video_query = g_stats.video_query_max_ms, audio_query = g_stats.audio_query_max_ms;
    unsigned video_wait = g_stats.video_wait_max_ms;
    int submit_gap = g_stats.accepted_submit_gap_max;
    unsigned long_gaps = g_stats.accepted_submit_gap_ge50, audio_skips = g_stats.audio_skips;
    uint32_t last = g_stats.last_frame_ms;
    unsigned report_id = ++g_stats.report_id;
    bool seen_video = g_stats.total_frames > 0;
    if (g_bench.active) {
        /* The pacer's reset count is cumulative. Attribute only new resets to
         * the interval, including the warm-up interval that the caller skips. */
        g_bench.window = (bench_window_t){ .id = report_id,
                                           .ms = dt,
                                           .frames = frames,
                                           .accepted = g_stats.video_accepted,
                                           .wait_ms = g_stats.wait_ms,
                                           .wait_frames = g_stats.video_accepted + vrej,
                                           .gaps = long_gaps,
                                           .rejects = vrej,
                                           .skips = audio_skips,
                                           .audio_attempts = audio_attempts,
                                           .audio_rejects = arej,
                                           .audio_drops = audio_drops,
                                           .restarts = restarts - g_bench.previous_restarts,
                                           .bytes = bytes,
                                           .first_bytes = g_stats.first_bytes,
                                           .second_bytes = bytes - g_stats.first_bytes,
                                           .tail_ms = g_stats.have_accepted ? now - g_stats.last_accepted_ms : UINT_MAX,
                                           .stall_ms = g_stats.stall_ms,
                                           .max_gap_ms = submit_gap,
                                           .delay_ms = SDL_AtomicGet(&g_av_delay_ms),
                                           .core = g_using_core };
        memcpy(g_bench.window.hist, g_stats.hist, sizeof(g_stats.hist));
        memset(g_stats.hist, 0, sizeof(g_stats.hist));
        g_stats.first_bytes = 0;
        g_stats.wait_ms = 0;
        g_stats.stall_ms = 0;
        g_bench.previous_restarts = restarts;
    }
    g_stats.video_accepted = 0;
    g_stats.video_rejects = g_stats.audio_rejects = 0;
    g_stats.audio_attempts = g_stats.audio_drops = 0;
    g_stats.video_query_max_ms = g_stats.audio_query_max_ms = g_stats.video_wait_max_ms = 0;
    g_stats.accepted_submit_gap_max = -1;
    g_stats.accepted_submit_gap_ge50 = g_stats.audio_skips = 0;
    g_stats.frames = g_stats.frames_lost = g_stats.recovered = g_stats.fec_failures = g_stats.idr_requests = 0;
    g_stats.bytes = 0;
    g_stats.gap_max_ms = g_stats.push_max_ms = 0;
    g_stats.vbuf_max = g_stats.abuf_max_ms = -1;
    g_stats.since_ms = now;
    SDL_UnlockMutex(g_lock);

    /* Read the clock after the snapshot so a newly received frame cannot underflow the age. */
    lab_submit_window(submit_gap, long_gaps, audio_skips, SDL_GetTicks());
    log_msg("HL decoder accepted_submit_gap_max=%d accepted_submit_gap_ge50=%u audio_skips=%u window_ms=%u id=%u",
            submit_gap, long_gaps, audio_skips, (unsigned)dt, report_id);
    feeder_stats_t vs, as;
    feeder_stats(g_video_feed, &vs, true);
    feeder_stats(g_audio_feed, &as, true);
    unsigned age = seen_video ? (unsigned)(SDL_GetTicks() - last) : 0U;
    if (SDL_AtomicGet(&g_pace) & PACE_STATS) {
        log_msg("HL output seen=%d last_age_ms=%u video_reject=%u audio_reject=%u id=%u audio_attempts=%u "
                "audio_drops=%u video_query_max_ms=%u audio_query_max_ms=%u video_wait_max_ms=%u "
                "video_capacity_bytes=%zu audio_capacity_bytes=%zu",
                (int)seen_video, age, vrej, arej, report_id, audio_attempts, audio_drops, video_query, audio_query,
                video_wait, vs.capacity_bytes, as.capacity_bytes);
    } else {
        log_msg("HL output seen=%d last_age_ms=%u video_reject=%u audio_reject=%u id=%u", (int)seen_video, age, vrej,
                arej, report_id);
    }
    int64_t drops = stream_socket_drops(stream);
    int64_t delta = session_socket_drop_delta(sock_drops_prev, drops);
    char sock[80] = "socket drops n/a";
    if (delta >= 0) snprintf(sock, sizeof(sock), "socket drops %u (total %u)", (unsigned)delta, (unsigned)drops);
    else if (drops >= 0) snprintf(sock, sizeof(sock), "socket drops total %u", (unsigned)drops);
    sock_drops_prev = drops;
    lab_playback(g_using_core, SDL_AtomicGet(&g_av_delay_ms), restarts);
    lab_udp(delta);
    if (g_using_core) {
        char line[128];
        snprintf(line, sizeof(line), "HL frames missing=%u recovered=%u core=1", lost, rec);
        lab_record(line, now);
        log_msg("HL frames missing=%u recovered=%u core=1", lost, rec);
    }
    double secs = dt / 1000.0;
    if (g_using_core)
        log_msg("stats: %.1f s, %.1f fps, %.1f Mbps, %u frame(s) lost, FEC failures n/a, IDR requests n/a, "
                "%u recovered, %s id=%u",
                secs, frames / secs, (double)bytes * 8.0 / secs / 1e6, lost, rec, sock, report_id);
    else
        log_msg("stats: %.1f s, %.1f fps, %.1f Mbps, %u frame(s) lost, %u FEC failure(s), %u IDR request(s), "
                "%u recovered, %s id=%u",
                secs, frames / secs, (double)bytes * 8.0 / secs / 1e6, lost, fec, idr, rec, sock, report_id);
    log_msg("stats: frame gap max %u ms, NDL video push max %u ms, NDL render queue max %d, NDL audio max %d ms, "
            "queue max video %u/%u audio %u/%u, queue drops %u/%u id=%u",
            gap, push, vbuf, abuf, vs.depth_max, feeder_slots(g_video_feed), as.depth_max, feeder_slots(g_audio_feed),
            vs.dropped, as.dropped, report_id);
    int smooth = active_smooth_ms();
    if (active_lab()->adaptive)
        log_msg("stats: smoothing Auto, adding %d ms now, %u pacing restart(s) so far", SDL_AtomicGet(&g_av_delay_ms),
                restarts);
    else if (smooth > 0)
        log_msg("stats: smoothing up to %d ms, adding %d ms now, %u pacing restart(s) so far", smooth,
                SDL_AtomicGet(&g_av_delay_ms), restarts);
}

static void lab_poll_recovery(void) {
    if (!g_lock) return;
    SDL_LockMutex(g_lock);
    bool ready = g_session_active && g_stats.connected;
    SDL_UnlockMutex(g_lock);
    if (!ready || !lab_recovery_pending(SDL_GetTicks())) return;
    ChiakiStreamConnection *conn = &g_session.stream_connection;
    if (chiaki_mutex_trylock(&conn->feedback_sender_mutex) != CHIAKI_ERR_SUCCESS) return;
    unsigned reason = conn->feedback_sender_active ? lab_recovery_due(SDL_GetTicks()) : 0;
    bool sent = reason && chiaki_session_request_idr(&g_session) == CHIAKI_ERR_SUCCESS;
    chiaki_mutex_unlock(&conn->feedback_sender_mutex);
    if (!reason) return;
    if (sent) {
        lab_idr_sent(SDL_GetTicks());
        SDL_LockMutex(g_lock);
        g_stats.idr_requests++;
        SDL_UnlockMutex(g_lock);
    }
    log_msg("HL recovery reason=%u sent=%d", reason, (int)sent);
}

bool session_poll(session_event_t *out) {
    lock_init();
    if (g_session_active) sync_playback();
    stats_tick();
    if (!g_using_core) lab_poll_recovery();
    bool got = false;
    if (g_lock) SDL_LockMutex(g_lock);
    if (g_sess_head != g_sess_tail) {
        *out = g_sessq[g_sess_head++ % EV_QUEUE];
        got = true;
    } else if (g_session_active && g_haptic_live && (Sint32)(SDL_GetTicks() - g_haptic_at) > HAPTIC_IDLE_MS) {
        /* the stream stopped: drop any partial batch, and release the motors if they still run */
        haptic_reset(&g_haptic);
        g_haptic_live = false;
        got = g_haptic_on;
        g_haptic_on = false;
        if (got) *out = (session_event_t){ .type = SESSION_EV_RUMBLE };
    }
    if (g_lock) SDL_UnlockMutex(g_lock);
    return got;
}

const config_host_t *session_active_host(void) { return g_session_active ? &g_host : NULL; }

/* the session layer speaks SESSION_PAD_BTN_*; libchiaki wants ChiakiControllerButton */
static uint32_t chiaki_buttons(uint32_t b) {
    uint32_t out = 0;
    if (b & SESSION_PAD_BTN_CROSS) out |= CHIAKI_CONTROLLER_BUTTON_CROSS;
    if (b & SESSION_PAD_BTN_CIRCLE) out |= CHIAKI_CONTROLLER_BUTTON_MOON;
    if (b & SESSION_PAD_BTN_SQUARE) out |= CHIAKI_CONTROLLER_BUTTON_BOX;
    if (b & SESSION_PAD_BTN_TRIANGLE) out |= CHIAKI_CONTROLLER_BUTTON_PYRAMID;
    if (b & SESSION_PAD_BTN_DPAD_LEFT) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT;
    if (b & SESSION_PAD_BTN_DPAD_RIGHT) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT;
    if (b & SESSION_PAD_BTN_DPAD_UP) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_UP;
    if (b & SESSION_PAD_BTN_DPAD_DOWN) out |= CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN;
    if (b & SESSION_PAD_BTN_L1) out |= CHIAKI_CONTROLLER_BUTTON_L1;
    if (b & SESSION_PAD_BTN_R1) out |= CHIAKI_CONTROLLER_BUTTON_R1;
    if (b & SESSION_PAD_BTN_L3) out |= CHIAKI_CONTROLLER_BUTTON_L3;
    if (b & SESSION_PAD_BTN_R3) out |= CHIAKI_CONTROLLER_BUTTON_R3;
    if (b & SESSION_PAD_BTN_OPTIONS) out |= CHIAKI_CONTROLLER_BUTTON_OPTIONS;
    if (b & SESSION_PAD_BTN_SHARE) out |= CHIAKI_CONTROLLER_BUTTON_SHARE;
    if (b & SESSION_PAD_BTN_TOUCHPAD) out |= CHIAKI_CONTROLLER_BUTTON_TOUCHPAD;
    if (b & SESSION_PAD_BTN_PS) out |= CHIAKI_CONTROLLER_BUTTON_PS;
    return out;
}

void session_set_pad(const session_pad_t *pad) {
    if (!pad) return;
    g_last_pad = *pad;
    if (!g_session_active) return;
#ifdef HOTARU_HAVE_CORE
    if (g_using_core) {
        g_core->pad(pad);
        return;
    }
#endif
    ChiakiControllerState st;
    chiaki_controller_state_set_idle(&st);
    st.buttons = chiaki_buttons(pad->buttons);
    st.l2_state = pad->l2;
    st.r2_state = pad->r2;
    st.left_x = pad->left_x;
    st.left_y = pad->left_y;
    st.right_x = pad->right_x;
    st.right_y = pad->right_y;
    _Static_assert(CHIAKI_CONTROLLER_TOUCHES_MAX == 2, "Lab X must support both touchpad slots");
    bool lift[2];
    for (unsigned i = 0; i < 2; ++i) {
        session_touch_t t = session_pad_touch(pad, i);
        st.touches[i] = (ChiakiControllerTouch){ .id = t.id, .x = t.x, .y = t.y };
        lift[i] = session_touch_replaced(g_lab_touch_ids[i], t.id);
    }
    if (pad->motion) {
        const char *why = motion_jumped(pad);
        if (why) { /* a fresh start: no jump from an old orientation */
            log_msg("motion: tracker starts fresh (%s)", why);
            chiaki_orientation_tracker_init(&g_orient);
            chiaki_accel_new_zero_set_inactive(&g_accel_zero, false);
            g_motion_seq = pad->motion_seq - 1;
        } else if (pad->motion_seq != g_motion_seq && pad->motion_ts - g_motion_ts > MOTION_GAP_US) {
            g_orient.timestamp = pad->motion_ts; /* a late forward: integrate nothing over the gap */
        }
        if (pad->motion_seq != g_motion_seq) {
            g_motion_seq = pad->motion_seq;
            g_motion_ts = pad->motion_ts;
            chiaki_orientation_tracker_update(&g_orient, pad->gyro_x, pad->gyro_y, pad->gyro_z, pad->accel_x,
                                              pad->accel_y, pad->accel_z, &g_accel_zero, false, pad->motion_ts);
        }
        chiaki_orientation_tracker_apply_to_controller_state(&g_orient, &st);
    }
    g_motion_was = pad->motion;
    if (lift[0] || lift[1]) {
        ChiakiControllerState released = st;
        for (unsigned i = 0; i < 2; ++i)
            if (lift[i]) released.touches[i] = (ChiakiControllerTouch){ .id = -1 };
        chiaki_session_set_controller_state(&g_session, &released);
    }
    chiaki_session_set_controller_state(&g_session, &st);
    g_lab_touch_ids[0] = st.touches[0].id;
    g_lab_touch_ids[1] = st.touches[1].id;
}

const session_pad_t *session_last_pad(void) { return &g_last_pad; }

bool session_stats(session_stats_t *out) {
    if (!out) return false;
    *out = (session_stats_t){ 0 };
    if (!g_session_active || !g_lock) return false;
    SDL_LockMutex(g_lock);
    bool valid = g_stats.live_valid;
    out->mbps = g_stats.live_mbps;
    out->fps = g_stats.live_fps;
    SDL_UnlockMutex(g_lock);
    return valid;
}

void session_set_login_pin(const char *pin) {
    if (!g_session_active || !pin) return;
#ifdef HOTARU_HAVE_CORE
    if (g_using_core) {
        g_core->pin(pin);
        return;
    }
#endif
    chiaki_session_set_login_pin(&g_session, (const uint8_t *)pin, strlen(pin));
}

/* the wakeup credential is the regist key read as a hex number (chiaki-ng DiscoveryManager) */
static uint64_t regist_credential(const uint8_t key[16]) {
    char s[17];
    memcpy(s, key, 16);
    s[16] = '\0';
    return strtoull(s, NULL, 16);
}

bool session_wakeup(const config_host_t *host) {
    lib_init();
    if (!host || !host->addr[0]) return false;
    ChiakiErrorCode err =
        chiaki_discovery_wakeup(&g_log, NULL, host->addr, regist_credential(host->rp_regist_key), host->is_ps5);
    if (err != CHIAKI_ERR_SUCCESS) {
        log_event(LOG_WARN, "HOST", "Wake-up failed: %s", chiaki_error_string(err));
        return false;
    }
    log_msg("chiaki: wake-up packet sent to %s", host->addr);
    return true;
}

bool session_sleep(void) {
    if (!g_session_active || g_bench.active) return false;
#ifdef HOTARU_HAVE_CORE
    if (g_using_core) return g_core->sleep();
#endif
    ChiakiErrorCode err = chiaki_session_goto_bed(&g_session);
    if (err != CHIAKI_ERR_SUCCESS) {
        log_msg("session: rest request to %s failed: %s", g_host.nickname, chiaki_error_string(err));
        return false;
    }
    log_msg("session: rest request sent to %s", g_host.nickname);
    return true;
}

/* ---------- discovery ---------- */

#define DISC_PING_MS   500 /* chiaki-ng gui/src/discoverymanager.cpp: PING_MS, HOSTS_MAX, DROP_PINGS */
#define DISC_DROP      3
#define DISC_BCAST_MAX 8

static ChiakiDiscoveryService g_disc;
static bool g_disc_on;
static session_found_t g_found[SESSION_FOUND_MAX];
static int g_found_n;
static unsigned g_found_gen;

static void copy_str(char *dst, size_t cap, const char *src) { snprintf(dst, cap, "%s", src ? src : ""); }

/* libchiaki's discovery thread: the whole list, whenever a console appears, changes or goes */
static void disc_cb(ChiakiDiscoveryHost *hosts, size_t count, void *user) {
    (void)user;
    session_found_t list[SESSION_FOUND_MAX];
    int n = 0;
    for (size_t i = 0; i < count && n < SESSION_FOUND_MAX; i++) {
        ChiakiDiscoveryHost *h = &hosts[i];
        if (h->state == CHIAKI_DISCOVERY_HOST_STATE_UNKNOWN || !h->host_addr) continue;
        session_found_t *f = &list[n++];
        copy_str(f->addr, sizeof(f->addr), h->host_addr);
        copy_str(f->host_id, sizeof(f->host_id), h->host_id);
        copy_str(f->name, sizeof(f->name), h->host_name);
        copy_str(f->system_version, sizeof(f->system_version), h->system_version);
        copy_str(f->app_name, sizeof(f->app_name), h->running_app_name);
        f->ps5 = chiaki_discovery_host_is_ps5(h);
        f->ready = h->state == CHIAKI_DISCOVERY_HOST_STATE_READY;
        log_probe("discovery: %s %s at %s, id %s, %s, firmware %s, protocol %s, port %u, app \"%s\" (%s)",
                  f->ps5 ? "PS5" : "PS4", f->name, f->addr, f->host_id, f->ready ? "ready" : "standby",
                  f->system_version, h->device_discovery_protocol_version ? h->device_discovery_protocol_version : "",
                  (unsigned)h->host_request_port, f->app_name, h->running_app_titleid ? h->running_app_titleid : "");
    }
    SDL_LockMutex(g_lock);
    memcpy(g_found, list, sizeof(list[0]) * (size_t)n);
    g_found_n = n;
    g_found_gen++;
    SDL_UnlockMutex(g_lock);
}

/* every IPv4 interface's broadcast address: a console answers 255.255.255.255 only on some setups */
static int broadcast_addrs(struct sockaddr_storage *out, int max) {
    struct ifaddrs *list;
    int n = 0;
    if (getifaddrs(&list) != 0) return 0;
    for (struct ifaddrs *it = list; it && n < max; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || (it->ifa_flags & IFF_LOOPBACK) ||
            !(it->ifa_flags & IFF_BROADCAST) || !it->ifa_broadaddr)
            continue;
        struct sockaddr_in b;
        memcpy(&b, it->ifa_broadaddr, sizeof(b));
        if (b.sin_addr.s_addr == 0xffffffff || !b.sin_addr.s_addr) continue;
        memset(&out[n], 0, sizeof(out[n]));
        memcpy(&out[n], &b, sizeof(b));
        char a[INET_ADDRSTRLEN];
        log_probe("discovery: broadcast on %s to %s", it->ifa_name, inet_ntop(AF_INET, &b.sin_addr, a, sizeof(a)));
        n++;
    }
    freeifaddrs(list);
    return n;
}

bool session_discovery_start(void) {
    lib_init();
    if (g_disc_on) return true;
    struct sockaddr_storage send = { 0 };
    struct sockaddr_in all = { 0 };
    all.sin_family = AF_INET;
    all.sin_addr.s_addr = 0xffffffff; /* 255.255.255.255, then the interfaces' own broadcast */
    memcpy(&send, &all, sizeof(all));
    struct sockaddr_storage bcast[DISC_BCAST_MAX];
    ChiakiDiscoveryServiceOptions o = { 0 };
    o.ping_ms = DISC_PING_MS;
    o.ping_initial_ms = DISC_PING_MS;
    o.hosts_max = SESSION_FOUND_MAX;
    o.host_drop_pings = DISC_DROP;
    o.send_addr = &send;
    o.send_addr_size = sizeof(all);
    o.broadcast_num = (size_t)broadcast_addrs(bcast, DISC_BCAST_MAX);
    o.broadcast_addrs = o.broadcast_num ? bcast : NULL;
    o.cb = disc_cb;
    ChiakiErrorCode err = chiaki_discovery_service_init(&g_disc, &o, &g_log);
    if (err != CHIAKI_ERR_SUCCESS) {
        log_msg("chiaki: discovery could not start: %s", chiaki_error_string(err));
        return false;
    }
    g_disc_on = true;
    log_msg("chiaki: discovery started (%d broadcast address%s)", (int)o.broadcast_num,
            o.broadcast_num == 1 ? "" : "es");
    return true;
}

void session_discovery_stop(void) {
    if (!g_disc_on) return;
    chiaki_discovery_service_fini(&g_disc); /* joins its thread: no callback after this */
    g_disc_on = false;
    SDL_LockMutex(g_lock);
    g_found_n = 0;
    g_found_gen++;
    SDL_UnlockMutex(g_lock);
    log_msg("chiaki: discovery stopped");
}

int session_discovery_list(session_found_t *out, int max, unsigned *gen) {
    lock_init();
    SDL_LockMutex(g_lock);
    int n = g_found_n < max ? g_found_n : max;
    if (n > 0) memcpy(out, g_found, sizeof(out[0]) * (size_t)n);
    if (gen) *gen = g_found_gen;
    SDL_UnlockMutex(g_lock);
    return n;
}

/* ---------- registration ---------- */

bool session_reg_available(void) { return true; }
bool session_reg_running(void) { return g_regist_active; }

bool session_reg_begin_pin(const char *addr, const char *pin, bool ps5, const uint8_t account_id[8]) {
    lib_init();
    if (g_regist_active || !addr || !*addr || !pin) return false;
    memset(&g_regist, 0, sizeof(g_regist));
    snprintf(g_regist_addr, sizeof(g_regist_addr), "%s", addr);

    ChiakiRegistInfo info = { 0 };
    info.target = target_of(ps5);
    info.host = g_regist_addr;
    info.broadcast = false;
    info.pin = (uint32_t)strtoul(pin, NULL, 10);
    int account = config_psn_find(account_id);
    if (account >= 0) memcpy(info.psn_account_id, config_psn_at(account)->account_id, CHIAKI_PSN_ACCOUNT_ID_SIZE);

    g_regist_gen = ++g_reg_gen;
    ChiakiErrorCode err = chiaki_regist_start(&g_regist, &g_log, &info, regist_cb, NULL);
    if (err != CHIAKI_ERR_SUCCESS) {
        log_event(LOG_ERR, "REG", "chiaki_regist_start failed: %s", chiaki_error_string(err));
        return false;
    }
    g_regist_active = true;
    log_msg("reg: registering with %s (PIN)", g_regist_addr);
    return true;
}

/* ---------- PSN account: OAuth token exchange + the attached-device list ---------- */

/* POST a form body to the PSN token endpoint (Basic auth with the app's client id/secret).
 * Returns the HTTP status, or -1 on a transfer error; both are logged (never the body/tokens). */
static long psn_post_form(const char *body, struct http_buf *out) {
    CURL *h = curl_easy_init();
    if (!h) return -1;
    struct curl_slist *hdrs = curl_slist_append(NULL, "Content-Type: application/x-www-form-urlencoded");
    bool ready = hdrs && psn_transport(h, PSN_TOKEN_URL, false) && curl_easy_setopt(h, CURLOPT_POST, 1L) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_POSTFIELDS, body) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_USERPWD, PSN_CLIENT_ID ":" PSN_CLIENT_SECRET) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, http_write_cb) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_WRITEDATA, out) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_TIMEOUT, 30L) == CURLE_OK;
    CURLcode rc = ready ? curl_easy_perform(h) : CURLE_FAILED_INIT;
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(h);
    if (rc != CURLE_OK) {
        log_msg("psn: token request failed: %s", curl_easy_strerror(rc));
        return -1;
    }
    log_msg("psn: token request HTTP %ld", status);
    return status;
}

/* GET the account info (user_id + online_id); the access token is part of the URL. -1 on transfer error */
static long psn_get_account(const char *access_token, struct http_buf *out) {
    char url[512];
    int length = snprintf(url, sizeof(url), "%s/%s", PSN_TOKEN_URL, access_token);
    if (length < 0 || (size_t)length >= sizeof(url)) {
        psn_clear_bytes(url, sizeof(url));
        return -1;
    }
    CURL *h = curl_easy_init();
    if (!h) {
        psn_clear_bytes(url, sizeof(url));
        return -1;
    }
    bool ready = psn_transport(h, url, false) &&
                 curl_easy_setopt(h, CURLOPT_USERPWD, PSN_CLIENT_ID ":" PSN_CLIENT_SECRET) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, http_write_cb) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_WRITEDATA, out) == CURLE_OK &&
                 curl_easy_setopt(h, CURLOPT_TIMEOUT, 30L) == CURLE_OK;
    psn_clear_bytes(url, sizeof(url)); /* curl copies CURLOPT_URL */
    CURLcode rc = ready ? curl_easy_perform(h) : CURLE_FAILED_INIT;
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(h);
    if (rc != CURLE_OK) {
        log_msg("psn: account request failed: %s", curl_easy_strerror(rc));
        return -1;
    }
    log_msg("psn: account request HTTP %ld", status);
    return status;
}

static bool json_string(json_object *o, const char *key, char *out, size_t cap) {
    json_object *v = NULL;
    if (!o || !json_object_object_get_ex(o, key, &v)) return false;
    const char *s = json_object_get_string(v);
    if (!s) return false;
    snprintf(out, cap, "%s", s);
    return true;
}

static int json_int(json_object *o, const char *key, int dflt) {
    json_object *v = NULL;
    if (!o || !json_object_object_get_ex(o, key, &v)) return dflt;
    return json_object_get_int(v);
}

/* ---------- PSN access token refresh (grant_type=refresh_token) ---------- */

/* Exchange the refresh token for a fresh access token and store it (chiaki-ng PSNToken::RefreshPsnToken). */
static bool psn_token_refresh(int ai) {
    const config_psn_t *p = config_psn_at(ai);
    if (!p) return false;
    char refresh[256];
    snprintf(refresh, sizeof(refresh), "%s", p->refresh_token);
    uint8_t account_id[8];
    memcpy(account_id, p->account_id, sizeof(account_id));
    char online_id[32];
    snprintf(online_id, sizeof(online_id), "%s", p->online_id);
    if (!refresh[0]) return false;

    char *rt = curl_easy_escape(NULL, refresh, 0);
    char *sc = curl_easy_escape(NULL, PSN_SCOPE_PLAIN, 0);
    char body[1024];
    snprintf(body, sizeof(body), "grant_type=refresh_token&refresh_token=%s&scope=%s&redirect_uri=%s&", rt ? rt : "",
             sc ? sc : "", PSN_REDIRECT);
    if (rt) psn_clear_bytes(rt, strlen(rt));
    curl_free(rt);
    curl_free(sc);

    struct http_buf tok = { 0 };
    long st = psn_post_form(body, &tok);
    psn_clear_bytes(body, sizeof(body));
    bool ok = false;
    if (st == 200) {
        json_object *j = tok.data ? json_tokener_parse(tok.data) : NULL;
        char access[256] = "", new_refresh[256] = "";
        if (j && json_string(j, "access_token", access, sizeof(access))) {
            json_string(j, "refresh_token", new_refresh, sizeof(new_refresh));
            int expires = json_int(j, "expires_in", 3600);
            int k = config_psn_find(account_id); /* it may have been signed out meanwhile */
            if (k >= 0) {
                config_psn_set_tokens(k, access, new_refresh[0] ? new_refresh : refresh,
                                      (long long)time(NULL) + (expires > 0 ? expires : 3600));
                config_save();
            }
            ok = true;
            log_msg("psn: access token refreshed");
        }
        psn_clear_bytes(access, sizeof(access));
        psn_clear_bytes(new_refresh, sizeof(new_refresh));
        if (j) json_object_put(j);
    } else {
        log_msg("psn: token refresh failed (HTTP %ld)", st);
    }
    psn_clear_bytes(refresh, sizeof(refresh));
    http_buf_free(&tok);
    return ok;
}

/* Make sure the stored access token is usable, refreshing when it has expired or its age is
 * unknown. Returns false only when there is no token at all. */
static bool psn_ensure_token(int ai) {
    const config_psn_t *p = config_psn_at(ai);
    if (!p || !p->access_token[0]) return false;
    if (p->expires_at && (long long)time(NULL) + 60 < p->expires_at) return true; /* still valid */
    if (psn_token_refresh(ai)) return true;
    return p->access_token[0] != '\0'; /* refresh failed: fall back to the stored token */
}

static void reg_push_failf(unsigned op, const char *fmt, ...) {
    session_reg_event_t ev = { .type = REG_EV_FAILED, .op = op };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ev.reason, sizeof(ev.reason), fmt, ap);
    va_end(ap);
    reg_push(&ev);
}

typedef struct {
    unsigned op;
    char code[SESSION_PSN_CODE_MAX];
} psn_code_job;

/* network, so it runs on its own thread: exchange the code, read the account, queue the result */
static int psn_code_thread(void *data) {
    psn_code_job *job = data;
    unsigned op = job->op;
    struct http_buf tok = { 0 }, acc = { 0 };
    char *code_esc = curl_easy_escape(NULL, job->code, 0);
    char *scope_esc = curl_easy_escape(NULL, PSN_SCOPE_PLAIN, 0);
    char body[SESSION_PSN_CODE_MAX * 3 + 512];
    snprintf(body, sizeof(body), "grant_type=authorization_code&code=%s&scope=%s&redirect_uri=%s&",
             code_esc ? code_esc : "", scope_esc ? scope_esc : "", PSN_REDIRECT);
    if (code_esc) psn_clear_bytes(code_esc, strlen(code_esc));
    curl_free(code_esc);
    curl_free(scope_esc);

    char access[256] = "", refresh[256] = "";
    long st = psn_post_form(body, &tok);
    psn_clear_bytes(body, sizeof(body));
    if (st != 200) {
        if (st < 0) reg_push_failf(op, "Could not reach the PSN sign-in service");
        else if (st == 400 || st == 401)
            reg_push_failf(op, "PSN did not accept the code (it expires quickly; sign in again)");
        else reg_push_failf(op, "PSN sign-in failed (HTTP %ld)", st);
        goto out;
    }
    json_object *jt = tok.data ? json_tokener_parse(tok.data) : NULL;
    if (!jt || !json_string(jt, "access_token", access, sizeof(access))) {
        if (jt) json_object_put(jt);
        reg_push_failf(op, "PSN did not return a token");
        goto out;
    }
    json_string(jt, "refresh_token", refresh, sizeof(refresh));
    int expires_in = json_int(jt, "expires_in", 3600);
    json_object_put(jt);

    st = psn_get_account(access, &acc);
    if (st != 200) {
        if (st < 0) reg_push_failf(op, "Could not reach the PSN account service");
        else reg_push_failf(op, "PSN account lookup failed (HTTP %ld)", st);
        goto out;
    }
    json_object *ja = acc.data ? json_tokener_parse(acc.data) : NULL;
    char user_id[32] = "", online_id[32] = "";
    bool have_id = ja && json_string(ja, "user_id", user_id, sizeof(user_id));
    if (have_id) json_string(ja, "online_id", online_id, sizeof(online_id));
    if (ja) json_object_put(ja);
    char *end = NULL;
    unsigned long long uid = have_id ? strtoull(user_id, &end, 10) : 0;
    if (!have_id || !user_id[0] || (end && *end) || uid == 0) {
        reg_push_failf(op, "PSN did not return the account id");
        goto out;
    }
    /* user_id is a decimal number; the account id is its 8 little-endian bytes (chiaki-ng psnaccountid.cpp) */
    uint8_t id[8];
    for (int i = 0; i < 8; i++) id[i] = (uint8_t)(uid >> (8 * i));

    session_reg_event_t ev = { .type = REG_EV_PSN_LINKED, .op = op };
    memcpy(ev.psn.account_id, id, sizeof(id));
    ev.psn.linked = true;
    snprintf(ev.psn.online_id, sizeof(ev.psn.online_id), "%s", online_id);
    snprintf(ev.psn.access_token, sizeof(ev.psn.access_token), "%s", access);
    snprintf(ev.psn.refresh_token, sizeof(ev.psn.refresh_token), "%s", refresh);
    ev.psn.expires_at = (long long)time(NULL) + (expires_in > 0 ? expires_in : 3600);
    reg_push(&ev);
    psn_clear_bytes(&ev, sizeof(ev));

out:
    psn_clear_bytes(access, sizeof(access));
    psn_clear_bytes(refresh, sizeof(refresh));
    psn_clear_bytes(job, sizeof(*job));
    http_buf_free(&tok);
    http_buf_free(&acc);
    free(job);
    return 0;
}

bool session_reg_submit_code(const char *code) {
    lib_init();
    if (!code || !*code) return false;
    psn_code_job *job = malloc(sizeof(*job));
    if (!job) return false;
    job->op = ++g_reg_gen;
    snprintf(job->code, sizeof(job->code), "%s", code);
    SDL_Thread *t = SDL_CreateThread(psn_code_thread, "psn-code", job);
    if (!t) {
        psn_clear_bytes(job, sizeof(*job));
        free(job);
        return false;
    }
    SDL_DetachThread(t);
    return true;
}

/* the consoles attached to the PSN account (chiaki_holepunch_list_devices); network, so on a thread */
typedef struct {
    unsigned op;
    char token[256];
    uint8_t account_id[8];
} psn_dev_job;

static int psn_devices_thread(void *data) {
    psn_dev_job *job = data;
    unsigned op = job->op;
    session_reg_event_t ev = { .type = REG_EV_PSN_DEVICES, .op = op };
    memcpy(ev.account_id, job->account_id, sizeof(ev.account_id));
    const ChiakiHolepunchConsoleType types[2] = { CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5,
                                                  CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4 };
    int n = 0;
    bool failed = false;
    for (int ti = 0; ti < 2 && n < SESSION_PSN_DEVICES_MAX; ti++) {
        ChiakiHolepunchDeviceInfo *devs = NULL;
        size_t count = 0;
        ChiakiErrorCode err = chiaki_holepunch_list_devices(job->token, types[ti], &devs, &count, &g_log);
        if (err != CHIAKI_ERR_SUCCESS) {
            log_msg("psn: list_devices(%d) failed: %s", (int)types[ti], chiaki_error_string(err));
            failed = true;
            continue;
        }
        for (size_t i = 0; i < count && n < SESSION_PSN_DEVICES_MAX; i++) {
            if (!devs[i].remoteplay_enabled) continue;
            snprintf(ev.devices[n].name, sizeof(ev.devices[n].name), "%s", devs[i].device_name);
            memcpy(ev.devices[n].uid, devs[i].device_uid, sizeof(ev.devices[n].uid));
            ev.devices[n].ps5 = types[ti] == CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5;
            n++;
        }
        if (devs) chiaki_holepunch_free_device_list(&devs);
    }
    free(job);
    ev.device_count = n;
    if (n == 0) {
        if (failed) reg_push_failf(op, "Could not list your consoles (sign in again?)");
        else reg_push_failf(op, "No consoles with Remote Play on this PSN account");
        return 0;
    }
    reg_push(&ev);
    return 0;
}

bool session_psn_fetch_devices(const uint8_t account_id[8]) {
    lib_init();
    int ai = config_psn_find(account_id);
    if (g_psn_fetching || ai < 0 || !config_psn_at(ai)->access_token[0]) return false;
    psn_ensure_token(ai); /* refresh an expired access token before listing */
    psn_dev_job *job = malloc(sizeof(*job));
    if (!job) return false;
    /* On success the worker owns job and may free it before SDL_CreateThread returns. */
    unsigned op = ++g_reg_gen;
    job->op = op;
    memcpy(job->account_id, config_psn_at(ai)->account_id, sizeof(job->account_id));
    snprintf(job->token, sizeof(job->token), "%s", config_psn_at(ai)->access_token);
    SDL_Thread *t = SDL_CreateThread(psn_devices_thread, "psn-devices", job);
    if (!t) {
        free(job);
        return false;
    }
    g_psn_fetching = true;
    g_fetch_gen = op;
    SDL_DetachThread(t);
    return true;
}

bool session_reg_begin_psn(const uint8_t account_id[8], bool ps5) {
    (void)account_id;
    (void)ps5;
    /* PSN consoles are registered automatically inside a PSN connect (the library runs
     * chiaki_regist over the holepunch control socket and then streams); a separate
     * registration step is not needed. Listing devices is session_psn_fetch_devices(). */
    log_event(LOG_ERR, "REG", "PSN consoles register during the PSN connection");
    return false;
}

void session_reg_stop(void) {
    g_reg_gen++; /* invalidate any in-flight PSN worker's queued result */
    g_psn_fetching = false;
    if (!g_regist_active) return;
    chiaki_regist_stop(&g_regist);
    chiaki_regist_fini(&g_regist);
    g_regist_active = false;
}

bool session_reg_poll(session_reg_event_t *out) {
    lock_init();
    bool got = false, reap = false;
    session_reg_event_t ev = { 0 };
    if (g_lock) SDL_LockMutex(g_lock);
    while (g_reg_head != g_reg_tail) {
        ev = g_regq[g_reg_head++ % EV_QUEUE];
        /* a terminal chiaki_regist event means its thread is done: reap it even if the result is stale */
        if (ev.from_regist && ev.op == g_regist_gen &&
            (ev.type == REG_EV_SUCCESS || ev.type == REG_EV_FAILED || ev.type == REG_EV_CANCELED))
            reap = true;
        if (ev.op == g_reg_gen) { /* deliver only the current operation's events */
            *out = ev;
            got = true;
            break;
        }
        if (ev.op == g_fetch_gen) g_psn_fetching = false;
    }
    if (g_lock) SDL_UnlockMutex(g_lock);
    if (reap && g_regist_active) {
        chiaki_regist_fini(&g_regist);
        g_regist_active = false;
    }
    if (got && ev.op == g_fetch_gen) g_psn_fetching = false;
    return got;
}

const char *session_reg_psn_url(void) {
    static char url[sizeof(PSN_AUTH_URL) + CONFIG_DUID_LEN + 8];
    snprintf(url, sizeof(url), "%sduid=%s&", PSN_AUTH_URL, config_device_uid());
    return url;
}

#endif /* HOTARU_HAVE_LIBCHIAKI */
