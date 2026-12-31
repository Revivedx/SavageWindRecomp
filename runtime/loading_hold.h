// Gameplay > Minimum loading screen time (runtime/loading_hold.c)
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define LOADING_LAST_STEP 12  // brings Link back, lets the world run and closes the screen

typedef struct {
    uint64_t up_ns;  // when the loading screen came up; 0: it isn't
    uint32_t step;   // the load's step last time
} LoadingHold;

// Once a frame during a load. step: the load's step; screen: the loading screen is up; seconds: the option (0: off).
// True: the load waits this frame.
static inline bool loading_hold_step(LoadingHold *h, uint64_t now, uint32_t step, bool screen, int seconds) {
    if (step < h->step) h->up_ns = 0;  // (another load: this isn't called between two, and its screen can be up first)
    h->step = step;
    if (!screen) h->up_ns = 0;  // (a load without the screen isn't held)
    else if (!h->up_ns) h->up_ns = now;
    return seconds > 0 && h->up_ns && step == LOADING_LAST_STEP && now - h->up_ns < (uint64_t)seconds * 1000000000ull;
}
