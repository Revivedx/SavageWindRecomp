// Gameplay > Continue after Game Over: when Link dies and the game's Game Over menu is fully up, A is pressed for the
// player on Continue, which the game selects first (D1964). The game does the rest itself, as if the player had pressed
// it. When Link dies again within a minute of being back in play, the menu stays: a save beside something deadly would
// otherwise go round for ever. Any button of the player's in the menu leaves it to them.
#include "game_over.h"

bool game_over_step(GameOver *g, uint64_t now, bool on, bool menu, bool modal, bool loading, bool player) {
    if (!menu && !modal) {
        g->up = false;
        if (g->waiting && loading) g->loading = true;
        if (g->waiting && g->loading && !loading) g->waiting = g->loading = false, g->back_ns = now;
        return false;
    }
    if (!g->up) {
        const bool again = g->before && now - g->back_ns < GAME_OVER_LOOP_NS;
        *g = (GameOver){.up = true, .before = true, .waiting = true, .leave = again, .up_ns = now, .back_ns = now};
    }
    if (player || modal || !on) g->leave = true;
    if (g->leave) return false;
    const uint64_t t = now - g->up_ns;
    if (t < GAME_OVER_SETTLE_NS) return false;
    const uint64_t n = (t - GAME_OVER_SETTLE_NS) / GAME_OVER_AGAIN_NS;
    return n < GAME_OVER_TRIES && (t - GAME_OVER_SETTLE_NS) % GAME_OVER_AGAIN_NS < GAME_OVER_PRESS_NS;
}
