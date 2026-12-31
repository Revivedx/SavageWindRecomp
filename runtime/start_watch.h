// Where a start's time goes, for a player's log: from Play (or the start into the game) to the title screen, or the
// loading screen of a start straight into the world. A line for each step and for every 5 seconds without its end, each
// with what the start did since the line before; the window's focus with its time; one summary at the end; and, with no
// title screen after START_WATCH_LATE_S, what each of the game's threads waits for, once (#1991).
// Over once the title screen is up: from then on each call is one relaxed load.
#pragma once
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

extern atomic_bool g_start_watch;  // a start is being watched
static inline bool start_watch_on(void) { return atomic_load_explicit(&g_start_watch, memory_order_relaxed); }

void start_watch_begin(void);             // main thread, before each boot
double start_watch_s(void);               // seconds since then
void start_watch_step(const char *what);  // any thread

// Any thread: how long one of these took. The reads of the game's files (romfs_image.c) come by themselves.
enum { START_READ, START_PRESENT, START_PICTURE, START_WATCH_KINDS };
void start_watch_add(int kind, uint64_t ns, uint64_t bytes);
static inline void start_watch_took(int kind, uint64_t ns) { if (start_watch_on()) start_watch_add(kind, ns, 0); }

void start_watch_frame(bool title, bool loading);  // each of the game's presents
bool start_watch_tick(void);                       // the window loop, every turn: true once, when the title screen is late
