#!/usr/bin/env python3
"""Check both Vulkan present thread paths with controlled creation failures, without a GPU."""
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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LOG(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
static struct { int queue, present_queue; } g_vk;
static _Atomic int pres_threads;
static int attempts, reject;
static void *present_thread(void *arg) { return arg; }
static int start(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    (void)t;
    assert(!attr && fn == present_thread && !arg);
    assert(pres_threads == 1);  // already counted for the exit handler
    assert(attempts < 2);
    return reject & (1 << attempts++) ? EAGAIN : 0;
}
#define pthread_create start
'''

CASES = r'''
int main(int argc, char **argv) {
    assert(argc == 4);
    g_vk.present_queue = atoi(argv[1]);
    reject = atoi(argv[2]);
    bool disabled = atoi(argv[3]);
    int second = g_vk.present_queue && !disabled;
    bool threaded = second && !(reject & 1);
    for (int i = 0; i < 2; i++) assert(present_threaded() == threaded);
    assert(attempts == second && pres_threads == threaded);
    if (!threaded) {
        bool paced = !disabled && !(reject & (1 << second));
        for (int i = 0; i < 2; i++) assert(fg_pacer() == paced);
        assert(attempts == second + !disabled && pres_threads == paced);
    }
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    src = (root / 'runtime/nvn/vulkan/device.c').read_text(encoding='utf-8')
    code = src[src.index('// The present thread, made by'):src.index('// (exit) stop the present thread')]
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'present.c'
        exe = c.with_suffix('.exe' if os.name == 'nt' else '')
        c.write_text(SETUP + code + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-O1', c, '-o', exe, '-pthread'], check=True)
        for second in (0, 1):
            for reject, disabled in [(0, 0), (1, 0), (3, 0), (0, 1)]:
                env = dict(os.environ, SAVAGEWIND_VK_PRESENT_THREAD=str(1 - disabled),
                           SAVAGEWIND_VK_FG_PACER=str(1 - disabled))
                subprocess.run([exe, str(second), str(reject), str(disabled)], check=True, timeout=5, env=env)
    print('PASS: present thread and frame generation pacer')


if __name__ == '__main__':
    main()
