#!/usr/bin/env python3
"""Run the Vulkan pre-warm queue with controlled worker starts, and after crashes of the driver in it, without a GPU."""
import os
from pathlib import Path
import subprocess
import tempfile


FIXTURE = r'''
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvn/vulkan/pipe_left.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", #c); exit(1); } } while (0)

enum { N = 7 };
typedef struct { uint64_t id[2]; int built; } PsoRec;
static PsoRec pso_recs[N];
static int pso_nrecs = N;
static _Atomic int pso_next, pso_finished, pso_workers, pso_built, pso_found, pso_skipped, pso_left;
static _Atomic int pso_cache_hits, pso_cache_misses, pso_cache_untold, pre_libs_found, pre_libs_missed, pre_libs_elsewhere;
static _Atomic uint64_t pso_miss_ns;
static int answers;
static const char *vk_cache_file_state(bool pre) { return pre ? "read" : "none"; }
static void vk_precompiled_answered(int answered, int asked) { (void)answered, (void)asked, answers++; }
static _Atomic bool pso_running, pso_stopped;
static void pso_read_shaders(void) {}
static void pso_shaders_used(void) {}
#define pthread_once_t int
#define PTHREAD_ONCE_INIT 0
#define pthread_once(o, fn) do { if (!*(o)) { *(o) = 1; (fn)(); } } while (0)
static uint64_t pso_t0, pso_mem0, pso_reads0, pso_reads0_ns;
static uint64_t plat_memory_free(void) { return 0; }
static void cache_pack_reads(uint64_t *n, uint64_t *ns) { *n = *ns = 0; }
static void pso_load(void) {}
static int plat_cpu_count(void) { return 8; }  // four attempts
static bool maxwell_translation_uncacheable(void) { return false; }
static void prof_thread_name(const char *name) { (void)name; }
void vk_pipeline_cache_wait(void) {}
// (the list of what crashed, vk_prewarm_left.bin: the real one, in the test's folder)
typedef struct { int version; } PsoHeader;
static void pso_header(PsoHeader *h) { h->version = 1; }
static struct { struct { uint32_t driverVersion; } props; } g_vk = {{7}};
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x100000001b3ull;
    return h;
}
static void vk_cache_path(char *out, size_t n, const char *name) { snprintf(out, n, "%s", name); }
static void (*rt_pipe_crash_note)(void);
static void pipe_at_note(void) {}
static bool apart;  // (setup's process of its own, on a driver whose compiler crashes)
__attribute__((unused)) static bool shader_apart_process(void) { return apart; }
#define LOG(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define SDL_GetTicksNS() 0
#define SDL_Delay(ms) ((void)0)
static char *no_env(const char *name) { (void)name; return NULL; }
#define getenv no_env

// A worker may finish before the next start, or only after the last one.
static int reject, attempt, early, pending, detached;
static void *(*worker)(void *);
static int launch(int *id, void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    CHECK(atomic_load(&pso_running));
    int n = attempt++;
    *id = 0;
    if (reject & (1 << n)) return EAGAIN;
    *id = n + 1;
    worker = fn;
    if (early) fn(arg);
    else pending++;
    return 0;
}
#define pthread_t int
#define pthread_create launch
#define pthread_detach(id) do { \
    CHECK((id) >= 1 && (id) <= 4); \
    CHECK(!(detached & (1 << ((id) - 1)))); \
    detached |= 1 << ((id) - 1); \
} while (0)
'''

