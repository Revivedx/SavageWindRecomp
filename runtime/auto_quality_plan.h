// Automatic quality, what a change of level does to the settings: which it changes, which are the player's and stay,
// and how to undo it. Numbers only (tests/test_auto_quality_plan.c); settings.c reads and writes the real ones.
// Not in the list, so never touched: ray tracing, HDR, frame generation, the frame rate limit, async shaders.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { AQF_DRAW_DISTANCE, AQF_SHADOWS, AQF_BLOOM, AQF_DEPTH_OF_FIELD, AQF_GRASS, AQF_LENS_FLARE, AQF_ANISOTROPY, AQF_ANTIALIAS,
       AQF_GAME_FXAA, AQF_UPSCALER, AQF_UPSCALE_QUALITY, AQF_RENDER_SCALE, AQF_SHARPENING, AQF_AMBIENT_OCCLUSION,
       AQF_LIGHT_SHAFTS, AQF_LOCAL_LIGHTS, AQF_TONE_MAPPER, AQF_COUNT };
#define AQF_BIT(f) (1u << (f))
#define AQF_UPSCALING (AQF_BIT(AQF_UPSCALER) | AQF_BIT(AQF_UPSCALE_QUALITY) | AQF_BIT(AQF_RENDER_SCALE) | AQF_BIT(AQF_SHARPENING))

typedef struct { int v[AQF_COUNT]; } AqSet;

// Settings that differ. The upscaler's mode says nothing while there is no upscaler (0).
static inline uint32_t aq_differ(const AqSet *a, const AqSet *b) {
    uint32_t d = 0;
    for (int f = 0; f < AQF_COUNT; f++)
        if (a->v[f] != b->v[f]) d |= AQF_BIT(f);
    if (!a->v[AQF_UPSCALER] || !b->v[AQF_UPSCALER]) d &= ~AQF_BIT(AQF_UPSCALE_QUALITY);
    return d;
}

// The level the settings come from: the one with the fewest differences. What differs from it is the player's.
// (The first of equals; the last when the levels themselves are equal but for what is locked: with DLSS, Original and
// not Original + Dynamic.)
static inline int aq_nearest(const AqSet *now, const AqSet *levels, int n, uint32_t locked) {
    int best = 0, least = AQF_COUNT + 1;
    for (int i = 0; i < n; i++) {
        int c = __builtin_popcount(aq_differ(now, &levels[i]) & ~locked);
        if (c < least || (c == least && !(aq_differ(&levels[i], &levels[best]) & ~locked))) least = c, best = i;
    }
    return best;
}

typedef struct { uint32_t change, kept; } AqPlan;  // (kept: the move would change them, but they are the player's)

// from: the level the settings come from; to: the one chosen. marked: set by hand, whatever their value. locked: not even
// with all (another upscaler than FSR 1: AQF_UPSCALING). all: "Change them too".
static inline AqPlan aq_plan(const AqSet *now, const AqSet *from, const AqSet *to, uint32_t marked, uint32_t locked, bool all) {
    uint32_t want = aq_differ(now, to) & ~locked, theirs = aq_differ(now, from) | marked, moved = aq_differ(from, to);
    // (the upscaler and its mode are one choice: whose the one is, the other is too, and a level that switches it on brings the mode)
    const uint32_t up = AQF_BIT(AQF_UPSCALER), mode = AQF_BIT(AQF_UPSCALE_QUALITY);
    if (theirs & (up | mode)) theirs |= up | mode;
    if (moved & up) moved |= mode;
    if (to->v[AQF_UPSCALER] && !(locked & mode) && now->v[AQF_UPSCALE_QUALITY] != to->v[AQF_UPSCALE_QUALITY]) want |= mode;
    want &= ~(theirs & ~moved);  // (theirs, and the two levels agree on it: the move has nothing to say about it)
    return (AqPlan){all ? want : want & ~theirs, all ? 0 : want & theirs};
}

typedef struct { AqSet before, after; uint32_t changed; } AqUndo;  // (changed 0: nothing to undo)

static inline AqUndo aq_apply(AqSet *now, const AqSet *to, uint32_t change) {
    AqUndo u = {*now, *now, change};
    for (int f = 0; f < AQF_COUNT; f++)
        if (change & AQF_BIT(f)) u.after.v[f] = to->v[f];
    *now = u.after;
    return u;
}

// Puts back what was changed, but for what the player has set since. Returns the settings it changed.
static inline uint32_t aq_undo(AqSet *now, AqUndo *u) {
    uint32_t back = 0;
    for (int f = 0; f < AQF_COUNT; f++)
        if ((u->changed & AQF_BIT(f)) && now->v[f] == u->after.v[f]) now->v[f] = u->before.v[f], back |= AQF_BIT(f);
    u->changed = 0;
    return back;
}
