// More than 100 pieces of armor: the game's side (pouch_room.h has the rule). The pouch's "is there no room for this" (1.9.0
// 0x7000d91198: the pause menu data, the item's name, how many) is what a pickup, a chest, a shop and the reading of a save
// ask, and the only place with the 100 in it. Its answer is put right at its one exit (tools/patches.py _pouch_room). The
// option is read once, when the game starts.
#include <stdatomic.h>
#include <string.h>

#include "pouch_room.h"
#include "rt.h"
#include "settings.h"
#include "game_sites.h"
#include "hle.h"

static bool on;
static atomic_bool mod;  // (a mod raised the limit: its rule holds)
static _Thread_local bool loading;

void pouch_room_init(void) {
    on = g_settings.more_armor;
    atomic_store(&mod, false);
    if (on) LOG("[pouch] room for up to %d pieces of armor\n", ARMOR_MORE_MAX);
}

bool pouch_room_mod(void) { return on && atomic_load(&mod); }

// (tools/patches.py _pouch_load_item: around each item read from a save)
void rt_pouch_loading(int yes) { loading = yes != 0; }

// x21: the pause menu data; x22: the item's name (a sead::SafeString), or for a weapon, bow or shield by now how many he may
// have; w20: how many; w23: the answer, 1 no room
void rt_pouch_room(Cpu *c) {
    if (__builtin_expect(!on, 1) || atomic_load_explicit(&mod, memory_order_relaxed) || !g_site.pouch_item_type) return;
    const uint64_t data = c->x[21], name = c->x[22];
    if (!(name >> 32)) return;  // (a weapon's, bow's or shield's limit)
    const int n = (int32_t)c->x[20];
    const bool full = c->x[23] & 1;
    const Cpu keep = *c;
    c->x[0] = name, c->x[1] = 0;
    guest_call(c, g_site.pouch_item_type);
    const int type = (int32_t)c->x[0];
    cpu_put_back(c, &keep);
    if (type != POUCH_FOOD && (type < POUCH_HEAD || type > POUCH_LEGS)) return;

    // The entries: a list at +0x68 (first +8, count +0x10, where the link is in an entry +0x14), the free ones' count at +0x90
    const uint64_t head = data + 0x68;
    const int64_t link = (int32_t)LD32(data + 0x7c);
    const int used = (int32_t)LD32(data + 0x78), room = (int32_t)LD32(data + 0x90);
    if (used < 0 || room < 0 || used + room != POUCH_ENTRIES) return;  // (not those fields: the game's answer stays)
    const char *want = (const char *)(uintptr_t)LD64(name + 8);
    const bool dish = !strncmp(want, "Item_Cook_", 10);  // (cooked dishes never stack; roasted, boiled and frozen food does)
    int held[POUCH_TYPES] = {0}, seen = 0;
    bool stacks = false;
    for (uint64_t at = LD64(head + 8); at && at != head && seen < used; at = LD64(at + 8), seen++) {
        const uint64_t item = at - (uint64_t)link;
        const uint32_t t = LD32(item + 0x18);
        if (t < POUCH_TYPES) held[t]++;
        if (type == POUCH_FOOD && !dish && t == POUCH_FOOD) stacks = stacks || !strcmp((const char *)(uintptr_t)LD64(item + 0x30), want);
    }
    if (seen != used) return;
    if (type != POUCH_FOOD && !full && held[POUCH_HEAD] + held[POUCH_BODY] + held[POUCH_LEGS] >= ARMOR_GAME_MAX) {
        atomic_store(&mod, true);
        LOG("[pouch] a mod already makes room for more armor: its rule is used, not the option's\n");
        return;
    }
    const bool now = pouch_full(type, n, full, held, room, stacks, loading);
    static atomic_int said = -1;  // (a shop asks every frame: once for each count)
    if (now != full && !loading && atomic_exchange(&said, used * 2 + now) != used * 2 + now)
        LOG("[pouch] %s: %s (armor %d, dishes %d, free %d, kept back %d)\n", want, now ? "no room" : "room", held[POUCH_HEAD] + held[POUCH_BODY] + held[POUCH_LEGS],
            held[POUCH_FOOD], room, pouch_kept(held));
    c->x[23] = now;
}
