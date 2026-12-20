#!/usr/bin/env python3
"""Exercise the perfmon frame counters with a synthetic clock and no GPU."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PRELUDE = r'''
#include <assert.h>
#include <pthread.h>
#include "perfmon.h"
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t now = 1;
static uint64_t plat_now_ns(void) { return now; }
'''

CASES = r'''
static void frames(int n, int ms) {
    for (int i = 0; i < n; i++) {
        now += ms * 1000000ull;
        perfmon_frame();
    }
}

int main(void) {
    PerfStats s = {0};
    perfmon_frame();
    frames_summary(&s);
    assert(!s.fps && !s.frame_ms[0] && !s.frame_ms[PERF_HISTORY - 1]);
    frames(40, 10);
    frames(120, 5);
    frames_summary(&s);
    assert(s.fps == 160 && s.frame_ms_avg == 6.25f && s.frame_ms_max == 10);
    for (int i = 0; i < PERF_HISTORY; i++) assert(s.frame_ms[i] == 5);

    frames(1100, 3);  // wrap the history more than once
    frames(1, 40);
    perfmon_generated_frame();
    frames(200, 5);
    frames_summary(&s);
    assert(s.frame_ms_max == 40 && s.fps_generated == 1);  // exactly one second old
    now += 1000000ull;
    frames_summary(&s);
    assert(s.fps == 200 && s.frame_ms_max == 5 && s.fps_generated == 0);

    frames(1, 11);  // 12 ms including the 1 ms since the last present
    frames(1, 8);
    frames_summary(&s);
    assert(s.frame_ms[0] == 5 && s.frame_ms[PERF_HISTORY - 2] == 12 && s.frame_ms[PERF_HISTORY - 1] == 8);
    frames(60, 20);
    frames_summary(&s);
    assert(s.fps == 50 && s.frame_ms_max == 20);
    frames(72, 16);
    frames_summary(&s);
    assert(s.fps == 62.5f && s.frame_ms_avg == 16 && s.frame_ms_max == 16);
    now += 1000000001ull;
    frames_summary(&s);
    assert(s.fps == 0 && s.frame_ms_avg == 0 && s.frame_ms_max == 0);
    return 0;
}
'''


def main():
    src = (ROOT / 'runtime/perfmon.c').read_text(encoding='utf-8')
    start = src.index('// ------------------------------------------------------------------ frames')
    end = src.index('// ------------------------------------------------------------------ CPU name', start)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'frames.c'
        exe = path.with_suffix('.exe' if os.name == 'nt' else '')
        path.write_text(PRELUDE + src[start:end] + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-I', ROOT / 'runtime', path, '-pthread', '-o', exe], check=True)
        subprocess.run([exe], check=True, timeout=10)
    print('PASS: perfmon one-second window and graph history')


if __name__ == '__main__':
    main()
