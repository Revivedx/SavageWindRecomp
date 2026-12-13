// The pipeline cache's gate (device.c, g_vk.cache_lock: Intel's Windows driver, #1502): everything that makes pipelines
// on the device goes in shared, the cache's copy (vkGetPipelineCacheData) goes in alone. Not a pthread_rwlock: the copy
// needs a wait that ends (a compile the driver never gives back, precompile.c pipe_watch, must not hang setup or the
// way out), and a choice between holding the next compiles back meanwhile or not. tests/test_cache_gate.c.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <time.h>

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t cv;
    int users;    // compiles inside
    int hold;     // copies waiting that hold the next compiles back
    bool copying;
} CacheGate;
#define CACHE_GATE_INIT {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, false}

// (not again on a thread already inside: a copy that holds compiles back would wait for it until its time is up)
static inline void cache_gate_enter(CacheGate *g) {
    pthread_mutex_lock(&g->m);
    while (g->copying || g->hold) pthread_cond_wait(&g->cv, &g->m);
    g->users++;
    pthread_mutex_unlock(&g->m);
}

static inline void cache_gate_leave(CacheGate *g) {
    pthread_mutex_lock(&g->m);
    if (!--g->users) pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->m);
}

// Alone inside, within ms (true: cache_gate_copied ends it; false: the time is up, nothing to end). hold: no compile
// starts while this waits, so it waits for the ones inside now only; else it waits for a moment without any.
static inline bool cache_gate_copy(CacheGate *g, int ms, bool hold) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
    pthread_mutex_lock(&g->m);
    if (hold) g->hold++;
    bool late = false;
    while ((g->users || g->copying) && !late) late = pthread_cond_timedwait(&g->cv, &g->m, &ts) != 0;
    bool in = !g->users && !g->copying;
    if (in) g->copying = true;
    if (hold) g->hold--;
    if (!in) pthread_cond_broadcast(&g->cv);  // (the compiles held back go on)
    pthread_mutex_unlock(&g->m);
    return in;
}

static inline void cache_gate_copied(CacheGate *g) {
    pthread_mutex_lock(&g->m);
    g->copying = false;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->m);
}
