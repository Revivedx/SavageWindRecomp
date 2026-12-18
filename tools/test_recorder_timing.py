#!/usr/bin/env python3
"""Exercise the frametrace writer and hitch reader with a synthetic recorder stall. No GPU or game needed."""
import csv
import os
from pathlib import Path
import subprocess
import tempfile

try:
    from . import perf_routes
except ImportError:
    import perf_routes

ROOT = Path(__file__).resolve().parents[1]
EVENTS = r"""
#include <assert.h>
#include "control.h"
// Drive the command directly, without registering unrelated commands or opening a socket.
#define control_register(...) ((void)0)
#define control_field_num(...) ((void)0)
#define control_field_int(...) ((void)0)
#define control_field_str(...) ((void)0)
#define control_field_bool(...) ((void)0)
#define control_fail(...) abort()
#include "control_prof.c"

static uint64_t now;
uint64_t plat_now_ns(void) { return now; }
int kernel_running_threads(pthread_t *host, uint32_t *handle, uint64_t *entry, int max) { return 0; }

int main(int argc, char **argv) {
    char *start[] = {"frametrace", "start"}, *stop[] = {"frametrace", "stop"};
    char *dump[] = {"frametrace", "dump", argv[1]};
    assert(!g_frametrace_on);
    control_prof_frame(0);
    perfcount_add(PC_REC_WAIT_NS, 5000000);  // before the trace
    cmd_frametrace(2, start, NULL);
    assert(g_frametrace_on);
    for (int i = 1; i <= 12; i++) {
        if (i == 6) {
            perfcount_add(PC_REC_WAIT_NS, 3000000);
            perfcount_add(PC_REC_WAIT_NS, 4000000);
            perfcount_add(PC_REC_PRESENT_NS, 11000000);
            perfcount_add(PC_GPU_WAIT_NS, 8000000);
        }
        perfcount_add(PC_PRESENT_NS, 125000);
        now += i == 6 ? 34000000 : 10000000;
        control_prof_frame(i);
    }
    cmd_frametrace(3, dump, NULL);
    assert(!g_frametrace_on);
    cmd_frametrace(2, start, NULL);
    cmd_frametrace(2, stop, NULL);
    assert(!g_frametrace_on);
    return 0;
}
"""


def read(path):
    with path.open(newline='', encoding='utf-8') as f:
        return list(csv.DictReader(f))


def check(folder):
    src, exe = folder / 'events.c', folder / ('events.exe' if os.name == 'nt' else 'events')
    frames, hitches = folder / 'frames.csv', folder / 'hitches.csv'
    src.write_text(EVENTS, encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-O2', '-pthread',
                    '-Iruntime', str(src), '-lm', '-o', str(exe)], cwd=ROOT, check=True)
    subprocess.run([str(exe), str(frames)], check=True)
    rows = read(frames)
    assert len(rows) == 12
    extra = ['rec_wait_ms', 'rec_present_ms']
    assert list(rows[0])[-2:] == extra
    for i, r in enumerate(rows):
        assert float(r['present_ms']) == 0.125
        assert [float(r[k]) for k in extra] == ([7, 11] if i == 5 else [0, 0])

    summary = perf_routes.hitch_analysis(frames, hitches)
    hit, = read(hitches)
    assert list(hit)[-2:] == extra
    assert [float(hit[k]) for k in extra] == [7, 11]
    assert hit['cause'] == 'gpu_wait'  # The longer present can overlap it.
    # Old traces still produce the same report without the new columns.
    with frames.open('w', newline='', encoding='utf-8') as f:
        writer = csv.DictWriter(f, list(rows[0])[:-2], extrasaction='ignore')
        writer.writeheader()
        writer.writerows(rows)
    assert perf_routes.hitch_analysis(frames, hitches) == summary
    assert read(hitches) == [{k: v for k, v in hit.items() if k not in extra}]


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp))
    print('frametrace recorder timings and old/new hitch reports passed')
