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
//   - MainScreen_00 (vtable 0x7001cf4c20) holds 4 Pa_SinJu_ HUD widgets at +0x3dc0..+0x3dd8
//     (vtable 0x7001ce40c0; ability type at +0x130: 0=fire, 1=water, 2=wind, 3=electric).
//   - Pa_SinJu_::calc (0x7000dd73e8) only updates T_Num_00 on a charge increase when
//     |cur_timer - prev_timer| > FLT_EPSILON. Seeding (+0x138, +0x13c) with
//     (charges - 1, 1.0f) lets the game's own UI thread refresh T_Num_00 cleanly.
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

#define CHAMP_MAX_CHARGES       3
#define CHAMP_TIMER_EPS         1.0e-5f
#define CHAMP_POLL_NS           500000000ULL   // 2 Hz (500 ms) poll for staged recharge
#define CHAMP_NO_CD_POLL_NS     100000000ULL   // 10 Hz (100 ms) poll for no-cooldown cheat
#define CHAMP_PLAYER_RECHECK_NS 5000000000ULL  // Re-verify player actor pointer every 5 s (and after menu/loading)

#define MAIN_SCREEN_VTABLE      0x7001cf4c20ULL
#define PA_SINJU_VTABLE         0x7001ce40c0ULL

extern const char *g_game_version;
extern uint64_t sw_get_player_actor(Cpu *cpu);

typedef struct {
    const char *name;
    uint32_t charges_off;
    uint32_t timer_off;
    uint32_t max_off;
    uint32_t rate_off;
    float slot_sec;    // Base seconds per single charge (1/3 of vanilla full recharge)
    int32_t hud_type;  // Pa_SinJu_ +0x130: 0=fire, 1=water, 2=wind, 3=electric
} ChampDesc;

