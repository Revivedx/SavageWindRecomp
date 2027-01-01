// Wind strength (wind_strength, percent): how strongly the wind moves hair, clothes, grass and trees. Only what is seen:
// the glider, arrows, fire, rain and the chemistry read the wind elsewhere and keep the game's.
//
// Both hooks (tools/patches.py _wind_cloth, _wind_look) take a value after the game worked it out for drawing alone:
// - the wind each model hands to its cloth, once a frame and model: three floats, metres per second. The game caps its
//   length at 20 there, so a storm grows less than a breeze. At exactly 0 it turns the cloth's wind action off, and the
//   air's drag with it (the cloth would swing for longer, not hang still): the setting's least is 10 %.
// - the strength the shaders of grass, trees and other plants get, 0 to 1, where 1 is the strongest wind the game draws:
//   it moves towards the square root of the wind's speed / 15, so the setting goes in as its square root, and the game's
//   own clamp keeps the result at 1.
// 100 returns before touching either: the game's own bits.
// SAVAGEWIND_WIND_STRENGTH=<percent>: over the setting. SAVAGEWIND_LOG_WIND=1: what both get, every 10 s.
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"
#include "rt.h"
#include "settings.h"

static int env_int(const char *name, int def) {
    const char *v = getenv(name);
    return v && *v ? atoi(v) : def;
}

static int strength(void) {
    static atomic_int env = -1;
    int e = atomic_load_explicit(&env, memory_order_relaxed);
    if (e < 0) atomic_store(&env, e = env_int("SAVAGEWIND_WIND_STRENGTH", 0));
    int p = e > 0 ? e : g_settings.wind_strength;
    return p < WIND_STRENGTH_MIN ? WIND_STRENGTH_MIN : p > WIND_STRENGTH_MAX ? WIND_STRENGTH_MAX : p;
}

static void log_wind(const char *what, float was, float now) {
    static atomic_int on = -1;
    int o = atomic_load_explicit(&on, memory_order_relaxed);
    if (o < 0) atomic_store(&on, o = env_int("SAVAGEWIND_LOG_WIND", 0) != 0);
    if (!o) return;
    static _Atomic uint64_t next[2];
    static atomic_int calls[2];
    int k = what[0] == 'c';
    atomic_fetch_add(&calls[k], 1);
    uint64_t t = plat_now_ns(), n = atomic_load(&next[k]);
    if (t < n || !atomic_compare_exchange_strong(&next[k], &n, t + 10000000000ull)) return;
    LOG("[wind] %s: %.3f -> %.3f (%d %%, %d calls)\n", what, was, now, strength(), atomic_exchange(&calls[k], 0));
}

void rt_wind_cloth(uint64_t v) {
    float w[3];
    memcpy(w, (void *)(uintptr_t)v, sizeof w);
    float was = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    int p = strength();
    if (p != 100) {
        for (int i = 0; i < 3; i++) w[i] *= (float)p / 100;
        memcpy((void *)(uintptr_t)v, w, sizeof w);
    }
    log_wind("cloth", was, was * (float)p / 100);
}

uint32_t rt_wind_look(uint32_t bits) {
    float was, now;
    memcpy(&was, &bits, 4);
    int p = strength();
    now = p == 100 ? was : was * sqrtf((float)p / 100);
    log_wind("plants", was, now);
    memcpy(&bits, &now, 4);
    return bits;
}
