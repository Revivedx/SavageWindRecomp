#!/usr/bin/env python3
"""Run the Vulkan pre-warm queue with controlled worker starts, without a GPU."""
import os
from pathlib import Path
import subprocess
import tempfile


FIXTURE = r'''
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", #c); exit(1); } } while (0)

enum { N = 7 };
static int pso_recs[N], pso_nrecs = N;
static _Atomic int pso_next, pso_finished, pso_workers, pso_built, pso_found, pso_skipped;
static _Atomic int pso_cache_hits, pso_cache_misses, pso_cache_untold, pre_libs_found, pre_libs_missed, pre_libs_elsewhere;
static _Atomic uint64_t pso_miss_ns;
static const char *vk_cache_file_state(bool pre) { return pre ? "read" : "none"; }
static void vk_precompiled_answered(int answered, int asked) { (void)answered, (void)asked; }
static _Atomic bool pso_running;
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
static void pso_warm_one(int *rec) { (*rec)++; }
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
int main(void) {
    for (early = 0; early < 2; early++) {
        for (int test = 1; test <= 16; test++) {  // retry after all starts failed
            reject = test & 15;
            attempt = pending = detached = 0;
            for (int i = 0; i < N; i++) pso_recs[i] = 0;
            pso_start();
            CHECK(attempt == 4);
            while (pending) {
                CHECK(vk_pso_prewarm_running());
                worker(NULL);
                pending--;
            }
            CHECK(!vk_pso_prewarm_running());
            CHECK(atomic_load(&pso_workers) == 0);
            CHECK(detached == (15 ^ reject));
            CHECK(atomic_load(&pso_finished) == (reject == 15 ? 0 : N));
            for (int i = 0; i < N; i++) CHECK(pso_recs[i] == (reject != 15));
        }
    }
    puts("PASS: pre-warm completes with partial or failed worker starts and retries");
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    src = (root / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
    first = 'static void pso_worker_done(' if 'static void pso_worker_done(' in src else 'static void *pso_worker('
    worker = src[src.index(first):src.index('// ---- shader precompilation (precompile.c)')]
    start = src[src.index('static void pso_start(void) {'):src.index('static void pso_init(void) {')]
    status = src[src.index('bool vk_pso_prewarm_running(void) {'):].split('}', 1)[0] + '}'
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'warm.c'
        exe = c.with_suffix('.exe' if os.name == 'nt' else '')
        c.write_text(FIXTURE + worker + start + status + CHECK, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-O1', c, '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    main()
