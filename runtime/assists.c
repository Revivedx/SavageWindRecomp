// Options > Accessibility (settings.h): the assists, each off by default. Their patches in the game code
// (tools/patches.py) ask here while it runs; a game version whose code has no place for one (tools/game_sites.py
// OPTIONAL_GROUPS) goes without it.
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "hle.h"
#include "platform.h"
#include "settings.h"
#include "rt.h"
#include "framepace.h"

static uint64_t link_damage_ns;
static float guard_just_frame;  // 30 fps frames since PlayerGuardJust began (Perfect guard window; game time, any fps)
static bool guard_just_active;     // PlayerGuardJust has begun: no window before its enter_ (Perfect guard window)
static uint64_t guard_just_until_frame;  // the independent window's last game frame, past the action's own life
static uint64_t guard_just_until_ns;     // the independent window's 2-second cap, in real time
RT_ON_RESET(assists_reset) {
    __atomic_store_n(&link_damage_ns, 0, __ATOMIC_RELAXED);
    guard_just_frame = 0;
    guard_just_active = false;
    guard_just_until_frame = 0;
    guard_just_until_ns = 0;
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
    // The game empties the wheel by storing 0 (its drain clamped there), and only an empty wheel tires Link out. Scaled,
    // that store took only part of what was left, every frame again: the wheel showed empty but never reached 0, and
    // Link ran on forever (#1530). Below one unit (a wheel is 1000) it is empty.
    if (s < 0.0f || (n <= 0.0f && s < 1.0f)) s = 0.0f;
    uint32_t out;
    memcpy(&out, &s, 4);
    return out;
}

// What a second of the bow's slow motion in midair costs (tools/patches.py _bow_slow_cost): Stamina drain leaves it at the
// game's own. rt_stamina scales the whole loss of a frame, all costs in one, so this one is divided here and comes out as
// it was, also beside other costs.
uint32_t rt_bow_slow_cost(uint32_t cost) {
    const int pct = g_settings.stamina_drain;
    if (pct <= 0 || pct == 100) return cost;
    float f;
    memcpy(&f, &cost, 4);
    f = f * 100.0f / (float)pct;
    memcpy(&cost, &f, 4);
    return cost;
}

// Perfect dodge window: PlayerSideStep and PlayerBackJump's enter_ copy their JustAvoidTime parameter into the action's
// state (tools/patches.py _just_avoid_time). The parameter is in seconds; at 100% the game's own value stays,
// and at 0 (Off) there are no perfect dodges and no Flurry Rush.
float rt_just_avoid_time(float time) {
    int pct = g_settings.perfect_dodge_window;
    if (pct <= 0) return 0.0f;
    if (pct <= 100) return time;
    if (pct > PERFECT_DODGE_WINDOW_MAX) pct = PERFECT_DODGE_WINDOW_MAX;
    return time * ((float)pct / 100.0f);
}

// Perfect guard window: PlayerGuardJust::calc_ sets the guard-just flag while the action's TypeIndex 14 event runs. The
// game's own event covers frames 0 to 4 of the action (4 frames), and only that check is widened, never the TypeIndex 3
// attack check in the same action. The flag itself lives as long as the action does, so a window of the runtime's own
// counts game frames past the animation, under a hard 2-second cap.
void rt_guard_just_begin(void) {
    guard_just_frame = 0;
    guard_just_active = true;
    int pct = g_settings.perfect_guard_window;
    if (pct < 100) pct = 100;
    if (pct > PERFECT_GUARD_WINDOW_MAX) pct = PERFECT_GUARD_WINDOW_MAX;
    // (the game's 4 frames are 30 fps ones: at 60 or 120 fps the same time is 2 or 4 times as many game updates)
    double updates = ceil(4.0 * pct / 100.0 / framepace_frame_ratio());
    guard_just_until_frame = framepace_game_frame() + (uint64_t)updates;
    guard_just_until_ns = plat_now_ns() + 2000000000ull;  // (2 seconds at most: a longer one would never end)
}
void rt_guard_just_tick(void) {
    if (guard_just_active && guard_just_frame < 1e6f) guard_just_frame += framepace_frame_ratio();
}
int rt_guard_just_window(int original) {
    if (original & 1) return 1;  // (the tbz tests bit 0: any other value in the register is not "true")
    if (!guard_just_active) return 0;
    int pct = g_settings.perfect_guard_window;
    if (pct <= 100) return 0;
    if (pct > PERFECT_GUARD_WINDOW_MAX) pct = PERFECT_GUARD_WINDOW_MAX;
    return guard_just_frame <= 4.0f * (float)pct / 100.0f;
}

// The independent part of Perfect guard window: Player::isGuardJust's virtual entry (1.9.0 0x7000cec48c) reads only
// +0xc40 bit 5, PlayerGuardJust's TypeIndex 14 window, and this read is where the game asks for it. While the shield's
// guard state is set (+0xc40 bit 4; 0x7000cec320 clears it on leaving the guard) and the window has not ended, bit 5 is
// added for the original tbnz to take the guard-just branch: the window then outlasts the animation, but only with the
// shield held, and for 2 seconds at most. A player object outside the guest range answers 0, which reads as not guard-just.
uint32_t rt_guard_just_read(uint64_t player) {
    if (player < GUEST_LO || player >= GUEST_HI) return 0;
    uint32_t flags = *(volatile uint8_t *)(uintptr_t)(player + 0xc40);
    if ((flags & 0x10) == 0) return flags;  // (not in the shield's guard state: no guard-just to add)
    if (g_settings.perfect_guard_window > 100 && guard_just_until_frame != 0 &&
        framepace_game_frame() <= guard_just_until_frame && plat_now_ns() <= guard_just_until_ns) {
        flags |= 0x20;
    }
    return flags;
}

// Infinite arrows: the bow's shot takes its arrows off the pouch through one function, which returns before taking
// any (tools/patches.py _remove_arrows). One arrow is still needed to shoot.
int rt_infinite_arrows(void) { return g_settings.infinite_arrows; }

// Unlimited amiibo usage: every scan is the first of a new day to the game (tools/patches.py _amiibo_new_day), and the
// figure keeps its own serial number, which is also what ties Epona to it.
int rt_unlimited_amiibo(void) { return g_settings.unlimited_amiibo; }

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

// Master Mode's healing enemies (tools/patches.py _enemy_regen, #1429): each enemy counts down the time since it was
// last hit and then heals a share of its life at every turn. With the option on that turn never comes.
int rt_no_enemy_regen(void) { return g_settings.no_enemy_regen; }
// Bow Lift Smuggle Slide (tools/patches.py _blss): 1 = the ray Link casts ahead of him while he steps up hits the
// object he holds, as in 1.6.0, and he slides along with it; 0 = it misses it, as in 1.9.0, and he floats on the spot.
int rt_blss(void) { return g_settings.blss; }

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
