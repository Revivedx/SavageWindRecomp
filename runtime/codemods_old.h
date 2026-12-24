// Code mods made for an earlier version of the game that Savage Wind brings to the one it runs (runtime/codemods.c):
// where each place of the old game's main module such a mod hooks is in this one's. A mod is known by its module's
// SHA-256, and gets a line here only once somebody has read what the module does and tried it in the game: a field that
// moved, or a value in the mod's own code, can't be seen from outside. SWMM+ has the same list (crates/core/src/code.rs).
#pragma once
#include <stdint.h>

// What a hook needs besides its address
#define OLD_SWAP_V0_V1 1  // the value the old game had in v0 there is in v1 here, and the other way round

typedef struct { uint32_t then, now; uint32_t fix; } OldPlace;  // offsets from the start of main; now 0: no more
typedef struct {
    const char *name, *sha256;
    const char *then, *now;  // the versions of the game it was made for and `now` is of
    OldPlace places[8];
} OldModule;

static const OldModule OLD_MODULES[] = {
    {"Faster Master Cycle Zero 1.0", "b531b825e20c409649421ec46f49f9734f427fc642b6b4c3a9706e309ce29123", "1.6.0", "1.9.0",
     {{0xC6BC4, 0x5C8598, OLD_SWAP_V0_V1},   // the cycle's speed limit, with the speed just worked out
      {0xB21F0, 0x5BA050, 0},               // Link gets on
      {0xB2650, 0x5BB444, 0},               // Link gets off
      {0xB07D0, 0x5B97A0, 0}}},             // the cycle is summoned
};
