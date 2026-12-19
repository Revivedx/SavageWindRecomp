#!/usr/bin/env python3
"""Exercise the Vulkan first-use queues with controlled thread starts, without a GPU."""
import os
from pathlib import Path
import subprocess
import tempfile


FIXTURE = r'''
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "mask %d: %s\n", reject, #c); exit(1); } } while (0)
#define LOG(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
static struct { bool async_shaders; } g_settings;
static void prof_thread_name(const char *name) { (void)name; }
static int plat_cpu_count(void) { return 8; }  // four build workers
static void *translator(void *), *worker(void *);
static void *pipe_upgrader(void *p) { return p; }
typedef struct WarmPipe { int can_whole, queued; struct WarmPipe *up_next; } WarmPipe;
static WarmPipe *up_head, *up_tail;
static pthread_mutex_t up_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t up_cond = PTHREAD_COND_INITIALIZER;
static _Atomic int stat_whole_queued;

// Run only the consumers that started, on demand. Stop at an empty queue instead of sleeping.
static int reject, translators, workers, upgraders;
static int start(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    (void)t; (void)attr; (void)arg;
    int bit;
    if (fn == translator) bit = 1, translators++;
    else if (fn == worker) bit = 2 << workers++;
    else { CHECK(fn == pipe_upgrader); bit = 32; upgraders++; }
    return (reject & bit) ? EAGAIN : 0;
}
#define pthread_create start
#define pthread_cond_wait(c, m) do { pthread_mutex_unlock(m); return NULL; } while (0)
'''

CASES = r'''
static void build(void *arg) {
    CHECK(!pthread_mutex_trylock(&jobs_lock));
    pthread_mutex_unlock(&jobs_lock);
    ++*(int *)arg;
}
static void translate(void *arg) {
    CHECK(!pthread_mutex_trylock(&translate_lock));
    pthread_mutex_unlock(&translate_lock);
    run_job(build, arg);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    reject = atoi(argv[1]);
    bool sync = reject == 64;
    g_settings.async_shaders = !sync;
    int a = 0, b = 0;
    for (int i = 1; i <= 2; i++) {
        run_translate(translate, &a);
        run_job(build, &b);
        if (!sync && !(reject & 1)) {
            CHECK(tjobs_head && tjobs_head == tjobs_tail);
            translator(NULL);
        }
        CHECK(!tjobs_head && !tjobs_tail);
        if (!sync && (reject & 30) != 30) {
            CHECK(a == i - 1 && b == i - 1);
            CHECK(job_run_one());
            worker(NULL);
        }
        CHECK(a == i && b == i && !jobs_head && !jobs_tail);
    }
    CHECK(translators == !sync && workers == (sync ? 0 : 4));
    WarmPipe w = {0};
    whole_queue(&w);
    CHECK(!upgraders && !w.queued);
    w.can_whole = 1;
    whole_queue(&w);
    whole_queue(&w);
    CHECK(upgraders == 1 && !w.up_next);
    CHECK(w.queued == !(reject & 32) && stat_whole_queued == w.queued);
    CHECK(up_head == (w.queued ? &w : NULL) && up_tail == up_head);
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    src = (root / 'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
    queues = src[src.index('typedef struct Job {'):src.index('// ===', src.index('static void run_job('))]
    upgrade = src[src.index('\n}', src.index('static void whole_for(')) + 2:src.index('// The pipeline a Pipe')]
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'queues.c'
        exe = c.with_suffix('.exe' if os.name == 'nt' else '')
        c.write_text(FIXTURE + queues + upgrade + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-O1', c, '-o', exe, '-pthread'], check=True)
        env = {k: v for k, v in os.environ.items() if k.upper() not in
               ('SAVAGEWIND_SYNC_SHADERS', 'SAVAGEWIND_ASYNC_SHADERS')}
        for mask in range(65):
            subprocess.run([exe, str(mask)], check=True, timeout=5, env=env)
    print('PASS: 64 start masks and synchronous shaders')


if __name__ == '__main__':
    main()