CHECK = r'''
static void begin(int no_start) {
    reject = no_start, attempt = pending = detached = 0;
    for (int i = 0; i < N; i++) pso_recs[i] = (PsoRec){{100 + i, 200 + i}, 0};
    pso_start();
}
static void finish(void) {
    for (; pending; pending--) {
        CHECK(vk_pso_prewarm_running());
        worker(NULL);
    }
    CHECK(!vk_pso_prewarm_running());
}
static void crashed_in(int i) {  // (as the crash handler notes it)
    PipeLeft l = {pipe_left_key, {100 + i, 200 + i}, PIPE_LEFT_CRASH, 0};
    CHECK(pipe_left_write(&l));
}
static void built_but(int left) {  // all of them once, but the first `left`
    CHECK(attempt == 4 && atomic_load(&pso_finished) == N && atomic_load(&pso_left) == left);
    for (int i = 0; i < N; i++) CHECK(pso_recs[i].built == (i >= left));
}

int main(void) {
    for (early = 0; early < 2; early++) {
        for (int test = 1; test <= 16; test++) {  // retry after all starts failed
            begin(test & 15);
            CHECK(attempt == 4);
            finish();
            CHECK(atomic_load(&pso_workers) == 0);
            CHECK(detached == (15 ^ reject));
            CHECK(atomic_load(&pso_finished) == (reject == 15 ? 0 : N));
            for (int i = 0; i < N; i++) CHECK(pso_recs[i].built == (reject != 15));
        }
    }
    FILE *f = fopen(pipe_left_path, "rb");
    CHECK(!f);  // (no crash: nothing to note)

    // The driver crashed in the pre-warm, a start after another (#1766): what it crashed in is left out, and a pre-warm that
    // reaches its end starts the count again
    early = 0;
    crashed_in(0), crashed_in(1);
    begin(0), finish(), built_but(2);
    begin(0), finish(), built_but(2);
    CHECK(pipe_left_in_a_row(pipe_left, npipe_left) == 0);
    // three in a row: no pre-warm at all in the game, but setup's own process goes on, and the game has one again after it
    crashed_in(2), crashed_in(3), crashed_in(4);
    begin(0);
    CHECK(attempt == 0 && !vk_pso_prewarm_running());
    begin(0);
    CHECK(attempt == 0 && !vk_pso_prewarm_running());
    apart = true;
    begin(0), finish(), built_but(5);
    apart = false;
    begin(0), finish(), built_but(5);
    // another driver starts with nothing left out
    g_vk.props.driverVersion++;
    begin(0), finish(), built_but(0);
    // stopped by the exit: no crash is forgotten and the caches aren't judged; nothing starts again after it
    crashed_in(0), crashed_in(1);
    begin(0);
    int was = answers;
    vk_pso_prewarm_stop();
    CHECK(vk_pso_prewarm_running());  // (a worker that never ends: the stop gives up waiting)
    finish();
    CHECK(answers == was && atomic_load(&pso_finished) == 0);
    begin(0);
    CHECK(attempt == 0 && !vk_pso_prewarm_running());
    pso_stopped = false;
    begin(0);  // (the list as the file has it)
    CHECK(pipe_left_in_a_row(pipe_left, npipe_left) == 2);
    finish(), built_but(2);
    begin(0), finish();
    CHECK(answers == was + 2 && pipe_left_in_a_row(pipe_left, npipe_left) == 0);
    puts("PASS: pre-warm completes with partial or failed worker starts and retries, leaves out what the driver crashed in, and stops");
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    src = (root / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
    first = 'static void pso_worker_done(' if 'static void pso_worker_done(' in src else 'static void *pso_worker('
    worker = src[src.index(first):src.index('// ---- shader precompilation (precompile.c)')]
    start = src[src.index('static void pso_start(void) {'):src.index('static void pso_init(void) {')]
    left = src[src.index('static uint64_t pipe_left_key;'):src.index('static void pipe_at_note(void) {')]
    left += src[src.index('static bool pipe_left_load(void) {'):src.index('// precompile.c: a shader setup leaves out')]
    one = 'static void pso_warm_one(const PsoRec *r) {\n'  # (its first line: whether the record is left out)
    skip = src[src.index(one):].split('\n', 2)[1]
    assert 'pipe_left_has(' in skip, skip
    left += one.replace('const ', '') + skip + '\n    r->built++;\n}\n'
    status = src[src.index('bool vk_pso_prewarm_running(void) {'):].split('}', 1)[0] + '}\n'
    status += src[src.index('void vk_pso_prewarm_stop(void) {'):].split('\n}', 1)[0] + '\n}\n'
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'warm.c'
        exe = c.with_suffix('.exe' if os.name == 'nt' else '')
        c.write_text(FIXTURE + left + worker + start + status + CHECK, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-I', root / 'runtime', '-O1', c, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=10, cwd=tmp)


if __name__ == '__main__':
    main()
