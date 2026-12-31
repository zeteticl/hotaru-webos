/* log.c - UI events stay on the main thread. One worker owns the telemetry file. */
#include "log.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <io.h>
#endif

#define PENDING  64
#define RECORDS  128
#define LINE_LEN 544
#ifndef LAB_LOG_LIMIT
#define LAB_LOG_LIMIT (1024u * 1024u)
#endif

typedef struct {
    struct timespec at;
    char text[LINE_LEN];
} record_t;

enum { KEY_EVENT, AXIS_EVENT, POINTER_EVENT, INPUT_KINDS };

static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t thread;
    bool active, urgent, stopping;
    unsigned first, count, dropped;
    unsigned input[INPUT_KINDS];
    struct timespec first_input;
    bool first_frame;
    long last_rss;
    record_t ring[RECORDS];
} g_log = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
static atomic_bool g_probe, g_enabled = true;
static struct {
    unsigned ms, frames, loops;
    double screens, sum, peak, cpu;
    long rss;
    bool no_cpu;
} g_frames; /* protected by g_log.lock */
static pthread_t g_main;
static log_sink_t g_sink;
static pthread_mutex_t g_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    log_level_t level;
    char tag[16], msg[128];
} g_pending[PENDING];
static unsigned g_head, g_tail;

static bool starts(const char *s, const char *prefix) { return !strncmp(s, prefix, strlen(prefix)); }

/* Reject malformed, truncated or multiline messages rather than passing private text to the file. */
static bool numeric(const char *s) {
    static const char *groups[] = { "build ",  "cc ",      "sources ", "audio ",      "quality ", "reorder ",
                                    "output ", "profile ", "frames ",  "recovery ",   "route ",   "decoder ",
                                    "logger ", "display ", "session ", "connection ", "touch ",   "evdev ",
                                    "pad ",    "startup ", "bench ",   NULL };
    unsigned i = 0;
    while (groups[i] && !starts(s, groups[i])) i++;
    if (!groups[i]) return false;
    s += strlen(groups[i]) - 1;
    do {
        if (*s++ != ' ') return false;
        size_t key = strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_");
        if (!key || s[key] != '=' || starts(s, "pin=") || starts(s, "token=") || starts(s, "password=") ||
            starts(s, "account=") || starts(s, "account_id="))
            return false;
        s += key + 1;
        if (*s == '-') s++;
        size_t n = strspn(s, "0123456789");
        if (!n) return false;
        s += n;
        if (*s == '.') {
            n = strspn(++s, "0123456789");
            if (!n) return false;
            s += n;
        }
        if (*s == 'e') {
            s++;
            if (*s == '-' || *s == '+') s++;
            n = strspn(s, "0123456789");
            if (!n) return false;
            s += n;
        }
    } while (*s);
    return true;
}

/* Producers only enqueue. No disk writes, formatting dates or waiting for space on the receive path. */
static void queue_locked(const char *text, bool urgent) {
    if (!g_log.active || g_log.stopping) return;
    if (g_log.count == RECORDS) {
        g_log.dropped++;
        if (!urgent) return;
        g_log.first = (g_log.first + 1) % RECORDS;
        g_log.count--;
    }
    record_t *r = &g_log.ring[(g_log.first + g_log.count++) % RECORDS];
    clock_gettime(CLOCK_REALTIME, &r->at);
    snprintf(r->text, sizeof(r->text), "%s", text);
    if (urgent || g_log.count == RECORDS / 2) {
        g_log.urgent = true;
        pthread_cond_signal(&g_log.wake);
    }
}

static void enqueue(const char *text, bool urgent) {
    pthread_mutex_lock(&g_log.lock);
    queue_locked(text, urgent);
    pthread_mutex_unlock(&g_log.lock);
}

/* Only category counts cross the thread boundary. Do not fill the record queue
 * with one entry per input event or keep the actual key / axis values. */
static bool input_pending(void) {
    return g_log.input[KEY_EVENT] || g_log.input[AXIS_EVENT] || g_log.input[POINTER_EVENT];
}

static void count_input(unsigned kind) {
    pthread_mutex_lock(&g_log.lock);
    if (g_log.active && !g_log.stopping && g_probe && g_enabled) {
        if (!input_pending()) clock_gettime(CLOCK_MONOTONIC, &g_log.first_input);
        if (g_log.input[kind] < UINT_MAX) g_log.input[kind]++;
    }
    pthread_mutex_unlock(&g_log.lock);
}

static void flush_input_locked(bool force) {
    if (!input_pending()) return;
    if (!force) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec < g_log.first_input.tv_sec + 1 ||
            (now.tv_sec == g_log.first_input.tv_sec + 1 && now.tv_nsec < g_log.first_input.tv_nsec))
            return;
    }
    char text[96];
    snprintf(text, sizeof(text), "probe: events key=%u axis=%u pointer=%u", g_log.input[KEY_EVENT],
             g_log.input[AXIS_EVENT], g_log.input[POINTER_EVENT]);
    queue_locked(text, false);
    memset(g_log.input, 0, sizeof(g_log.input));
}

