#!/usr/bin/env python3
"""Exercise the frame generation verdict with synthetic frame rates and a controlled clock."""
import os
from pathlib import Path
import subprocess
import tempfile


SETUP = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#define LOG(...) ((void)0)
#define RT_ON_RESET(fn) static void fn(void)
enum { FG_OFF, FG_FSR3 };
static struct { int frame_gen; } g_settings;
static uint64_t clock_ns = 1;
static bool dynamic, title, loading, paused, event, overlay;
static uint64_t plat_now_ns(void) { return clock_ns; }
#define framepace_shown_frame() 500
#define framepace_title_ui() title
#define framepace_loading_ui() loading
#define framepace_paused() paused
#define framepace_in_event() event
#define menu_is_open() overlay
#define dynamic_res_active() dynamic
'''

CASES = r'''
static void frames(int n, float real, float generated) {
    while (n--) {
        clock_ns += 12500000;  // 80 calls per second
        dynamic_fg_check(real, generated, generated > 0);
    }
}

int main(void) {
    for (int mode = 0; mode < 2; mode++) {
        dynamic = mode;
        dynamic_fg_reset();
        // FG selected at boot. No generated frames on the title or until the scene is ready.
        g_settings.frame_gen = FG_FSR3;
        title = true;
        frames(300, 304, 0);
        title = false;
        frames(100, 200, 0);
        frames(180, 90, 90);
        frames(180, 30, 30);
        assert(!dyn_fg_disabled && !dyn_fg_no_gain && dyn_fg_baseline == 0);

        // A full second off in play, then a much faster menu and a short transition.
        g_settings.frame_gen = FG_OFF;
        frames(90, 140, 0);
        assert(dyn_fg_baseline == 140);
        bool *blocked[] = {&title, &loading, &paused, &event, &overlay};
        for (int i = 0; i < 5; i++) {
            *blocked[i] = true;
            frames(150, 300, 0);
            *blocked[i] = false;
            frames(70, 250, 0);
            assert(dyn_fg_baseline == 140);
        }
        g_settings.frame_gen = FG_FSR3;
        frames(90, 90, 90);  // 180 beats 140 by more than 15%
        assert(!dyn_fg_disabled && !dyn_fg_no_gain);
        frames(89, 60, 60);
        assert(!dyn_fg_disabled && !dyn_fg_no_gain);
        frames(1, 60, 60);
        assert(dyn_fg_disabled == dynamic && dyn_fg_no_gain == !dynamic);
        assert(g_settings.frame_gen == FG_FSR3);
    }
    dynamic_fg_reset();
    assert(!dyn_fg_disabled && !dyn_fg_no_gain && !dyn_fg_hold && dyn_fg_baseline == 0);
    g_settings.frame_gen = FG_OFF;
    frames(90, 140, 0);
    g_settings.frame_gen = FG_FSR3;
    frames(89, 60, 60);
    g_settings.frame_gen = FG_OFF;
    frames(10, 60, 60);  // generated frames still in perfmon after a manual switch-off
    assert(!dyn_fg_no_gain && !dyn_fg_disabled);
}
'''


def main():
    root = Path(__file__).resolve().parents[1]
    src = (root / 'runtime/nvn/output_scale.c').read_text(encoding='utf-8')
    state = src[src.index('static bool dyn_fg_disabled;'):src.index('// Whether frame generation was switched off')]
    check = src[src.index('#define DYN_FG_GAIN'):src.index('void dynamic_res_tick(')]
    with tempfile.TemporaryDirectory() as tmp:
        c = Path(tmp) / 'fg.c'
        exe = c.with_suffix('.exe' if os.name == 'nt' else '')
        c.write_text(SETUP + state + check + CASES, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-O1', c, '-o', exe, '-lm'], check=True)
        subprocess.run([exe], check=True, timeout=5)
    print('PASS: frame generation baseline, verdict and reset')


if __name__ == '__main__':
    main()
