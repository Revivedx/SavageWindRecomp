// When the frame rate limit goes back to us with NVIDIA Reflex on (runtime/nvn/vulkan/reflex_hold.h)
#include <stdio.h>
#include <stdlib.h>

#include "../runtime/nvn/vulkan/reflex_hold.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
#define MS 1000000ull

// Frames for sec seconds that take work ms (up to twice that now and then), with a driver that holds the interval
// (catching up after a late one) or doesn't: the second it was noticed at, or 0
static double play(ReflexHold *h, uint64_t *now, double sec, uint32_t iv, double work, bool holds, int hitch) {
    uint64_t start = *now, due = *now;
    double at = 0;
    for (int i = 1; *now - start < (uint64_t)(sec * 1e9); i++) {
        uint64_t ready = *now + (uint64_t)(work * (1 + (rand() % 100) / 100.0) * 1e6);
        if (hitch && i % hitch == 0) ready += (uint64_t)(rand() % 400) * MS;
        due += iv * 1000ull;
        if (ready > due + 3 * iv * 1000ull) due = ready;  // (it catches up three frames at most)
        *now = holds && due > ready ? due : ready;
        if (reflex_hold_frame(h, 1, iv, *now) && !at) at = (*now - start) / 1e9;
    }
    return at;
}

int main(void) {
    static const uint32_t ivs[] = {33333, 16661, 13888, 8333, 4166, 3333};
    for (int k = 0; k < 6; k++)
        for (int hitch = 0; hitch < 3; hitch++) {
            double iv = ivs[k] / 1000.0;
            uint64_t now = 5000 * MS;
            ReflexHold h = {0};
            // a driver that holds it: easy frames, frames near the limit, and ones that don't reach it
            CHECK(play(&h, &now, 120, ivs[k], iv * .1, true, hitch * 37) == 0);
            CHECK(play(&h, &now, 120, ivs[k], iv * .7, true, hitch * 37) == 0);
            CHECK(play(&h, &now, 120, ivs[k], iv * 1.5, true, hitch * 37) == 0);
            CHECK(play(&h, &now, 60, ivs[k], iv * 1.5, false, hitch * 37) == 0);  // (one that doesn't, but nothing to hold)
            CHECK(!h.ours);
            // one that doesn't: noticed within three seconds (two whole ones, and part of one), once, and kept through other intervals
            double at = play(&h, &now, 30, ivs[k], iv * .2, false, 0);
            CHECK(at > 1 && at < 3.1 && h.ours);
            CHECK(play(&h, &now, 30, ivs[(k + 1) % 6], iv * .2, false, 0) == 0 && h.ours);
            CHECK(!reflex_hold_frame(&h, 2, ivs[k], now) && !h.ours);  // (the player changed the mode: asked anew)
        }
    // the interval changing each second (menus) starts the count again; a long stop is no fast stretch
    ReflexHold h = {0};
    uint64_t now = 1000 * MS;
    for (int i = 0; i < 20; i++) CHECK(play(&h, &now, .9, i & 1 ? 33333 : 16661, 1, true, 0) == 0);
    now += 40000 * MS;
    CHECK(play(&h, &now, 20, 16661, 1, true, 0) == 0 && !h.ours);
    printf("test_reflex_hold: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
