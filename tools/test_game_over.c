// When Continue after Game Over (runtime/game_over.c) presses, and when it leaves the menu to the player.
#include "game_over.h"
#include <stdio.h>

static int checks, fails;
static void check(bool ok, const char *what) {
    checks++;
    if (!ok) fails++, fprintf(stderr, "FAIL: %s\n", what);
}
static const uint64_t MS = 1000000ull;
static uint64_t now = 1000000000ull;

// The menu up for ms, polled every 8 ms: how many presses began. close: it goes away with the first one, as the game's
static int menu(GameOver *g, bool on, int ms, bool close, int player_at) {
    int n = 0;
    bool last = false;
    for (int t = 0; t < ms; t += 8, now += 8 * MS) {
        const bool p = game_over_step(g, now, on, true, false, false, player_at >= 0 && t >= player_at && t < player_at + 40);
        if (p && !last) n++;
        if (last && !p && close) break;
        last = p;
    }
    return n;
}
static void idle(GameOver *g, uint64_t ms, bool loading) {
    for (uint64_t t = 0; t < ms; t += 8, now += 8 * MS) check(!game_over_step(g, now, true, false, false, loading, false), "nothing without the menu");
}

int main(void) {
    GameOver g = {0};
    idle(&g, 1000, false);
    check(menu(&g, true, 5000, true, -1) == 1, "one press takes Continue");
    idle(&g, 500, false), idle(&g, 12000, true), idle(&g, 50000, false);
    check(menu(&g, true, 5000, false, -1) == 0, "dead again 50 s after the load: the menu stays");
    idle(&g, 500, false), idle(&g, 12000, true), idle(&g, 61000, false);
    check(menu(&g, true, 5000, true, -1) == 1, "61 s after the load: Continue again");
    idle(&g, 500, false), idle(&g, 12000, true), idle(&g, 40000, false), idle(&g, 5000, true), idle(&g, 21000, false);
    check(menu(&g, true, 5000, true, -1) == 1, "a later load (a fast travel) doesn't start the minute again");
    g = (GameOver){0};
    check(menu(&g, false, 5000, false, -1) == 0, "off: never");
    g = (GameOver){0};
    check(menu(&g, true, 5000, false, 100) == 0, "a button of the player's: theirs");
    g = (GameOver){0};
    check(menu(&g, true, 60000, false, -1) == GAME_OVER_TRIES, "a menu that takes no press: a few tries, then no more");
    g = (GameOver){0};
    for (int i = 0; i < 400; i++, now += 8 * MS) check(!game_over_step(&g, now, true, true, true, false, false), "the quit window up: never");
    for (int i = 0; i < 400; i++, now += 8 * MS) check(!game_over_step(&g, now, true, true, false, false, false), "... nor once it has closed");
    printf("test_game_over: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
