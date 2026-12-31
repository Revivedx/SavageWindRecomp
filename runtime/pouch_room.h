// The room for more than 100 pieces of armor (Gameplay, more_armor): who may still take one of the pouch's 420 entries.
//
// The game's own limits add up to exactly 420: 20 weapons, 14 bows, 6 kinds of arrows, 20 shields, 100 pieces of armor, 160
// materials, 60 dishes and 40 key items. So every piece past 100 takes an entry from something else. It may have one only
// if everything Link must be able to get still fits afterwards: all weapons, bows, arrows and shields, every material and
// every key item. Dishes share what is left with the armor. Up to 100 pieces nothing differs from the game.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif
void pouch_room_init(void);  // reads the option, once when the game starts
bool pouch_room_mod(void);   // a mod was seen to raise the limit in this run: ours does nothing from then on
#ifdef __cplusplus
}
#endif

enum { POUCH_ENTRIES = 420, ARMOR_GAME_MAX = 100, ARMOR_MORE_MAX = 160 };  // the last one: the option's number
enum { POUCH_WEAPON, POUCH_BOW, POUCH_ARROW, POUCH_SHIELD, POUCH_HEAD, POUCH_BODY, POUCH_LEGS, POUCH_MATERIAL, POUCH_FOOD, POUCH_KEY, POUCH_TYPES };

// How many different ones 1.9.0 has, DLC and amiibo included (counted in its item list): 149 materials, all of which stack,
// and at most 33 key items that Link can hold at once. The margin is for mods that add items; it moves along with a save
// that already holds more, up to the game's own limit.
enum { MATERIALS = 149, MATERIALS_MARGIN = 6, MATERIALS_MAX = 160, KEYS = 33, KEYS_MARGIN = 3, KEYS_MAX = 40 };

static inline int pouch_kept_one(int held, int there_are, int margin, int most) {
    const int n = (held > there_are ? held : there_are) + margin;
    return n > most ? most : n;
}
// The entries that must stay free for what Link must be able to get
static inline int pouch_kept(const int held[POUCH_TYPES]) {
    const int most[POUCH_TYPES] = {20, 14, 6, 20, 0, 0, 0,  // (weapons, bows, arrows, shields; no armor, no dishes)
        pouch_kept_one(held[POUCH_MATERIAL], MATERIALS, MATERIALS_MARGIN, MATERIALS_MAX), 0,
        pouch_kept_one(held[POUCH_KEY], KEYS, KEYS_MARGIN, KEYS_MAX)};
    int kept = 0;
    for (int i = 0; i < POUCH_TYPES; i++) kept += most[i] > held[i] ? most[i] - held[i] : 0;
    return kept;
}

// Whether there is no room for n more of this type. game_full: what the game says; room: the free entries; stacks: it goes
// on a stack that is there; loading: a save is being read (what it holds is never left out).
static inline bool pouch_full(int type, int n, bool game_full, const int held[POUCH_TYPES], int room, bool stacks, bool loading) {
    const int armor = held[POUCH_HEAD] + held[POUCH_BODY] + held[POUCH_LEGS];
    if (type >= POUCH_HEAD && type <= POUCH_LEGS) {
        if (armor + n <= ARMOR_GAME_MAX) return game_full;
        if (!game_full && armor >= ARMOR_GAME_MAX) return false;  // (the game never says so past 100: a mod raised the limit, and the mod's rule holds)
        if (loading) return room < n;
        return armor + n > ARMOR_MORE_MAX || room - n < pouch_kept(held);
    }
    if (type != POUCH_FOOD || game_full || loading || stacks || armor <= ARMOR_GAME_MAX) return game_full;
    return room - 1 < pouch_kept(held);  // (a dish takes one entry)
}
