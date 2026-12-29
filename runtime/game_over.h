// Gameplay > Continue after Game Over (runtime/game_over.c, called from runtime/hle/input.c)
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define GAME_OVER_SETTLE_NS 500000000ull    // the menu is fully up this long before the first press
#define GAME_OVER_AGAIN_NS 1500000000ull    // a press the menu didn't take: once more after this long
#define GAME_OVER_PRESS_NS 125000000ull     // how long a press is held
#define GAME_OVER_LOOP_NS 60000000000ull    // Link dead again within this long of play: the menu stays
#define GAME_OVER_TRIES 4

typedef struct {
    bool up;        // the menu was up last time
    bool leave;     // this menu is the player's: a button, the loop rule, the quit window or the option off
    bool before;    // there was a menu before this one
    bool loading;   // the load after the last menu is on
    bool waiting;   // that load hasn't ended yet
    uint64_t up_ns, back_ns;  // when the menu came up; when Link was back in play after it
} GameOver;

// Once per controller poll. on: the option; menu: the Game Over menu is fully up; modal: its quit window is over it;
// loading: the loading screen is up; player: a button or stick of the player's. True: hold A.
bool game_over_step(GameOver *g, uint64_t now, bool on, bool menu, bool modal, bool loading, bool player);
