#!/usr/bin/env python3
"""Submit real queue operations with and without a worker, without a renderer."""
import os
from pathlib import Path
import subprocess
import tempfile


SETUP = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define LOG(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#define SW_ZONE(name) ((void)0)
#define TL(...) ((void)0)
#define NVN(fn) static void fn(uint64_t *c)
#define A(i) c[i]
#define AP(i) ((void *)(uintptr_t)c[i])
static void prof_thread_name(const char *s) { (void)s; }
void control_prof_thread(const char *s) { (void)s; }
static void plat_thread_elevate(void) {}
static void kernel_sample_host_thread(void) {}
static void kernel_host_work_begin(void) {}
static void kernel_host_work_end(void) {}
static bool host_work(void) { return true; }
static uint64_t plat_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static uint64_t g_fs_submit;
static bool frame_split(void) { return false; }
static pthread_t caller, worker;
static int attempts, reject, threaded, syncs;
static uint64_t executed;
static int start(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    attempts++;
    if (reject) return EAGAIN;
    int err = pthread_create(t, attr, fn, arg);
    assert(!err);
    worker = *t;
    return err;
}
#define pthread_create start
static void backend_execute(uint64_t handle) {
    assert((pthread_equal(pthread_self(), caller) == 0) == threaded);
    assert(handle == executed + 1);
    executed++;
}
static void renderer_sync(void) { syncs++; }
'''

BACKEND = r'''
// (Link's position with each list, objects.c exec_link: no game here, so there is none)
static float exec_link_pos[3];
static bool exec_has_link;
static bool link_now(float *pos) { (void)pos; return false; }
static void qop_run(const QOp *o) {
    (void)exec_has_link;
    assert(o->op == QOP_EXEC);
    backend_execute(o->a);
}
static void replay_note(const QOp *o) { (void)o; }
'''

CASES = r'''
int main(int argc, char **argv) {
    assert(argc == 3);
    reject = atoi(argv[1]);
    int enabled = atoi(argv[2]);
    threaded = enabled && !reject;
    caller = pthread_self();
    uint64_t list[2] = {1, 2}, args[3] = {0, 2, (uintptr_t)list};
    nvn_queue_idle();
    nvnQueueFinish(args);
    assert(!attempts);
    nvnQueueSubmitCommands(args);
    // Check before waiting. A broken worker start must not leave the test hanging on the first fence.
    if (!threaded && (g_q_put || executed != 2)) return 1;
    nvnQueueFlush(args);
    nvnQueueFinish(args);
    assert(executed == 2 && syncs == 2);
    for (int i = 0; i < QCAP / 2 + 1; i++) {
        list[0] += 2;
        list[1] += 2;
        nvnQueueSubmitCommands(args);
    }
    nvn_queue_idle();
    assert(executed == QCAP + 4);
    assert(g_fs_submit == 0);  // The harness disables frame split logging.
    assert(g_q_done == g_q_put && g_q_put == (threaded ? executed : 0));
    assert(attempts == enabled && q_started == threaded);
    if (threaded) assert(g_q_ahead == (getenv("SAVAGEWIND_QUEUE_AHEAD") ? 3 : 1));
    nvn_queue_stop();
    if (threaded) assert(!pthread_join(worker, NULL));
    return 0;
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    src = (root / 'runtime/nvn/objects.c').read_text(encoding='utf-8')
    state = src[src.index('enum { QOP_EXEC'):src.index('// SAVAGEWIND_FRAME_LOG=2:')]
    queue = src[src.index('static void *queue_thread('):src.index('static pthread_mutex_t g_sync_lock')]
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'queue.c'
        exe = c.with_suffix('.exe' if os.name == 'nt' else '')
        c.write_text(SETUP + state + BACKEND + queue + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                        c, '-o', exe, '-pthread'], check=True)
        for setting in (None, '1', '0'):
            env = os.environ.copy()
            for key in ('SAVAGEWIND_ASYNC_EXEC', 'SAVAGEWIND_QUEUE_AHEAD'):
                env.pop(key, None)
            if setting is not None:
                env.update(SAVAGEWIND_ASYNC_EXEC=setting, SAVAGEWIND_QUEUE_AHEAD='3')
            for reject in ('0', '1'):
                subprocess.run([exe, reject, setting or '1'], check=True, timeout=10, env=env)
    print('PASS: NVN queue startup, synchronous fallback, ordered execution and shutdown')


if __name__ == '__main__':
    main()
