/* Run in an empty temporary directory. Build with src/log.c, -pthread and -DLAB_LOG_LIMIT=2048. */
#include "log.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static char data[8192];

static void read_log(const char *path) {
    FILE *f = fopen(path, "rb");
    assert(f);
    size_t n = fread(data, 1, sizeof(data) - 1, f);
    assert(n && !ferror(f) && feof(f) && data[n - 1] == '\n');
    data[n] = 0;
    fclose(f);
}

static void frame(unsigned draws, double peak, int cpu, int rss) {
    log_frame_sample(5000, draws, 10000, 10000, 1000, 100, peak, rss, cpu);
}

int main(void) {
    log_init("input.log");
    log_set_probe(true);
    for (int i = 0; i < 5000; ++i) {
        log_probe("pad: abs %d", i);
        log_probe("sdl: pointer %d", i);
        log_probe("pad: key private");
    }
    log_lab_metrics(false);
    log_probe("sdl: key ignored");
    log_frame_sample(5000, 23, 200, 200, 10, 100, 99, 142, 125);
    log_lab_metrics(true);
    log_probe("sdl: key private");
    log_close();
    read_log("input.log");
    assert(!strstr(data, "private") && !strstr(data, "ignored") && !strstr(data, "frame:"));
    assert(!strstr(data, "dropped=") && strlen(data) < 400);
    assert(strstr(data, "probe: events key=5000 axis=5000 pointer=5000"));
    assert(strstr(data, "probe: events key=1 axis=0 pointer=0"));
    printf("PASS input burst, toggle and shutdown flush (%zu bytes)\n", strlen(data));

    log_init("idle.log");
    log_set_probe(true);
    frame(1, 6, 2, 53);
    for (int i = 0; i < 6; i++) frame(1, i + 1, 2, 53);
    frame(1, 5, 1, 53);
    frame(1, 42, 3, 53);
    frame(16, 5, 3, 53);
    frame(1, 2, 28, 53);
    frame(1, 4, 1, 54);
    frame(1, 4, -1, 54);
    log_set_probe(false);
    frame(2, 53, 14, 55);
    log_close();
    read_log("idle.log");
    int n = 0;
    for (char *p = data; (p = strstr(p, "probe: frame:")); p++) ++n;
    assert(n == 8 && strstr(data, "span 30000 ms") && strstr(data, "42.0 ms max") && strstr(data, "3.2 drawn/s") &&
           strstr(data, "cpu 28%") && strstr(data, "rss 54 MB") && strstr(data, "cpu -1%") &&
           !strstr(data, "rss 55 MB"));
    puts("PASS quiet intervals, slow draws, busy UI, CPU, RSS and unknown readings");

    log_init("sparse.log");
    log_msg("chiaki: [%c] %s", 'I', "HL audio id=9 packets=35 packet_old=0 packet_gap=0 missing=1 fec=0 fec_first=0");
    log_msg("HL cc fix=1 windows=12 different=0 clamped=0 failures=0 sent_lost=0 id=3 a_lost=0 b_lost=0");
    log_msg("HL reorder ms=1000 old=0 ahead=0 timeouts=0 late_returns=7 budget_ms=0");
    log_msg("HL frames ms=1000 missing=0 fec_ok=0 fec_fail=0 idr_sent=0 ref_failed=3");
    log_msg("HL sources video_miss=0 zero_fec=0 duplicate=0 late=0 multi=0 wrap=0 id=8");
    log_msg("HL quality mask=0 target=0 cpu=-1 foo=0");
    log_msg("HL audio id=12 missing=0 token=4221");
    log_msg("HL audio id=13 missing=0\nother");
    log_msg("HL audio id=14 missing=0 private");
    log_msg("HL audio id=15 missing=0 packet_gap=-1 other=0");
    log_event(LOG_ERR, "NET", "private");
    log_close();
    read_log("sparse.log");
    assert(strstr(data, "HL audio id=9 packets=35 missing=1 fec_first=0 sparse=1\n"));
    assert(strstr(data, "HL cc fix=1 windows=12 failures=0 sent_lost=0 id=3 a_lost=0 b_lost=0 sparse=1"));
    assert(strstr(data, "HL reorder ms=1000 timeouts=0 late_returns=7 budget_ms=0 sparse=1"));
    assert(strstr(data, "HL frames ms=1000 missing=0 ref_failed=3 sparse=1"));
    assert(strstr(data, "HL sources video_miss=0 duplicate=0 late=0 id=8 sparse=1"));
    assert(strstr(data, "HL quality mask=0 target=0 cpu=-1 foo=0") && strstr(data, "packet_gap=-1 other=0"));
    assert(!strstr(data, "private") && !strstr(data, "token") && !strstr(data, "id=12") && !strstr(data, "id=13") &&
           !strstr(data, "id=14") && strstr(data, "ui: [NET] error"));
    puts("PASS sparse counters, masks, unknown values and privacy");

    log_init("roll.log");
    log_msg("HL build variant=3 fix=1");
    for (int i = 0; i < 96; i++) log_msg("HL output seen=1 last_age_ms=1 video_reject=0 audio_reject=0 id=%d", i);
    log_close();
    read_log("roll.log");
    assert(strlen(data) <= 2048 && strstr(data, "HL logger generation=") && strstr(data, "HL build variant=3 fix=1") &&
           strstr(data, "id=95\n"));
    puts("PASS bounded file rollover with build and newest record");
    return 0;
}
