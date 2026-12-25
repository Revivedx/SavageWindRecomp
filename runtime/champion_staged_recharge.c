// Staged recharge for the three multi-charge Champion abilities
// (Revali's Gale, Daruk's Protection, Urbosa's Fury) on BotW 1.9.0.
// Mipha's Grace (single charge) is left untouched.
//
// Also Cheats > Champion abilities no cooldown (champion_no_cd), all four: the recharge timer a use starts is cut to
// its last moment, so the game itself ends it, as it does any recharge, a frame or so later.
//
// Verified against Switch 1.9.0 main:
//   - Player charge counts:  +0x1ccc (wind), +0x1cd0 (electric), +0x1cd4 (fire)
//   - Player recharge timers:
//       wind:     +0x1df8 (cur), +0x1dfc (max), +0x1e00 (rate)
//       fire:     +0x1e04 (cur), +0x1e08 (max), +0x1e0c (rate)
//       electric: +0x1e10 (cur), +0x1e14 (max), +0x1e18 (rate)
//       water:    +0x1e1c (cur): the one Mipha's own "can this be used" check (hero_soul_water) reads
//   - Native rate is dynamically maintained by the game (-1.0 normal, -3.0 DLC+ or
//     Hyrule Castle, -9.0 both) at 0x7000cd98e0..0x7000cd99c0.
//   - Vanilla only starts a cooldown when the last charge is spent, at which point it
//     immediately resets the stored charge count back to 3 while blocking use until the
//     full timer reaches <= FLT_EPSILON (0x34000000).
//
// Staged recharge behavior:
//   - When 1 or 2 charges remain, count down a per-charge timer (1/3 of vanilla total)
//     at the game's live DLC+/Castle rate and increment charges one at a time.
//   - When the final charge is spent, intercept the vanilla depletion timer: carry over
//     any in-progress partial recharge time (or clamp to one slot duration), hold charges
//     at 1 while depleted, and resume background 1 -> 2 -> 3 recovery once the first
//     charge comes back online.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cpu.h"
#include "framepace.h"
#include "game_sites.h"
#include "hle.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

#define CHAMP_MAX_CHARGES 3
#define CHAMP_TIMER_EPS   1.0e-5f

extern const char *g_game_version;
extern uint64_t sw_get_player_actor(Cpu *cpu);

typedef struct {
    const char *name;
    uint32_t charges_off;
    uint32_t timer_off;
    uint32_t max_off;
    uint32_t rate_off;
    float slot_sec;  // Base seconds per single charge (1/3 of vanilla full recharge)
} ChampDesc;

static const ChampDesc k_champs[3] = {
    {"wind",     0x1ccc, 0x1df8, 0x1dfc, 0x1e00, 120.0f},  // Revali's Gale: 2m (DLC+ 40s)
    {"fire",     0x1cd4, 0x1e04, 0x1e08, 0x1e0c, 360.0f},  // Daruk's Protection: 6m (DLC+ 2m)
    {"electric", 0x1cd0, 0x1e10, 0x1e14, 0x1e18, 240.0f},  // Urbosa's Fury: 4m (DLC+ 1m20s)
};

typedef struct {
    bool initialized;
    bool partial_active;
    bool depleted_staged;
    float partial_rem;
    int32_t prev_charges;
} ChampState;

static ChampState g_champ_state[3];
static uint64_t g_champ_last_ns;
static uint64_t g_champ_last_player;

static void champ_clear_state(void) {
    memset(g_champ_state, 0, sizeof g_champ_state);
    g_champ_last_ns = 0;
    g_champ_last_player = 0;
}

RT_ON_RESET(champion_staged_reset) {
    champ_clear_state();
}

// The actor comes from the game on this very tick, which Link's own code calls, so it is there: only the address is
// checked. Asking Windows whether its memory is committed (plat_committed_range) took about 5 ms every frame (#1887).
static bool champ_player_ok(uint64_t player) { return player >= GUEST_LO && player < GUEST_HI - 0x1e30; }

#define CHAMP_NO_CD_LEFT 0.01f  // seconds of a recharge left with champion_no_cd
#define CHAMP_WATER_TIMER 0x1e1c

static void champ_no_cooldown(uint64_t player) {
    static const uint32_t timer_off[4] = {0x1df8, 0x1e04, 0x1e10, CHAMP_WATER_TIMER};
    for (int i = 0; i < 4; i++) {
        volatile float *timer = (volatile float *)(uintptr_t)(player + timer_off[i]);
        if (isfinite(*timer) && *timer > CHAMP_NO_CD_LEFT) *timer = CHAMP_NO_CD_LEFT;
    }
}

