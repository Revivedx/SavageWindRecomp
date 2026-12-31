// The pipelines the pre-warm leaves to the game because a driver crashed making them (exec.c pso_warm_one). Setup has
// had such a list since #1307 (precompile.c, vk_precompile_skip.bin), but the pre-warm that follows it, and the one of
// every start, never looked at it: what setup had just left out was made a moment later, and a crash there named no
// shader and was met again at the next start (#1766).
//
// cache/vk_prewarm_left.bin, only ever appended to: the crash handler writes in it with plain open and write.
// tests/test_pipe_left.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    PIPE_LEFT_CRASH = 1,  // the driver crashed in it during a pre-warm
    PIPE_LEFT_SETUP = 2,  // setup leaves its shader out
    PIPE_LEFT_DONE = 3,   // a pre-warm reached its end after a crash: the count of crashes in a row starts again
};
#define PIPE_LEFT_CRASHES_MAX 3  // pre-warms in a row stopped by the driver: the pre-warm itself is left out (as setup)

// key: the GPU, its driver and the shader translator: another one starts with nothing left out. id: the translations
// (vertex and fragment, or compute and 0). One of them alone: every pipeline with that shader.
typedef struct { uint64_t key, id[2]; uint32_t kind, zero; } PipeLeft;

static inline bool pipe_left_match(const PipeLeft *l, uint64_t id0, uint64_t id1) {
    if (l->kind != PIPE_LEFT_CRASH && l->kind != PIPE_LEFT_SETUP) return false;
    if (!l->id[0] && !l->id[1]) return false;
    return (!l->id[0] || l->id[0] == id0) && (!l->id[1] || l->id[1] == id1);
}

static inline bool pipe_left_has(const PipeLeft *l, int n, uint64_t id0, uint64_t id1) {
    for (int i = 0; i < n; i++)
        if (pipe_left_match(&l[i], id0, id1)) return true;
    return false;
}

// Crashes since the last pre-warm that reached its end
static inline int pipe_left_in_a_row(const PipeLeft *l, int n) {
    int k = 0;
    for (int i = 0; i < n; i++)
        if (l[i].kind == PIPE_LEFT_CRASH) k++;
        else if (l[i].kind == PIPE_LEFT_DONE) k = 0;
    return k;
}

// The records of this key kept, in their order. A file cut short in its last record has the ones before it.
static inline int pipe_left_keep(PipeLeft *l, int n, uint64_t key) {
    int k = 0;
    for (int i = 0; i < n; i++)
        if (l[i].key == key && l[i].kind >= PIPE_LEFT_CRASH && l[i].kind <= PIPE_LEFT_DONE) l[k++] = l[i];
    return k;
}