static const ChampDesc k_champs[3] = {
    {"wind",     0x1ccc, 0x1df8, 0x1dfc, 0x1e00, 120.0f, 2},  // Revali's Gale: 2m (DLC+ 40s)
    {"fire",     0x1cd4, 0x1e04, 0x1e08, 0x1e0c, 360.0f, 0},  // Daruk's Protection: 6m (DLC+ 2m)
    {"electric", 0x1cd0, 0x1e10, 0x1e14, 0x1e18, 240.0f, 3},  // Urbosa's Fury: 4m (DLC+ 1m20s)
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
static uint64_t g_champ_last_player_vt;
static uint64_t g_champ_player_check_ns;
static bool g_champ_player_verified;

static uint64_t g_champ_last_poll_ns;
static int g_champ_busy;

static __thread uint32_t s_champ_skip;
static __thread uint32_t s_champ_stride;

static void champ_clear_state(void) {
    memset(g_champ_state, 0, sizeof g_champ_state);
    g_champ_last_ns = 0;
    g_champ_last_player = 0;
    g_champ_last_player_vt = 0;
    g_champ_player_check_ns = 0;
    g_champ_player_verified = false;
    __atomic_store_n(&g_champ_last_poll_ns, 0, __ATOMIC_RELEASE);
}

RT_ON_RESET(champion_staged_reset) {
    champ_clear_state();
    __atomic_store_n(&g_champ_busy, 0, __ATOMIC_RELEASE);
}

static bool champ_readable(uint64_t addr, uint64_t size) {
    if (addr < GUEST_LO || addr + size > GUEST_HI || addr + size < addr) return false;
    uint64_t a = 0, e = 0;
    return plat_committed_range(addr, addr + size, &a, &e) && a == addr && e >= addr + size;
}

// Nudge Pa_SinJu_::calc to refresh T_Num_00 on the next UI frame when charges increase
// while the native depletion timer is already 0 (1 -> 2 or 2 -> 3).
static void champ_notify_hud(int32_t hud_type, int32_t new_charges) {
    if (!g_site.screen_mgr || !champ_readable(g_site.screen_mgr, 8)) return;
    uint64_t mgr = *(volatile uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!champ_readable(mgr, 0x38)) return;

    uint32_t count = *(volatile uint32_t *)(uintptr_t)(mgr + 0x28);
    uint64_t arr   = *(volatile uint64_t *)(uintptr_t)(mgr + 0x30);
    if (!count || count > 256 || !champ_readable(arr, (uint64_t)count * 8)) return;

    for (uint32_t i = 0; i < count; i++) {
        uint64_t scr = *(volatile uint64_t *)(uintptr_t)(arr + (uint64_t)i * 8);
        if (!champ_readable(scr, 0x3de0)) continue;
        if (*(volatile uint64_t *)(uintptr_t)scr != MAIN_SCREEN_VTABLE) continue;

        for (int k = 0; k < 4; k++) {
            uint64_t sinju = *(volatile uint64_t *)(uintptr_t)(scr + 0x3dc0 + (uint64_t)k * 8);
            if (!champ_readable(sinju, 0x1d8)) continue;
            if (*(volatile uint64_t *)(uintptr_t)sinju != PA_SINJU_VTABLE) continue;
            if (*(volatile int32_t *)(uintptr_t)(sinju + 0x130) != hud_type) continue;

            uint32_t prev_c = (new_charges > 0) ? (uint32_t)(new_charges - 1) : 0u;
            uint64_t packed = ((uint64_t)0x3f800000ULL << 32) | (uint64_t)prev_c;  // {prev_c, 1.0f}
            *(volatile uint64_t *)(uintptr_t)(sinju + 0x138) = packed;
            return;
        }
        return;
    }
}

#define CHAMP_NO_CD_LEFT  0.01f  // seconds of a recharge left with champion_no_cd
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
        if (__atomic_load_n(&g_champ_last_poll_ns, __ATOMIC_RELAXED) || g_champ_last_player) {
            if (!__atomic_exchange_n(&g_champ_busy, 1, __ATOMIC_ACQUIRE)) {
                champ_clear_state();
                __atomic_store_n(&g_champ_busy, 0, __ATOMIC_RELEASE);
            }
        }
        return;
    }

    // Thread-local adaptive stride: skips plat_now_ns() and shared atomics on hot call paths.
    uint32_t stride = s_champ_stride ? s_champ_stride : 1u;
    if (++s_champ_skip < stride) return;
    s_champ_skip = 0;

    if (!c || c->sp < GUEST_LO + 0x300 || c->sp > GUEST_HI) return;

    uint64_t poll_ns = g_settings.champion_no_cd ? CHAMP_NO_CD_POLL_NS : CHAMP_POLL_NS;
    uint64_t now = plat_now_ns();
    uint64_t prev_poll = __atomic_load_n(&g_champ_last_poll_ns, __ATOMIC_RELAXED);
    if (prev_poll && now >= prev_poll && (now - prev_poll) < poll_ns) {
        if (stride < 512u) s_champ_stride = stride << 1;
        return;
    }
    if (prev_poll && now >= prev_poll && (now - prev_poll) > poll_ns * 2ULL && stride > 1u) {
        s_champ_stride = stride >> 1;
    }

    if (__atomic_exchange_n(&g_champ_busy, 1, __ATOMIC_ACQUIRE)) return;

    prev_poll = __atomic_load_n(&g_champ_last_poll_ns, __ATOMIC_RELAXED);
    if (prev_poll && now >= prev_poll && (now - prev_poll) < poll_ns) goto done;
    __atomic_store_n(&g_champ_last_poll_ns, now, __ATOMIC_RELEASE);

    if (!g_game_version || strcmp(g_game_version, "1.9.0") != 0) goto done;

    if (framepace_menu_ui() || framepace_title_ui() || framepace_loading_ui()) {
        g_champ_last_ns = now;
        g_champ_player_verified = false;
        goto done;
    }

    float dt = 0.0f;
    if (g_champ_last_ns && now > g_champ_last_ns) {
        dt = (float)((double)(now - g_champ_last_ns) * 1e-9);
        if (dt > 1.5f) dt = 1.5f;
    }
    g_champ_last_ns = now;

    int pct = g_settings.game_speed;
    if (pct >= 50 && pct <= 200 && pct != 100) dt *= (float)pct / 100.0f;

    bool need_verify = !g_champ_player_verified || !g_champ_last_player ||
                       now < g_champ_player_check_ns ||
                       (now - g_champ_player_check_ns) >= CHAMP_PLAYER_RECHECK_NS;
    if (!need_verify && *(volatile uint64_t *)(uintptr_t)g_champ_last_player != g_champ_last_player_vt) {
        need_verify = true;
    }

    uint64_t player = g_champ_last_player;
    if (need_verify) {
        Cpu scratch = *c;
        scratch.sp = (scratch.sp - 0x200) & ~15ull;
        player = sw_get_player_actor(&scratch);
        if (!champ_readable(player, 0x1e30)) {
            g_champ_last_player = 0;
            g_champ_last_player_vt = 0;
            g_champ_player_verified = false;
            goto done;
        }
        if (player != g_champ_last_player) {
            memset(g_champ_state, 0, sizeof g_champ_state);
            g_champ_last_player = player;
        }
        g_champ_last_player_vt = *(volatile uint64_t *)(uintptr_t)player;
        g_champ_player_check_ns = now;
        g_champ_player_verified = true;
    }

    if (g_settings.champion_no_cd) {  // (nothing left to stage)
        champ_no_cooldown(player);
        memset(g_champ_state, 0, sizeof g_champ_state);
        g_champ_last_ns = 0;
        goto done;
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
            champ_notify_hud(d->hud_type, charges);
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

done:
    __atomic_store_n(&g_champ_busy, 0, __ATOMIC_RELEASE);
}
