// Options > Accessibility (settings.h): the assists, each off by default. Their patches in the game code
// (tools/patches.py) ask here while it runs; a game version whose code has no place for one (tools/game_sites.py
// OPTIONAL_GROUPS) goes without it.
#include <stdint.h>
#include <string.h>

#include "hle.h"
#include "platform.h"
#include "settings.h"
#include "rt.h"

static uint64_t link_damage_ns;
RT_ON_RESET(assists_reset) { __atomic_store_n(&link_damage_ns, 0, __ATOMIC_RELAXED); }
uint64_t rt_link_damage_ns(void) { return __atomic_load_n(&link_damage_ns, __ATOMIC_RELAXED); }

// The damage multipliers: d percent of a loss, rounded, and at least 1 while there is a loss
static int32_t scaled(int32_t d, int pct) {
    if (d <= 0 || pct == 100) return d;
    int32_t s = (int32_t)(((int64_t)d * pct + 50) / 100);
    return s < 1 ? 1 : s;
}

// The cost a hit takes off a life (tools/patches.py _no_wear_hit: every life goes through that function), by whose life
// it is: a weapon's, bow's or shield's durability (LIFE_WEAPON: Unbreakable weapons, from #296, else Weapon wear's share
// of the game's cost, rounded down: a light hit at a low setting can cost nothing), Link's hearts
// (LIFE_LINK: left to rt_link_life, which sees every loss of his), or anything else's (One-hit kill, the damage dealt).
enum { LIFE_OTHER, LIFE_WEAPON, LIFE_LINK };
uint32_t rt_life_cost(uint32_t cost, int32_t life, int whose) {
    if (whose == LIFE_WEAPON) {
        if (g_settings.no_weapon_wear || g_settings.weapon_wear <= 0) return 0;
        int pct = g_settings.weapon_wear;
        return pct == 100 || (int32_t)cost <= 0 ? cost : (uint32_t)((uint64_t)cost * (uint32_t)pct / 100);
    }
    if (whose == LIFE_LINK || (int32_t)cost <= 0) return cost;
    if (g_settings.one_hit_kill) return life > (int32_t)cost ? (uint32_t)life : cost;
    return (uint32_t)scaled((int32_t)cost, g_settings.damage_dealt);
}

// Unbreakable weapons (from #296), the pouch's copy: its setter for an equipped item's value doesn't store a lower one
// (tools/patches.py _no_wear). Arrows (type 2) are counts, not wear, and are left alone.
int rt_keep_wear(uint32_t type, int32_t newv, int32_t oldv) {
    return (g_settings.no_weapon_wear || g_settings.weapon_wear <= 0) && type != 2 && newv < oldv;
}

// God mode, the damage taken: Link's damage handling stores his new life, in quarter hearts, through here (tools/patches.py
// _link_life): God mode keeps the old one, the multiplier scales the loss.
int32_t rt_link_life(int32_t oldv, int32_t newv) {
    if (newv >= oldv) return newv;
    __atomic_store_n(&link_damage_ns, plat_now_ns(), __ATOMIC_RELAXED);
    if (g_settings.god_mode) return oldv;
    int32_t v = oldv - scaled(oldv - newv, g_settings.damage_taken);
    return v < 0 ? 0 : v;
}

// Infinite stamina and stamina drain multiplier: the stamina setter keeps the old value or scales the drain (#968).
uint32_t rt_stamina(uint32_t oldv, uint32_t newv) {
    float o, n;
    memcpy(&o, &oldv, 4), memcpy(&n, &newv, 4);
    if (n >= o) return newv;
    if (g_settings.infinite_stamina) return oldv;
    int pct = g_settings.stamina_drain;
    if (pct <= 0) return oldv;
    if (pct == 100) return newv;
    float s = o - (o - n) * ((float)pct / 100.0f);
    if (s < 0.0f) s = 0.0f;
    uint32_t out;
    memcpy(&out, &s, 4);
    return out;
}

// Infinite arrows: the bow's shot takes its arrows off the pouch through one function, which returns before taking
// any (tools/patches.py _remove_arrows). One arrow is still needed to shoot.
int rt_infinite_arrows(void) { return g_settings.infinite_arrows; }

// Enemy HP numbers (tools/patches.py _enemy_hp_numbers): the Champion's Tunic is what normally makes the enemy health
// gauge print its numbers (Armor_116_Upper and its four upgraded forms, Armor_148 to 151). The gauge's update reads the
// "show the numbers" flag from its per-enemy data and skips the text when it is clear (1.9.0 0x7000e1bf74: ldrb w20,
// [x28, #0x1e]); with the option on the flag is 1, so the numbers show without the tunic. The gauge itself and the F1
// menu's Hide enemy health bars work as before.
int rt_enemy_hp_numbers(void) { return g_settings.enemy_hp_numbers; }

// Silent Link: the game's noise setter, called with (object, channel, value) for one of an actor's four noise channels
// (tools/patches.py _silent_link). Channel 1 is the one whistling and the sounds like it go through; the HUD's sound
// wave and the enemies' hearing both read it, so keeping it at zero is what makes Link quiet. The other channels and
// the other actors are left alone.
int rt_silent_link(uint64_t object, uint32_t channel) {
    if (!g_settings.silent_link || channel != 1) return 0;
    if (object < GUEST_LO || object >= GUEST_HI) return 0;
    *(volatile float *)(uintptr_t)(object + 0x1c) = 0.0f;  // (+0x18: the four channels, one float each)
    return 1;
}

