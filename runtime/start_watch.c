#include "start_watch.h"

#include <pthread.h>
#include <string.h>

#include "platform.h"
#include "romfs_image.h"
#include "rt.h"

#define START_WATCH_LATE_S 20
#define START_WATCH_EVERY_S 5

typedef struct { uint64_t n, ns, longest, bytes; } Took;
atomic_bool g_start_watch;
static _Atomic uint64_t since;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Took all[START_WATCH_KINDS], part[START_WATCH_KINDS];  // (lock) since the start; since the last line
static double said;                                           // (lock) when that was
static atomic_bool presented, late;

static void took(Took *t, uint64_t ns, uint64_t bytes) {
    t->n++, t->ns += ns, t->bytes += bytes;
    if (ns > t->longest) t->longest = ns;
}

void start_watch_add(int kind, uint64_t ns, uint64_t bytes) {
    pthread_mutex_lock(&lock);
    took(&all[kind], ns, bytes), took(&part[kind], ns, bytes);
    pthread_mutex_unlock(&lock);
}

static void read_timed(uint64_t ns, uint64_t bytes) { start_watch_add(START_READ, ns, bytes); }

void start_watch_begin(void) {
    pthread_mutex_lock(&lock);
    memset(all, 0, sizeof all), memset(part, 0, sizeof part);
    said = 0;
    pthread_mutex_unlock(&lock);
    atomic_store(&presented, false), atomic_store(&late, false);
    atomic_store(&since, plat_now_ns());
    romfs_image_time(read_timed);
    atomic_store(&g_start_watch, true);
}

double start_watch_s(void) { return (plat_now_ns() - atomic_load(&since)) / 1e9; }

// (the reads' time is summed over the threads that read at the same time)
static void line(const char *what, double s, const Took *t) {
    LOG("[start] %.2f s: %s | %llu file reads, %llu MB, %.2f s, longest %.0f ms | %llu presents, %.2f s, longest %.0f ms | "
        "loading picture's graphics lock: %llu times, %.2f s, longest %.0f ms\n", s, what,
        (unsigned long long)t[START_READ].n, (unsigned long long)(t[START_READ].bytes >> 20), t[START_READ].ns / 1e9, t[START_READ].longest / 1e6,
        (unsigned long long)t[START_PRESENT].n, t[START_PRESENT].ns / 1e9, t[START_PRESENT].longest / 1e6,
        (unsigned long long)t[START_PICTURE].n, t[START_PICTURE].ns / 1e9, t[START_PICTURE].longest / 1e6);
}

void start_watch_step(const char *what) {
    if (!start_watch_on()) return;
    Took t[START_WATCH_KINDS];
    pthread_mutex_lock(&lock);
    memcpy(t, part, sizeof t), memset(part, 0, sizeof part);
    double s = said = start_watch_s();
    pthread_mutex_unlock(&lock);
    line(what, s, t);
}

void start_watch_frame(bool title, bool loading) {
    if (!start_watch_on()) return;
    if (!atomic_exchange(&presented, true)) start_watch_step("the game's first frame");
    if (!title && !loading) return;
    start_watch_step(title ? "title screen" : "loading screen");
    if (!atomic_exchange(&g_start_watch, false)) return;
    romfs_image_time(NULL);
    Took t[START_WATCH_KINDS];
    pthread_mutex_lock(&lock);
    memcpy(t, all, sizeof t);
    double s = said;
    pthread_mutex_unlock(&lock);
    line("the whole start", s, t);
}

bool start_watch_tick(void) {
    if (!start_watch_on()) return false;
    double s = start_watch_s();
    pthread_mutex_lock(&lock);
    bool quiet = s - said >= START_WATCH_EVERY_S;
    pthread_mutex_unlock(&lock);
    if (quiet) start_watch_step("still starting");
    return s >= START_WATCH_LATE_S && !atomic_exchange(&late, true);
}
