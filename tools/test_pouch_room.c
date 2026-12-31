// runtime/pouch_room.h: random pouches, filled with the game's own limits and ours for armor and dishes
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pouch_room.h"

static long checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { if (failed++ < 5) printf("line %d: %s\n", __LINE__, #x); } } while (0)

static int held[POUCH_TYPES], used;
static int armor(void) { return held[POUCH_HEAD] + held[POUCH_BODY] + held[POUCH_LEGS]; }
static bool game_full(int t) {  // the game's own check, for one more
    static const int most[POUCH_TYPES] = {20, 14, 6, 20, 0, 0, 0, 160, 60, 40};
    if (used >= POUCH_ENTRIES) return true;
    return t >= POUCH_HEAD && t <= POUCH_LEGS ? armor() >= 100 : held[t] >= most[t];
}
static bool take(int t, bool loading) {
    if (pouch_full(t, 1, game_full(t), held, POUCH_ENTRIES - used, false, loading)) return false;
    held[t]++, used++;
    return true;
}

int main(void) {
    srand(1);
    // materials and key items that exist, plus the margin
    const int kinds[POUCH_TYPES] = {20, 14, 6, 20, 0, 0, 0, MATERIALS + MATERIALS_MARGIN, 60, KEYS + KEYS_MARGIN};
    int most = 0;
    for (int run = 0; run < 4000; run++) {
        memset(held, 0, sizeof held), used = 0;
        const int like = rand() % 4;  // 0: anything; 1: armor first; 2: dishes first; 3: both
        for (int i = 0; i < 3000; i++) {
            int t = rand() % POUCH_TYPES;
            if (i < 900 && like) t = like == 1 || (like == 3 && rand() % 2) ? POUCH_HEAD + rand() % 3 : POUCH_FOOD;
            const bool is_armor = t >= POUCH_HEAD && t <= POUCH_LEGS;
            if (rand() % 5 == 0 && held[t]) { held[t]--, used--; continue; }  // sold, eaten, handed in
            if (!is_armor && held[t] >= kinds[t]) continue;
            const int a = armor();
            const bool got = take(t, false);
            if (!is_armor && t != POUCH_FOOD) CHECK(got);           // what he must get is never refused
            if (is_armor && a < 100) CHECK(got);                    // nor what the game itself would let him have
            if (t == POUCH_FOOD && a <= 100) CHECK(got);
            CHECK(used <= POUCH_ENTRIES && armor() <= ARMOR_MORE_MAX);
        }
        if (armor() > most) most = armor();
        // Saved and read again, in the pouch's order: every piece comes back
        int was[POUCH_TYPES];
        memcpy(was, held, sizeof was), memset(held, 0, sizeof held), used = 0;
        for (int t = 0; t < POUCH_TYPES; t++)
            for (int k = 0; k < was[t]; k++) CHECK(take(t, true));
        CHECK(!memcmp(was, held, sizeof was));
    }
    CHECK(most == ARMOR_MORE_MAX);
    // With all 60 dishes and everything else at its most there is still room for 109 pieces: one of each that exists (108)
    memset(held, 0, sizeof held), used = 0;
    for (int t = 0; t < POUCH_TYPES; t++)
        while (held[t] < (t == POUCH_MATERIAL ? MATERIALS : t == POUCH_KEY ? KEYS : kinds[t])) CHECK(take(t, false));
    while (take(POUCH_BODY, false)) {}
    CHECK(armor() == 109);
    // A mod that raised the game's limit: what it says holds
    held[POUCH_BODY] = 100;
    CHECK(!pouch_full(POUCH_HEAD, 1, false, held, 1, false, false) && pouch_full(POUCH_HEAD, 1, true, held, 1, false, false));
    // A save fuller than the count (a mod's items): the margin moves along, up to the game's limit
    memset(held, 0, sizeof held), held[POUCH_MATERIAL] = 152;
    CHECK(pouch_kept(held) == 60 + 6 + 36);
    held[POUCH_MATERIAL] = 158;
    CHECK(pouch_kept(held) == 60 + 2 + 36);
    // Roasted food on a stack that is there takes no entry
    held[POUCH_MATERIAL] = 0, held[POUCH_HEAD] = 120;
    CHECK(pouch_full(POUCH_FOOD, 1, false, held, 10, false, false) && !pouch_full(POUCH_FOOD, 1, false, held, 10, true, false));
    printf("pouch room: %ld checks, %ld failed\n", checks, failed);
    return failed != 0;
}
