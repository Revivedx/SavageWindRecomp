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
static uint64_t auto_parry_trig_ns;
static uint64_t auto_parry_enter_ns;
static uint64_t auto_dodge_trig_ns;
static uint64_t auto_dodge_keep_ns;
static uint64_t auto_dodge_cooldown_ns;
static int auto_dodge_dir;
RT_ON_RESET(assists_reset) {
    __atomic_store_n(&link_damage_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_parry_trig_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_parry_enter_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_trig_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_keep_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_cooldown_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_dir, 0, __ATOMIC_RELAXED);
}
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

// Auto shield parry (tools/patches.py _auto_parry_* and _act_query(1)): when an incoming parryable attack hits Link
// within his guard angle while raising his shield ([player + 0xc40] bit 4), Player::isGuardJust returns 1 so the
// attack is perfectly parried, the reaction 0xd handler skips Daruk's Protection so no charge is spent, and a short
// synthetic Shield bash trigger (action 5) is armed so Link enters the real PlayerGuardJust action (parry swing
// animation + shield bash hitbox). Keeping the check active during PlayerGuardJust recovery (for ~600ms after enter)
// while ZL/focus (bit 3) is still held prevents multi-hit attacks from landing during the recovery frames.
#define AUTO_PARRY_TRIG_NS (100ull * 1000000ull)
#define AUTO_PARRY_RECOVERY_NS (600ull * 1000000ull)

static bool auto_parry_in_recovery(uint64_t now) {
    uint64_t enter_ts = __atomic_load_n(&auto_parry_enter_ns, __ATOMIC_RELAXED);
    if (!enter_ts) return false;
    if (now < enter_ts || now - enter_ts > AUTO_PARRY_RECOVERY_NS) {
        __atomic_store_n(&auto_parry_enter_ns, 0, __ATOMIC_RELAXED);
        return false;
    }
    return true;
}

static int auto_parry_active(uint64_t player, uint32_t flags_c40) {
    (void)player;
    if (!g_settings.auto_shield_parry) return 0;
    uint64_t now = plat_now_ns() | 1ull;
    bool guarding = (flags_c40 & 0x10u) != 0;
    bool zl_held = (flags_c40 & 0x08u) != 0;
    bool in_recovery = auto_parry_in_recovery(now);
    if (!guarding && !(in_recovery && zl_held)) return 0;
    if (guarding) __atomic_store_n(&auto_parry_trig_ns, now, __ATOMIC_RELAXED);
    return 1;
}

int rt_auto_parry_check(uint64_t player, uint32_t flags_c40) { return auto_parry_active(player, flags_c40); }
int rt_auto_parry_hit(uint64_t player, uint32_t flags_c40) { return auto_parry_active(player, flags_c40); }
void rt_auto_parry_on_enter(void) {
    __atomic_store_n(&auto_parry_trig_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_parry_enter_ns, plat_now_ns() | 1ull, __ATOMIC_RELAXED);
}

int rt_auto_parry_trig_active(void) {
    if (!g_settings.auto_shield_parry) return 0;
    uint64_t ts = __atomic_load_n(&auto_parry_trig_ns, __ATOMIC_RELAXED);
    if (!ts) return 0;
    uint64_t now = plat_now_ns() | 1ull;
    if (now < ts || now - ts > AUTO_PARRY_TRIG_NS) {
        __atomic_store_n(&auto_parry_trig_ns, 0, __ATOMIC_RELAXED);
        return 0;
    }
    return 1;
}

// Auto perfect dodge / Flurry Rush (tools/patches.py _auto_dodge_* and _act_query(1)): when an enemy attack opens a
// JustAvoid opportunity ([player + 0x1278] != 0) while Link is locked on (ZL held, [player + 0xc40] bit 3) and not
// already in a dodge window ([player + 0xc55] bit 0), read the attack type string at [player + 0x1298] ("Left",
// "Right", "Clap" -> 1 = BackJump; "Upper", "Lower", "Dive", "Stab", "Rush" -> 2 = SideStep), arm a synthetic dodge
// trigger (action 11), override [player + 0xd1c] with the matching direction, and keep +0x1278 alive briefly so the
// next Player::updateJustAvoid call triggers the full vanilla Flurry Rush.
#define AUTO_DODGE_KEEP_NS (120ull * 1000000ull)
#define AUTO_DODGE_COOLDOWN_NS (250ull * 1000000ull)

static int auto_dodge_pick_dir(const char *atk) {
    if (!atk) return 2;
    if (!strcmp(atk, "Left") || !strcmp(atk, "Right") || !strcmp(atk, "Clap")) return 1;
    return 2;
}

int rt_auto_dodge_pick_dir_for_test(const char *atk) { return auto_dodge_pick_dir(atk); }

int rt_auto_dodge_keep(uint64_t player) {
    if (!g_settings.auto_perfect_dodge) return 0;
    if (player < GUEST_LO || player >= GUEST_HI) return 0;
    uint8_t opp = *(const volatile uint8_t *)(uintptr_t)(player + 0x1278);
    if (!opp) return 0;
    uint8_t flags_c55 = *(const volatile uint8_t *)(uintptr_t)(player + 0xc55);
    if (flags_c55 & 1u) return 0;  // already in JustAvoid window; let game clear if unmatched
    uint8_t flags_c40 = *(const volatile uint8_t *)(uintptr_t)(player + 0xc40);
    if (!(flags_c40 & 0x08u)) return 0;  // require ZL / focus held

    uint64_t now = plat_now_ns() | 1ull;
    uint64_t keep_ts = __atomic_load_n(&auto_dodge_keep_ns, __ATOMIC_RELAXED);
    if (keep_ts) {
        if (now >= keep_ts && now - keep_ts <= AUTO_DODGE_KEEP_NS) return 1;
        __atomic_store_n(&auto_dodge_keep_ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&auto_dodge_trig_ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&auto_dodge_dir, 0, __ATOMIC_RELAXED);
        return 0;
    }

    uint64_t cd_ts = __atomic_load_n(&auto_dodge_cooldown_ns, __ATOMIC_RELAXED);
    if (cd_ts && now >= cd_ts && now - cd_ts <= AUTO_DODGE_COOLDOWN_NS) return 0;

    uint64_t str_ptr = *(const volatile uint64_t *)(uintptr_t)(player + 0x1298);
    const char *atk = (str_ptr >= GUEST_LO && str_ptr < GUEST_HI) ? (const char *)(uintptr_t)str_ptr : NULL;
    int dir = auto_dodge_pick_dir(atk);
    __atomic_store_n(&auto_dodge_dir, dir, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_trig_ns, now, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_keep_ns, now, __ATOMIC_RELAXED);
    return 1;
}

int rt_auto_dodge_trig_active(void) {
    if (!g_settings.auto_perfect_dodge) return 0;
    uint64_t ts = __atomic_load_n(&auto_dodge_trig_ns, __ATOMIC_RELAXED);
    if (!ts) return 0;
    uint64_t now = plat_now_ns() | 1ull;
    if (now < ts || now - ts > AUTO_DODGE_KEEP_NS) {
        __atomic_store_n(&auto_dodge_trig_ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&auto_dodge_dir, 0, __ATOMIC_RELAXED);
        return 0;
    }
    return 1;
}

int rt_auto_dodge_consume_dir(void) {
    if (!rt_auto_dodge_trig_active()) return 0;
    int dir = __atomic_exchange_n(&auto_dodge_dir, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_trig_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&auto_dodge_cooldown_ns, plat_now_ns() | 1ull, __ATOMIC_RELAXED);
    return dir;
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