void rt_champion_staged_tick(Cpu *c) {
    if (!g_settings.champion_staged_recharge && !g_settings.champion_no_cd) {
        if (g_champ_last_player || g_champ_last_ns) champ_clear_state();
        return;
    }
    if (!g_game_version || strcmp(g_game_version, "1.9.0") != 0) return;

    uint64_t now = plat_now_ns();
    if (framepace_menu_ui() || framepace_title_ui() || framepace_loading_ui()) {
        g_champ_last_ns = now;
        return;
    }

    float dt = 0.0f;
    if (g_champ_last_ns && now > g_champ_last_ns) {
        dt = (float)((double)(now - g_champ_last_ns) * 1e-9);
        if (dt > 0.25f) dt = 0.25f;
    }
    g_champ_last_ns = now;

    int pct = g_settings.game_speed;
    if (pct >= 50 && pct <= 200 && pct != 100) dt *= (float)pct / 100.0f;

    if (!c || c->sp < GUEST_LO + 0x300 || c->sp > GUEST_HI) return;
    Cpu scratch = *c;
    scratch.sp = (scratch.sp - 0x200) & ~15ull;
    uint64_t player = sw_get_player_actor(&scratch);
    if (!champ_player_ok(player)) {
        g_champ_last_player = 0;
        return;
    }

    if (g_settings.champion_no_cd) {  // (nothing left to stage)
        champ_no_cooldown(player);
        champ_clear_state();
        return;
    }

    if (player != g_champ_last_player) {
        memset(g_champ_state, 0, sizeof g_champ_state);
        g_champ_last_player = player;
    }

    for (int i = 0; i < 3; i++) {
        const ChampDesc *d = &k_champs[i];
        ChampState *st = &g_champ_state[i];

        volatile int32_t *p_charges = (volatile int32_t *)(uintptr_t)(player + d->charges_off);
        volatile float   *p_timer   = (volatile float   *)(uintptr_t)(player + d->timer_off);
        volatile float   *p_max     = (volatile float   *)(uintptr_t)(player + d->max_off);
        volatile float   *p_rate    = (volatile float   *)(uintptr_t)(player + d->rate_off);

        int32_t charges = *p_charges;
        float timer     = *p_timer;
        float rate      = *p_rate;
        if (!isfinite(timer)) continue;

        // Native rate at +0x1e00/+0x1e0c/+0x1e18 is -1.0 (normal), -3.0 (DLC+ or Castle), -9.0 (both).
        float speed = (isfinite(rate) && rate < -0.1f && rate > -20.0f) ? -rate : 1.0f;

        if (timer > CHAMP_TIMER_EPS) {
            if (!st->depleted_staged) {
                float target = (timer < d->slot_sec) ? timer : d->slot_sec;
                if (st->initialized && st->partial_active && st->partial_rem > 0.0f && st->partial_rem < d->slot_sec) {
                    target = st->partial_rem;
                    if (target < 0.25f) target = 0.25f;
                }
                *p_timer = target;
                *p_max = d->slot_sec;
                *p_charges = 1;
                st->depleted_staged = true;
                st->partial_active = false;
                st->partial_rem = 0.0f;
                st->prev_charges = 1;
                st->initialized = true;
                LOG("[champion-staged] %s depleted -> 1st charge in %.1fs (rate %.1fx)\n", d->name, target, speed);
            } else {
                if (charges != 1) *p_charges = 1;
                if (timer > d->slot_sec + 1.0f) {
                    *p_timer = d->slot_sec;
                    *p_max = d->slot_sec;
                }
            }
            continue;
        }

        if (st->depleted_staged) {
            *p_charges = 1;
            st->depleted_staged = false;
            st->partial_active = true;
            st->partial_rem = d->slot_sec;
            st->prev_charges = 1;
            st->initialized = true;
            LOG("[champion-staged] %s ready (1/%d), next in %.1fs (rate %.1fx)\n",
                d->name, CHAMP_MAX_CHARGES, d->slot_sec, speed);
            continue;
        }

        if (charges >= CHAMP_MAX_CHARGES || charges <= 0) {
            st->partial_active = false;
            st->partial_rem = 0.0f;
            st->prev_charges = charges;
            st->initialized = true;
            continue;
        }

        if (!st->initialized || !st->partial_active || charges > st->prev_charges) {
            st->partial_active = true;
            st->partial_rem = d->slot_sec;
        }

        st->partial_rem -= dt * speed;
        if (st->partial_rem <= 0.0f) {
            charges += 1;
            *p_charges = charges;
            LOG("[champion-staged] %s recovered -> %d/%d\n", d->name, charges, CHAMP_MAX_CHARGES);
            if (charges >= CHAMP_MAX_CHARGES) {
                st->partial_active = false;
                st->partial_rem = 0.0f;
            } else {
                st->partial_rem += d->slot_sec;
                if (st->partial_rem <= 0.0f) st->partial_rem = d->slot_sec;
            }
        }
        st->prev_charges = charges;
        st->initialized = true;
    }
}