// Champion abilities (tools/patches.py _hero_soul_*): the game's own "can this be used" checks return 0 in shrines, in
// the Trial of the Sword and while the ability recharges. With the option on the check passes, so the ability works
// from the start of the game and in those places; off, the check runs as the game wrote it.
int rt_hero_soul(int which) {
    switch (which) {
    case 0: return g_settings.hero_soul_wind;
    case 1: return g_settings.hero_soul_electric;
    case 2: return g_settings.hero_soul_fire;
    case 3: return g_settings.hero_soul_water;
    }
    return 0;
}

// Rune skills without cooldown (tools/patches.py _rune_no_cd_bomb / _rune_no_cd_stasis): a bomb that goes off starts
// the cooldown of the rune's own timer for it with the reload time the player's parameter gives, and the stasis rune
// writes the value it keeps for its own cooldown. With the option on the reload time reads as zero, which the timer
// takes as already finished, and the stasis write is skipped. Nothing else is touched: in particular not the shared
// timer setter (0x7000e70e58), which 62 other functions ask for, and shortening its timers is what used to hide the
// stamina wheel and make stamina endless.
int rt_rune_no_cd(void) { return g_settings.rune_no_cd; }

// The map's completion rate (tools/patches.py _map_clear_rate): the map screen asks the game whether the save has the
// GameClear flag and hides its rate block when the answer is no. With the option on the answer is 1, so the rate shows
// before the game is cleared.
int rt_map_clear_rate(void) { return g_settings.map_clear_rate; }

// Cooking's great success (tools/patches.py _cook_great_success): the cook result's random bonus check compares the
// dish's success rate with a random percentage and only then adds the bonus, which sets the result's great-success
// flag and its extra hearts, stamina or effect time. With the option on the check passes every time.
int rt_cook_great_success(void) { return g_settings.cook_great_success; }

// Monster sleep schedule (tools/patches.py _monster_sleep_node / _monster_sleep_timeline): Bokoblin and Moriblin
// actors schedule Sleep and Wander via AISchedule (.baischedule), shared with NPCs. Filter to Enemy_* actors so
// NPCs keep their own schedules, skip ConditionalTimelines (WM_BloodyDay) while active so DefaultTimeline's Sleep and
// Wander nodes are always present, and rewrite each node's StartTime/EndTime/start_deg dynamically at runtime.
static int monster_sleep_is_enemy(uint64_t aisched) {
    if (aisched < GUEST_LO || aisched + 0x10 > GUEST_HI) return 0;
    uint64_t actor = *(const uint64_t *)(uintptr_t)(aisched + 8);
    if (actor < GUEST_LO || actor + 0x18 > GUEST_HI) return 0;
    uint64_t name_ptr = *(const uint64_t *)(uintptr_t)(actor + 0x10);
    if (name_ptr < GUEST_LO || name_ptr + 6 > GUEST_HI) return 0;
    return memcmp((const void *)(uintptr_t)name_ptr, "Enemy_", 6) == 0;
}

int rt_monster_sleep_want(int32_t cur_hour) {
    switch (g_settings.monster_sleep) {
    case MONSTER_SLEEP_NEVER:  return 0;
    case MONSTER_SLEEP_ALWAYS: return 1;
    case MONSTER_SLEEP_CUSTOM: {
        int s = g_settings.monster_sleep_start;
        int e = g_settings.monster_sleep_end;
        if (s < 0) s = 0; else if (s > 23) s = 23;
        if (e < 0) e = 0; else if (e > 23) e = 23;
        if (s == e) return 0;
        if (s < e) return cur_hour >= s && cur_hour < e;
        return cur_hour >= s || cur_hour < e;
    }
    default: return -1;
    }
}

int rt_monster_sleep_skip_cond(uint64_t aisched) {
    if (g_settings.monster_sleep == MONSTER_SLEEP_DEFAULT) return 0;
    return monster_sleep_is_enemy(aisched);
}

void rt_monster_sleep_node(uint64_t aisched, uint64_t ai_name_slot, uint64_t start_time_ptr,
                           uint64_t end_time_ptr, int32_t cur_hour, float *start_deg) {
    int want = rt_monster_sleep_want(cur_hour);
    if (want < 0 || !monster_sleep_is_enemy(aisched)) return;
    if (ai_name_slot < GUEST_LO || ai_name_slot + 8 > GUEST_HI) return;
    if (start_time_ptr < GUEST_LO || start_time_ptr + 4 > GUEST_HI) return;
    if (end_time_ptr < GUEST_LO || end_time_ptr + 4 > GUEST_HI) return;
    uint64_t ai_name = *(const uint64_t *)(uintptr_t)ai_name_slot;
    if (ai_name < GUEST_LO || ai_name + 7 > GUEST_HI) return;
    const char *s = (const char *)(uintptr_t)ai_name;
    int is_sleep = strcmp(s, "Sleep") == 0;
    int is_wander = !is_sleep && strcmp(s, "Wander") == 0;
    if (!is_sleep && !is_wander) return;
    if (is_sleep == want) {
        *(int32_t *)(uintptr_t)start_time_ptr = 0;
        *(int32_t *)(uintptr_t)end_time_ptr = 24;
        if (start_deg) *start_deg = 0.0f;
    } else {
        *(int32_t *)(uintptr_t)start_time_ptr = 24;
        *(int32_t *)(uintptr_t)end_time_ptr = 0;
        if (start_deg) *start_deg = 360.0f;
    }
}

bool assists_no_fall_damage_enabled(void) { return g_settings.no_fall_damage; }
float assists_speed_scale(float ratio, bool active) {
    int pct = g_settings.game_speed;
    if (!active || pct == 0 || pct == 100) return ratio;
    if (pct < 50) pct = 50;
    if (pct > 200) pct = 200;
    float r = ratio * ((float)pct / 100.0f);
    if (r < 0.05f) r = 0.05f;
    if (r > 1.5f) r = 1.5f;
    return r;
}
