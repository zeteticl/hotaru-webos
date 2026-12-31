/* platform/proc_stats.h - private process samples shared by live and benchmark telemetry. */
#pragma once
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* resident memory and CPU time from /proc (the TV); -1 where there is none (macOS) */
static inline long proc_rss_kb(void) {
    long pages = -1, rss = -1;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    if (fscanf(f, "%ld %ld", &pages, &rss) != 2) rss = -1;
    fclose(f);
    return rss < 0 ? -1 : rss * (sysconf(_SC_PAGESIZE) / 1024);
}

static inline long proc_cpu_ticks(int *threads) {
    if (threads) *threads = -1;
    char buf[1024];
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *p = strrchr(buf, ')'); /* the command name may hold spaces */
    unsigned long ut = 0, st = 0;
    int count = -1;
    if (!p ||
        sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu %*d %*d %*d %*d %d", &ut, &st, &count) < 2)
        return -1;
    if (threads && count > 0) *threads = count;
    return (long)(ut + st);
}

static inline int proc_zone_mc(void) {
    int zone = -1;
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (f) {
        if (fscanf(f, "%d", &zone) != 1 || zone < 1000 || zone > 160000) zone = -1;
        fclose(f);
    }
    return zone;
}
