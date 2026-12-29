// Whether the driver's sleep keeps the frame rate Reflex was asked for (reflex.c; tests/test_reflex_hold.c).
//
// Where it does, frames start the interval apart or more, but for some that catch up after a late one. A GTX 960M's
// driver took the interval and let every sleep return at once: loading screens at 264 fps with a 60 fps limit, and the
// processor at 95 C (#1961). So the starts are counted: two stretches of a second in a row, each with a quarter more
// frames than the interval has room for, and the limit is ours again (objects.c present_pace, as with Reflex off).
// It stays ours until the player changes the mode: asked again after a while, such a driver would let the frames run
// again each time.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int mode;
    uint32_t iv;      // the interval of this stretch, us
    uint64_t t0;      // its start (0: none yet)
    uint32_t frames;  // started since
    int fast;         // stretches in a row that were too fast
    bool ours;
} ReflexHold;

// A frame starts at now (ns) after a sleep with this mode and interval. true: this one showed that they don't hold
static inline bool reflex_hold_frame(ReflexHold *h, int mode, uint32_t iv, uint64_t now) {
    if (mode != h->mode) *h = (ReflexHold){.mode = mode};
    if (h->ours || !iv) return false;
    if (!h->t0 || iv != h->iv) {  // (a menu's 30 fps, another limit)
        h->iv = iv, h->t0 = now, h->frames = 0, h->fast = 0;
        return false;
    }
    h->frames++;
    uint64_t t = now - h->t0;
    if (t < 1000000000ull) return false;
    h->fast = (uint64_t)h->frames * iv * 1000 > t + t / 4 ? h->fast + 1 : 0;
    h->t0 = now, h->frames = 0;
    return h->ours = h->fast >= 2;
}
