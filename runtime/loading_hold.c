// Gameplay > Minimum loading screen time: the loading screen stays at least this long, to read its tip (D1960). A stage load
// is a list of steps (1.9.0 0x7000c41320, run once a frame); the last one, 12, brings Link back, lets the world run and
// closes the screen. The time left is waited out before that step, by not running the list (tools/patches.py
// _load_steps_call): until then the clock and Link stand still.
#include "loading_hold.h"
#include "rt.h"
#include "settings.h"
#include "framepace.h"
#include "benchmark.h"
#include "game_sites.h"
#include "platform.h"
#include "hle.h"

static LoadingHold hold;
static bool held;
RT_ON_RESET(loading_hold_reset) { hold = (LoadingHold){0}, held = false; }

// Once a frame during a load, on the game's thread. True: not this frame.
int rt_loading_hold(void) {
    const uint64_t now = plat_now_ns();
    const bool h = loading_hold_step(&hold, now, *(uint32_t *)(uintptr_t)g_site.load_step, framepace_loading_ui(),
                                     bench_active() ? 0 : g_settings.loading_time);
    if (h != held) {
        held = h;
        LOG("[load] %s the loading screen, %.1f s after it came up\n", h ? "holding" : "letting go of", hold.up_ns ? (now - hold.up_ns) / 1e9 : 0.0);
    }
    if (!h) return 0;
    const uint64_t world = *(uint64_t *)(uintptr_t)g_site.load_world;  // (what the list does first in every frame)
    if (world) *(uint32_t *)(uintptr_t)(world + 0xa58) |= 0x180;
    return 1;
}
