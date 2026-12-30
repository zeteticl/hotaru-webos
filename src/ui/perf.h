/* ui/perf.h - Stream Health overlay. */
#pragma once
#include <stdbool.h>

/* Main thread only. Return true if the display must keep refreshing over the video. */
bool ui_perf_tick(bool streaming);
