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

static int fail_start, fail_compile, cached, attempts, joins, runs, saves;
static int stops, windows, hidden_windows, no_display, going;  // (going: how many more looks find the pre-warm at work)
static bool apart;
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
static int plat_exit_status;
void ui_window_init(void) { windows++; }
bool ui_window_init_cli(void) { hidden_windows++; return !no_display; }
bool shader_apart_process(void) { return apart; }
void vk_pso_prewarm_stop(void) { stops++; }
bool vk_pso_prewarm_running(void) { return going > 0 && going--; }
void vk_pipeline_cache_save(void) { assert(!going); saves++; }  // (what it built is kept only once it is done)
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
static void set(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    value ? setenv(name, value, 1) : unsetenv(name);
#endif
}
static int run(bool if_needed) {
    stops = attempts = joins = runs = saves = windows = hidden_windows = 0;
    plat_exit_status = -1;
    going = 3;  // (the pre-warm that the device begins)
    return precompile_shaders(".", if_needed);
}

int main(void) {
    cached = 1;
    assert(run(true) == 0);
    assert(!attempts && !joins && !runs && !saves && windows == 1 && going == 3 && stops == 1);  // (the pre-warm stopped before the exit)
    // After a crash in the last run's pre-warm, up to date or not, this one's gets to its end there (#1766)
    apart = true;
    assert(run(true) == 0);
    assert(!attempts && !runs && saves == 1 && !going && !stops);
    apart = false;
    cached = 0;
    for (fail_start = 0; fail_start <= 1; fail_start++) {
        for (fail_compile = 0; fail_compile <= 1; fail_compile++) {
            assert(run(false) == fail_compile);
            assert(attempts == 1 && runs == 1 && joins == !fail_start && saves == 1 && !going);
#if defined(_WIN32) || defined(__linux__)
            assert(plat_exit_status == fail_compile);  // (the end goes through plat_terminate)
#endif
        }
    }
    // --prepare's process: a hidden window, and without a display nothing is made
    fail_start = fail_compile = 0;
    set("SAVAGEWIND_PREPARE_PROGRESS", "progress");
    assert(run(false) == 0 && runs == 1 && saves == 1 && hidden_windows == 1 && !windows);
    no_display = 1;
    assert(run(false) == 1 && !runs && !saves && !attempts);
    set("SAVAGEWIND_PREPARE_PROGRESS", NULL);
    // no pipelines wanted: no window, and no pre-warm to wait for
    set("SAVAGEWIND_PRECOMPILE_NO_PIPELINES", "1");
    assert(run(false) == 0 && runs == 1 && !saves && !windows && !hidden_windows);
    return 0;
}
'''


def main():
    src = (ROOT / 'runtime/main.c').read_text(encoding='utf-8')
    start = src.index('bool ui_window_init_cli(void);')
    end = src.index('\n}', src.index('static int precompile_shaders(')) + 2
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'progress.c'
        exe = path.with_suffix('.exe' if os.name == 'nt' else '')
        path.write_text(STUBS + src[start:end] + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-I', ROOT / 'runtime', path, '-pthread', '-o', exe], check=True)
        env = os.environ.copy()
        for name in ('SAVAGEWIND_PRECOMPILE_NO_PIPELINES', 'SAVAGEWIND_PREPARE_PROGRESS'):
            env.pop(name, None)
        subprocess.run([exe], env=env, check=True, timeout=10)
    print('PASS: CLI precompile progress, thread start failure, warm cache, a crashed pre-warm finished, and the process of --prepare')


if __name__ == '__main__':
    main()