static void flush_frames_locked(void) {
    if (!g_frames.ms) return;
    char text[LINE_LEN];
    double secs = g_frames.ms / 1000.0;
    int n = snprintf(text, sizeof(text),
                     "probe: frame: %.1f drawn/s (%.0f%% of the screen each), lvgl %.2f ms avg, %.1f ms max, "
                     "%.0f loops/s, rss %ld MB, cpu %d%% of a core, span %u ms",
                     g_frames.frames / secs, g_frames.frames ? g_frames.screens * 100.0 / g_frames.frames : 0.0,
                     g_frames.sum / g_frames.loops, g_frames.peak, g_frames.loops / secs, g_frames.rss,
                     g_frames.no_cpu ? -1 : (int)(g_frames.cpu / g_frames.ms + 0.5), g_frames.ms);
    if (n > 0 && (size_t)n < sizeof(text)) queue_locked(text, false);
    memset(&g_frames, 0, sizeof(g_frames));
}

void log_frame_sample(unsigned ms, unsigned frames, unsigned long pixels, unsigned area, unsigned loops, double sum_ms,
                      double max_ms, long rss_mb, int cpu_pct) {
    if (!ms || !area || !loops) return;
    pthread_mutex_lock(&g_log.lock);
    if (g_log.active && !g_log.stopping && g_enabled && g_probe) {
        /* Keep busy or slow intervals separate. Never dilute a spike with preceding idle time. */
        bool quiet = !g_log.first_frame && ms <= 6000 && frames * 1000.0 <= 2.0 * ms && max_ms <= 33 && cpu_pct < 10 &&
                     rss_mb == g_log.last_rss;
        if (!quiet) flush_frames_locked();
        g_log.first_frame = false;
        g_log.last_rss = rss_mb;
        g_frames.ms += ms;
        g_frames.frames += frames;
        g_frames.loops += loops;
        g_frames.screens += pixels / (double)area;
        g_frames.sum += sum_ms;
        if (max_ms > g_frames.peak) g_frames.peak = max_ms;
        g_frames.rss = rss_mb;
        if (cpu_pct < 0) g_frames.no_cpu = true;
        else g_frames.cpu += (double)cpu_pct * ms;
        if (!quiet || g_frames.ms >= 30000) flush_frames_locked();
    }
    pthread_mutex_unlock(&g_log.lock);
}

static void set_flag(atomic_bool *flag, bool on, const char *marker) {
    pthread_mutex_lock(&g_log.lock);
    if (atomic_exchange(flag, on) != on) {
        if (!on) {
            flush_input_locked(true);
            flush_frames_locked();
        }
        g_log.first_frame = true;
        if (flag == &g_enabled || g_enabled) queue_locked(marker, true);
    }
    pthread_mutex_unlock(&g_log.lock);
}

static FILE *open_log(const char *path) {
#ifdef _WIN32
    return fopen(path, "wb");
#else
    if (!strcmp(path, "/dev/stdout")) return fdopen(dup(STDOUT_FILENO), "w");
    /* The developer SSH account reads this file. Only sanitized fields may leave the UI. */
    int fd = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || ftruncate(fd, 0) ||
        fchmod(fd, 0644)) {
        close(fd);
        return NULL;
    }
    FILE *file = fdopen(fd, "w");
    if (!file) close(fd);
    return file;
#endif
}

/* Only the file copy can be sparse. Keep the original data for the overlay,
 * benchmark, and numeric privacy check. Explicit zeros in other fields (e.g.
 * masks), negative sentinels, and unfamiliar groups are always preserved. */
static void compact_counters(char *text) {
    static const struct {
        const char *group, *keys;
    } rules[] = {
        { "HL cc ", " different clamped old_lost_no_wrap new_lost " },
        { "HL sources ", " zero_fec multi wrap " },
        { "HL audio ", " packet_dup packet_old packet_gap missing pending recovered fec conceal resync " },
        { "HL frames ", " fec_ok fec_fail idr_sent idr_wait_drop ref_failed " },
        { "HL reorder ", " old ahead skipped late_returns " },
    };
    for (size_t i = 0; i < sizeof(rules) / sizeof(*rules); i++) {
        if (!starts(text, rules[i].group)) continue;
        char *dst = text + strlen(rules[i].group) - 1;
        if (strstr(dst, " sparse=")) return;
        const char *src = dst;
        char compact[LINE_LEN];
        size_t len = 0;
        while (*src) {
            const char *next = strchr(src + 1, ' ');
            size_t n = next ? (size_t)(next - src) : strlen(src);
            if (n >= 4 && n < 40 && !memcmp(src + n - 2, "=0", 2)) {
                char name[40];
                memcpy(name, src, n - 2);
                name[n - 2] = ' ';
                name[n - 1] = '\0';
                if (strstr(rules[i].keys, name)) {
                    src += n;
                    continue;
                }
            }
            memcpy(compact + len, src, n);
            len += n;
            src += n;
        }
        static const char marker[] = " sparse=1";
        if (len && len + sizeof(marker) - 1 < strlen(dst)) {
            memcpy(dst, compact, len);
            memcpy(dst + len, marker, sizeof(marker));
        }
        return;
    }
}

