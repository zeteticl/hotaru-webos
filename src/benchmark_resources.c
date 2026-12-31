/* benchmark_resources.c - sample the Hotaru process during the measured part of each run. */
#include "benchmark.h"
#include "platform/proc_stats.h"
#include <SDL.h>

enum { SAMPLE_MS = 1000, ZONE_MS = 5000 };
typedef struct {
    Uint32 start, last, zone;
    long hz, first_cpu, last_cpu;
    unsigned samples;
    double rss_sum;
} resource_sample_t;
static resource_sample_t g_sample;

void bench_resources_begin(void) {
    Uint32 now = SDL_GetTicks();
    g_sample = (resource_sample_t){ .start = now, .last = now, .zone = now - ZONE_MS };
#ifdef HOTARU_HOST_TESTS
    /* The host advances a virtual clock. Use a deterministic fixture for the simulated results page. */
    g_sample.hz = 100;
#else
    g_sample.hz = sysconf(_SC_CLK_TCK);
    g_sample.first_cpu = g_sample.last_cpu = proc_cpu_ticks(NULL);
#endif
}

void bench_resources_tick(bench_row_t *row, bool final) {
    Uint32 now = SDL_GetTicks();
    Uint32 dt = now - g_sample.last;
    if (!dt || (!final && dt < SAMPLE_MS)) return;
    Uint32 elapsed = now - g_sample.start;
#ifdef HOTARU_HOST_TESTS
    long cpu = (long)((uint64_t)elapsed * (row->core ? 35 : 27) / 1000);
    long rss = 86 * 1024;
#else
    long cpu = proc_cpu_ticks(NULL);
    long rss = proc_rss_kb();
    if (now - g_sample.zone >= ZONE_MS) {
        int zone = proc_zone_mc();
        if (zone > row->peak_zone_mc) row->peak_zone_mc = zone;
        g_sample.zone = now;
    }
#endif
    if (g_sample.hz > 0 && g_sample.first_cpu >= 0 && cpu >= g_sample.first_cpu) {
        double scale = 100000.0 / g_sample.hz;
        row->cpu_avg = (cpu - g_sample.first_cpu) * scale / elapsed;
        /* A short final fraction of a second can exaggerate a single clock tick. */
        if (dt >= SAMPLE_MS && g_sample.last_cpu >= 0 && cpu >= g_sample.last_cpu) {
            double pct = (cpu - g_sample.last_cpu) * scale / dt;
            if (pct > row->cpu_peak) row->cpu_peak = pct;
        }
    } else if (final) row->cpu_avg = -1;
    if (rss > 0 && (dt >= SAMPLE_MS || !g_sample.samples)) {
        double mib = rss / 1024.0;
        ++g_sample.samples;
        g_sample.rss_sum += mib;
        row->rss_avg_mib = g_sample.rss_sum / g_sample.samples;
        if (mib > row->rss_peak_mib) row->rss_peak_mib = mib;
    }
    g_sample.last = now;
    g_sample.last_cpu = cpu;
}
