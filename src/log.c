/* log.c - UI events stay on the main thread. One worker owns the telemetry file. */
#include "log.h"

#include <errno.h>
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
#define RECORDS  256
#define LINE_LEN 544
#ifndef LAB_LOG_LIMIT
#define LAB_LOG_LIMIT (2u * 1024u * 1024u)
#endif

typedef struct {
    struct timespec at;
    char text[LINE_LEN];
} record_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t thread;
    bool active, urgent, stopping;
    unsigned first, count, dropped;
    record_t ring[RECORDS];
} g_log = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
static atomic_bool g_probe, g_enabled = true;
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
    static const char *groups[] = { "build ",      "cc ",      "sources ", "audio ",   "quality ",
                                    "reorder ",    "output ",  "profile ", "frames ",  "recovery ",
                                    "route ",      "decoder ", "logger ",  "display ", "session ",
                                    "connection ", "touch ",   "evdev ",   NULL };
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
static void enqueue(const char *text, bool urgent) {
    pthread_mutex_lock(&g_log.lock);
    if (!g_log.active || g_log.stopping) goto done;
    if (g_log.count == RECORDS) {
        g_log.dropped++;
        if (!urgent) goto done;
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
done:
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
            if (ok) ok = write_line(file, &r, &used, &generation, build);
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
    g_log.urgent = g_log.stopping = false;
    g_log.active = pthread_create(&g_log.thread, NULL, writer, file) == 0;
    if (!g_log.active) fclose(file);
    pthread_mutex_unlock(&g_log.lock);
}

void log_lab_metrics(bool enabled) {
    if (atomic_exchange(&g_enabled, enabled) != enabled)
        enqueue(enabled ? "HL logger enabled=1" : "HL logger enabled=0", true);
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
        if (starts(fmt, "gamepad ") && strstr(fmt, "grabbed")) {
            enqueue("gamepad grabbed", false);
            return;
        }
        if (!(starts(fmt, "stats: ") || starts(fmt, "UI created (") || starts(fmt, "Hotaru Lab X2 ") ||
              starts(fmt, "indev ready") || starts(fmt, "stream: socket receive buffer ") ||
              starts(fmt, "media: feeder thread failed") || !strcmp(fmt, "exiting")))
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

void log_set_probe(bool on) {
    if (atomic_exchange(&g_probe, on) != on && g_enabled) enqueue(on ? "probe: mode on" : "probe: mode off", false);
}

bool log_probe_on(void) { return g_probe; }

void log_probe(const char *fmt, ...) {
    if (!g_probe || !g_enabled) return;
    if (starts(fmt, "sdl: key ") || starts(fmt, "pad: key ")) enqueue("probe: key event", false);
    else if (starts(fmt, "pad: abs ")) enqueue("probe: axis event", false);
    else if (starts(fmt, "sdl: pointer ")) enqueue("probe: pointer event", false);
    else if (starts(fmt, "frame: ") && !strstr(fmt, "%s")) {
        char line[LINE_LEN] = "probe: ";
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(line + 7, sizeof(line) - 7, fmt, ap);
        va_end(ap);
        if (n > 0 && (size_t)n < sizeof(line) - 7 && !strpbrk(line, "\r\n")) enqueue(line, false);
    }
}