/* A fresh first timestamp and generation marker signal rollover without retaining extra files. */
static bool write_line(FILE *file, const record_t *record, unsigned *used, unsigned *generation, char *build) {
    struct tm tm = { 0 };
#ifdef _WIN32
    localtime_s(&tm, &record->at.tv_sec);
#else
    localtime_r(&record->at.tv_sec, &tm);
#endif
    char stamp[24];
    snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%03ld", tm.tm_hour, tm.tm_min, tm.tm_sec,
             record->at.tv_nsec / 1000000L);
    if (*used + strlen(record->text) + 15 > LAB_LOG_LIMIT) {
        if (fflush(file) || fseek(file, 0, SEEK_SET)) return false;
#ifdef _WIN32
        if (_chsize(_fileno(file), 0)) return false;
#else
        if (ftruncate(fileno(file), 0)) return false;
#endif
        int n = fprintf(file, "%s HL logger generation=%u\n", stamp, ++*generation);
        if (n < 0) return false;
        *used = (unsigned)n;
        if (*build) {
            n = fprintf(file, "%s %s\n", stamp, build);
            if (n < 0) return false;
            *used += (unsigned)n;
        }
    }
    if (starts(record->text, "HL build ")) memcpy(build, record->text, LINE_LEN);
    int n = fprintf(file, "%s %s\n", stamp, record->text);
    if (n < 0) return false;
    *used += (unsigned)n;
    return true;
}

static void *writer(void *arg) {
    FILE *file = arg;
    unsigned used = 0, generation = 0;
    bool ok = true;
    char build[LINE_LEN] = "";
    for (;;) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec++;
        pthread_mutex_lock(&g_log.lock);
        while (!g_log.stopping && !g_log.urgent)
            if (pthread_cond_timedwait(&g_log.wake, &g_log.lock, &deadline) != 0) break;
        flush_input_locked(false);
        const bool stopping = g_log.stopping;
        const unsigned dropped = g_log.dropped;
        unsigned left = g_log.count;
        g_log.urgent = false;
        g_log.dropped = 0;
        while (left-- && g_log.count) {
            record_t r = g_log.ring[g_log.first];
            g_log.first = (g_log.first + 1) % RECORDS;
            g_log.count--;
            pthread_mutex_unlock(&g_log.lock);
            if (ok) {
                compact_counters(r.text);
                ok = write_line(file, &r, &used, &generation, build);
            }
            pthread_mutex_lock(&g_log.lock);
        }
        pthread_mutex_unlock(&g_log.lock);
        if (ok && dropped) {
            record_t r;
            clock_gettime(CLOCK_REALTIME, &r.at);
            snprintf(r.text, sizeof(r.text), "HL logger dropped=%u", dropped);
            ok = write_line(file, &r, &used, &generation, build);
        }
        if (ok && fflush(file)) ok = false;
        if (stopping) break;
    }
    fclose(file);
    return NULL;
}

void log_close(void) {
    pthread_mutex_lock(&g_pending_lock);
    g_sink = NULL;
    g_head = g_tail = 0;
    pthread_mutex_unlock(&g_pending_lock);
    pthread_mutex_lock(&g_log.lock);
    bool active = g_log.active;
    flush_input_locked(true);
    flush_frames_locked();
    g_log.stopping = true;
    pthread_cond_signal(&g_log.wake);
    pthread_mutex_unlock(&g_log.lock);
    if (active) pthread_join(g_log.thread, NULL);
    pthread_mutex_lock(&g_log.lock);
    g_log.active = false;
    pthread_mutex_unlock(&g_log.lock);
}

void log_init(const char *path) {
    log_close();
    g_probe = false;
    g_enabled = true;
    pthread_mutex_lock(&g_pending_lock);
    g_main = pthread_self();
    pthread_mutex_unlock(&g_pending_lock);
    FILE *file = open_log(path);
    if (!file) return;
    pthread_mutex_lock(&g_log.lock);
    g_log.first = g_log.count = g_log.dropped = 0;
    g_log.first_frame = true;
    g_log.urgent = g_log.stopping = false;
    g_log.active = pthread_create(&g_log.thread, NULL, writer, file) == 0;
    if (!g_log.active) fclose(file);
    pthread_mutex_unlock(&g_log.lock);
}

