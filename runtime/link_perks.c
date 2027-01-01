// What Link can do, changed by the player: Cheats, Accessibility and Gameplay options that game code patches ask for
// (tools/patches.py; the sites are optional groups in tools/game_sites.py, so a game version without one of them goes
// without that option).
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "event_flow.h"
#include "framepace.h"
#include "game_sites.h"
#include "gamelib.h"
#include "hle.h"
#include "rt.h"
#include "settings.h"

extern bool rt_sprinting(void);  // (free_sprint.c)

// Accessibility > No bullet time: drawing the bow in the air doesn't slow time down (_bullet_time_ok)
int rt_no_bullet_time(void) { return g_settings.no_bullet_time; }

// Gameplay > Skip cutscenes: a cutscene the game lets the player skip is skipped at once, without the button. state:
// what the game keeps about the skip prompt (1: a press shows it, 2: it is shown, 4: one press skips, 3: skip); the
// game sets 1 or 4 only while this cutscene can be skipped. Returns the state to go on with (_demo_skip_state).
uint32_t rt_demo_skip_state(uint32_t state) {
    if (g_settings.skip_cutscenes && (state == 1 || state == 2 || state == 4)) state = 3;
    else if (state != 3 || !framepace_in_event()) return state;
    event_waits_skipped();  // (also after the player's own skip)
    return state;
}

// Cheats > No slipping in the rain: wet walls hold as dry ones (_rain_slip)
int rt_no_rain_slip(void) { return g_settings.no_rain_slip; }

// Cheats > Call your horse from anywhere: whistling works with any saddle as with the Ancient Saddle (_horse_warp)
int rt_horse_call_anywhere(void) { return g_settings.horse_call_anywhere; }

// Cheats > Enemies chase farther. An enemy turns back when Link leaves its territory (TerritoryArea of its AI program,
// metres around where it was placed: 60 to 250 for most), and forgets Link past its LostDist (100 m, 30 m up or down).
// A parameter is read once, when the enemy appears, as a pointer to its number, so an enemy gets a pointer to one of ours
// from here, which holds the game's number or the longer one: the option works at once on those already there.
// (_enemy_float_param, _enemy_lost_range; without the sites nothing changes)
#define CHASE_RANGE 1500.0f
#define CHASE_HEIGHT 300.0f
#define TERRITORIES 32
static float g_territory[TERRITORIES];  // the game's numbers, each once
static float *g_territory_now;          // what the enemies read (guest memory)
static int g_nterritory;
static int g_chase_far = -1;
static pthread_mutex_t g_territory_lock = PTHREAD_MUTEX_INITIALIZER;
RT_ON_RESET(territory_reset) { g_nterritory = 0; g_territory_now = NULL; g_chase_far = -1; }

static float territory(float game) { return g_settings.enemies_chase_far && game > 0 && game < CHASE_RANGE ? CHASE_RANGE : game; }

// name: the CRC-32 of the parameter's name; ptr: where the game keeps its number
uint64_t rt_enemy_float_param(uint32_t name, uint64_t ptr) {
    if (name != 0x63aa494du || !ptr) return ptr;  // TerritoryArea
    float v;
    memcpy(&v, (const void *)(uintptr_t)ptr, sizeof v);
    pthread_mutex_lock(&g_territory_lock);
    if (!g_territory_now) g_territory_now = hle_alloc(sizeof g_territory);
    int i = 0;
    while (i < g_nterritory && g_territory[i] != v) i++;
    if (g_territory_now && i < TERRITORIES) {
        if (i == g_nterritory) g_territory[g_nterritory++] = v;
        g_territory_now[i] = territory(v);
        ptr = (uint64_t)(uintptr_t)&g_territory_now[i];
    }
    pthread_mutex_unlock(&g_territory_lock);
    return ptr;
}

// Has the enemy lost Link: v0 how far it sees Link, v1 and v2 how far below and above
void rt_enemy_lost_range(Cpu *c) {
    if (g_chase_far != g_settings.enemies_chase_far) {
        pthread_mutex_lock(&g_territory_lock);
        g_chase_far = g_settings.enemies_chase_far;
        for (int i = 0; i < g_nterritory; i++) g_territory_now[i] = territory(g_territory[i]);
        pthread_mutex_unlock(&g_territory_lock);
    }
    if (!g_settings.enemies_chase_far) return;
    union { uint32_t u; float f; } d = {.u = (uint32_t)c->v[0]}, lo = {.u = (uint32_t)c->v[1]}, hi = {.u = (uint32_t)c->v[2]};
    if (d.f > 0) d.f = fmaxf(d.f, CHASE_RANGE);
    lo.f = fminf(lo.f, -CHASE_HEIGHT), hi.f = fmaxf(hi.f, CHASE_HEIGHT);
    c->v[0] = d.u, c->v[1] = lo.u, c->v[2] = hi.u;
}

