/* ui/benchmark_ui.h - Lab benchmark view. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <SDL.h>
void ui_bench_lifecycle(const SDL_Event *event);
void ui_bench_open(void);
bool ui_bench_visible(void);
void ui_bench_tick(void);
/* Test cancellation needs a continuous hold. The SDL router supplies both edges,
 * including releases that ordinary one-shot keypad navigation does not use. */
bool ui_bench_remote_back(bool down, bool repeat);
typedef enum { BENCH_CONTACT_DOWN, BENCH_CONTACT_MOVE, BENCH_CONTACT_UP, BENCH_CONTACT_CANCEL } bench_contact_t;
void ui_bench_contact(bench_contact_t event, int x, int y);
void ui_bench_back(void);
void ui_bench_key(uint32_t key);
void ui_bench_tap(int x, int y); /* absolute screen coordinates */
