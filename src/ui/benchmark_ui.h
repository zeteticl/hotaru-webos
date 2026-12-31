/* ui/benchmark_ui.h - Lab benchmark view. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <SDL.h>
void ui_bench_lifecycle(const SDL_Event *event);
void ui_bench_open(void);
bool ui_bench_visible(void);
void ui_bench_tick(void);
void ui_bench_back(void);
void ui_bench_key(uint32_t key);
void ui_bench_tap(int x, int y); /* absolute screen coordinates */