void log_lab_metrics(bool enabled) {
    set_flag(&g_enabled, enabled, enabled ? "HL logger enabled=1" : "HL logger enabled=0");
}

void log_set_sink(log_sink_t sink) {
    pthread_mutex_lock(&g_pending_lock);
    g_sink = sink;
    pthread_mutex_unlock(&g_pending_lock);
}

void log_msg(const char *fmt, ...) {
    char line[LINE_LEN];
    bool chiaki = starts(fmt, "chiaki: [%c] ");
    bool lab = starts(fmt, "HL ");
    if (!lab && !chiaki) {
        if (!g_enabled) return;
        if (starts(fmt, "session: started with ")) {
            enqueue("session: started with LAN", false);
            return;
        }
        if (starts(fmt, "session: PSN session started")) {
            enqueue("session: PSN session started", false);
            return;
        }
        if (starts(fmt, "session: stopped with ")) {
            enqueue("session: stopped with console", false);
            return;
        }
        if (starts(fmt, "config: loaded ")) {
            enqueue("config: loaded", false);
            return;
        }
        if (starts(fmt, "config: no file ")) {
            enqueue("config: using defaults", false);
            return;
        }
        if (starts(fmt, "backend: SDL ")) {
            enqueue("backend: SDL", false);
            return;
        }
        if (!(starts(fmt, "stats: ") || starts(fmt, "UI created (") || starts(fmt, "Hotaru Lab X2 ") ||
              starts(fmt, "indev ready") || !strcmp(fmt, "gamepad grabbed") ||
              starts(fmt, "stream: socket receive buffer ") || starts(fmt, "media: feeder thread failed") ||
              !strcmp(fmt, "exiting")))
            return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(line) || strpbrk(line, "\r\n")) return;
    const char *text = line;
    if (chiaki) {
        if (starts(line, "chiaki: [E] ")) {
            enqueue("chiaki: error", true);
            return;
        }
        if (!starts(line, "chiaki: [I] HL ")) return;
        text += strlen("chiaki: [I] ");
    }
    if (lab || chiaki) {
        if (strlen(text) > 512 || !numeric(text + 3)) return;
        if (!g_enabled && !(starts(text, "HL build ") || starts(text, "HL route ") || starts(text, "HL connection ")))
            return;
    }
    enqueue(text, starts(text, "HL build "));
}

void log_event(log_level_t level, const char *tag, const char *fmt, ...) {
    char msg[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    for (char *p = msg; *p; p++)
        if (*p == '#') *p = ' ';
    if (level == LOG_ERR) {
        char error[48];
        const char *safe_tag = strlen(tag) <= 15 && !tag[strspn(tag, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_")] ? tag : "APP";
        snprintf(error, sizeof(error), "ui: [%s] error", safe_tag);
        enqueue(error, true);
    }
    pthread_mutex_lock(&g_pending_lock);
    log_sink_t sink = g_sink;
    if (!sink || pthread_equal(pthread_self(), g_main)) {
        pthread_mutex_unlock(&g_pending_lock);
        if (sink) sink(level, tag, msg);
        return;
    }
    if (g_tail - g_head == PENDING) g_head++;
    unsigned i = g_tail++ % PENDING;
    g_pending[i].level = level;
    snprintf(g_pending[i].tag, sizeof(g_pending[i].tag), "%s", tag);
    snprintf(g_pending[i].msg, sizeof(g_pending[i].msg), "%s", msg);
    pthread_mutex_unlock(&g_pending_lock);
}

void log_pump(void) {
    for (;;) {
        pthread_mutex_lock(&g_pending_lock);
        if (g_head == g_tail) {
            pthread_mutex_unlock(&g_pending_lock);
            return;
        }
        unsigned i = g_head++ % PENDING;
        log_sink_t sink = g_sink;
        log_level_t level = g_pending[i].level;
        char tag[16], msg[128];
        memcpy(tag, g_pending[i].tag, sizeof(tag));
        memcpy(msg, g_pending[i].msg, sizeof(msg));
        pthread_mutex_unlock(&g_pending_lock);
        if (sink) sink(level, tag, msg);
    }
}

void log_set_probe(bool on) { set_flag(&g_probe, on, on ? "probe: mode on" : "probe: mode off"); }

bool log_probe_on(void) { return g_probe; }

void log_probe(const char *fmt, ...) {
    if (!g_probe || !g_enabled) return;
    if (starts(fmt, "sdl: key ") || starts(fmt, "pad: key ")) count_input(KEY_EVENT);
    else if (starts(fmt, "pad: abs ")) count_input(AXIS_EVENT);
    else if (starts(fmt, "sdl: pointer ")) count_input(POINTER_EVENT);
}