// Cheats > Cryonis blocks: how many can stand at once. The game keeps three links to its blocks and, for a fourth,
// takes the oldest one's place after breaking it (_cryonis_break). With a higher limit that block stays instead: its
// link is copied here, and only when there are too many of these does the oldest break. A link (+0 the actor's unit,
// +8 its id) to a block that is gone, broken by hand or left behind, no longer resolves, so it is dropped.
// x0: the rune, x1: the oldest block's link; brk: the game's own break; alive: does a link still resolve.
#define LINK_SIZE 16
static uint64_t g_ice;  // the links, oldest first (guest memory: the game's functions read them)
static int g_nice;
RT_ON_RESET(cryonis_reset) { g_nice = 0; }

void rt_cryonis_break(Cpu *c, uint64_t brk, uint64_t alive) {
    uint64_t rune = c->x[0], link = c->x[1];
    int keep = g_settings.cryonis_blocks > CRYONIS_MAX ? CRYONIS_MAX - 3 : g_settings.cryonis_blocks - 3;
    if (keep < 0) keep = 0;
    if (keep && !g_ice) g_ice = (uint64_t)(uintptr_t)hle_alloc((CRYONIS_MAX - 3 + 1) * LINK_SIZE);
    if (!g_ice) {  // (never raised in this session)
        guest_call(c, brk);
        return;
    }
    uint8_t *ice = (uint8_t *)(uintptr_t)g_ice;
    int n = 0;
    for (int i = 0; i < g_nice; i++) {
        c->x[0] = g_ice + (uint64_t)i * LINK_SIZE;
        guest_call(c, alive);
        if (!(c->x[0] & 1)) continue;
        if (n != i) memcpy(ice + n * LINK_SIZE, ice + i * LINK_SIZE, LINK_SIZE);
        n++;
    }
    memcpy(ice + n++ * LINK_SIZE, (const void *)(uintptr_t)link, LINK_SIZE);
    int drop = n > keep ? n - keep : 0;
    for (int i = 0; i < drop; i++) {
        c->x[0] = rune;
        c->x[1] = g_ice + (uint64_t)i * LINK_SIZE;
        guest_call(c, brk);
    }
    memmove(ice, ice + drop * LINK_SIZE, (size_t)(n - drop) * LINK_SIZE);
    g_nice = n - drop;
}

// Cheats > Running / Swimming / Climbing speed: what armor and meals make of Link's speed, scaled (_link_speed).
// Sprinting speed goes on top of Running speed's while he sprints.
float rt_link_speed(int kind, float rate) {
    if (kind == 0 && g_settings.sprint_speed != 100 && rt_sprinting()) rate = rate * (float)g_settings.sprint_speed / 100.0f;
    int pct = kind == 0 ? g_settings.run_speed : kind == 1 ? g_settings.swim_speed : g_settings.climb_speed;
    return pct > 0 && pct != 100 ? rate * (float)pct / 100.0f : rate;
}

// Cheats > Protection: Link has an armor effect at its highest level without wearing the armor. The game adds up what
// each worn piece gives when the armor changes (1.9.0 0x7000cda1dc) through one function per effect (_armor_resist):
// 0 heat, 1 cold, 2 fire, 3 ice, 4 electricity, 5 lightning. Fire also needs its set's bonus (_armor_fire_set).
#define RESIST_LEVEL 3
int rt_armor_resist(int kind) {
    static const bool *const on[] = {&g_settings.resist_heat, &g_settings.resist_cold, &g_settings.resist_fire,
                                     &g_settings.resist_ice, &g_settings.resist_shock, &g_settings.resist_shock};
    return *on[kind] ? RESIST_LEVEL : 0;
}

// The game thread, every frame in play (runtime/items.c rt_item_tick): an option changed, so the game adds the armor's
// effects up again. The guest CPU state is put back after.
static int g_resist_seen;
RT_ON_RESET(resist_reset) { g_resist_seen = 0; }
void rt_link_perks_tick(Cpu *c) {
    int now = 0;
    for (int k = 0; k < 5; k++) now |= (rt_armor_resist(k) != 0) << k;
    if (now == g_resist_seen || !g_site.armor_effects_update) return;
    extern uint64_t sw_get_player_actor(Cpu *);  // (runtime/quick_drop_action.c)
    Cpu *keep = malloc(sizeof *keep);
    if (!keep) return;
    memcpy(keep, c, sizeof *c);
    c->sp = (c->sp - 0x100) & ~15ull;
    uint64_t link = sw_get_player_actor(c);
    if (link) {
        c->x[0] = link;
        guest_call(c, g_site.armor_effects_update);
        g_resist_seen = now;
    }
    cpu_put_back(c, keep);
    free(keep);
}
