#!/usr/bin/env python3
"""Test the command-line precompile progress thread without a GPU or game files."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STUBS = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn/precompile.h"

int plat_exit_status;
static int fail_start, fail_compile, cached, attempts, joins, runs, saves, stops;
static void *precompile_progress(void *arg) { return arg; }
static int start(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    attempts++;
    if (fail_start) {
        memset(t, 0, sizeof *t);
        return EAGAIN;
    }
    int rc = pthread_create(t, attr, fn, arg);
    assert(!rc);
    return rc;
}
static int join(pthread_t t, void **result) {
    assert(!fail_start && runs == 1);
    joins++;
    return pthread_join(t, result);
}
#define pthread_create start
#define pthread_join join
void ui_window_init(void) {}
bool vk_pso_prewarm_running(void) { return false; }
void vk_pso_prewarm_stop(void) { stops++; }
void vk_pipeline_cache_save(void) { saves++; }
static uint64_t plat_now_ns(void) { return 0; }
static void SDL_Delay(int ms) { (void)ms; }
int shader_precompile_status(int *count, char *date, int n) {
    (void)count; (void)date; (void)n;
    return cached;
}
bool shader_precompile_run(ShaderPrecompile *p, const char *path) {
    (void)p; (void)path;
    runs++;
    return !fail_compile;
}
'''
CASES = r'''
int main(void) {
    cached = 1;
    assert(precompile_shaders(".", true) == 0);
    assert(!attempts && !joins && !runs && !saves && stops == 1);
    cached = 0;
    for (fail_start = 0; fail_start <= 1; fail_start++) {
        for (fail_compile = 0; fail_compile <= 1; fail_compile++) {
            attempts = joins = runs = saves = 0;
            plat_exit_status = -1;
            assert(precompile_shaders(".", false) == fail_compile);
            assert(attempts == 1 && runs == 1 && joins == !fail_start && saves == 1);
#if defined(_WIN32) || defined(__linux__)
            assert(plat_exit_status == fail_compile);
#endif
        }
    }
    return 0;
}
'''


def main():
    src = (ROOT / 'runtime/main.c').read_text(encoding='utf-8')
    start = src.index('static int precompile_shaders(')
    end = src.index('\n}', start) + 2
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'progress.c'
        exe = path.with_suffix('.exe' if os.name == 'nt' else '')
        path.write_text(STUBS + src[start:end] + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-I', ROOT / 'runtime', path, '-pthread', '-o', exe], check=True)
        env = os.environ.copy()
        env.pop('SAVAGEWIND_PRECOMPILE_NO_PIPELINES', None)
        subprocess.run([exe], env=env, check=True, timeout=10)
    print('PASS: CLI precompile progress, thread start failure and warm cache')


if __name__ == '__main__':
    main()
