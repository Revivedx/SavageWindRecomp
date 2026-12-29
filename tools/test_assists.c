// Synthetic unit tests for runtime/assists.c (including stamina_drain multiplier, #968).
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "settings.h"

Settings g_settings = {.weapon_wear = 100, .damage_taken = 100, .damage_dealt = 100, .stamina_drain = 100};

uint64_t plat_now_ns(void) { return 0; }  // (assists.c times Link's last damage for the Dynamic HUD)
uint64_t framepace_game_frame(void) { return 0; }  // (assists.c counts the guard window in the game's frames)
float framepace_frame_ratio(void) { return 1; }

uint32_t rt_stamina(uint32_t oldv, uint32_t newv);
uint32_t rt_bow_slow_cost(uint32_t cost);
int32_t rt_link_life(int32_t oldv, int32_t newv);
uint32_t rt_life_cost(uint32_t cost, int32_t life, int whose);
int rt_cook_great_success(void);
int rt_blss(void);

static uint32_t f2u(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static float u2f(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static int checks, fails;
static void check(bool ok, const char *name) {
    checks++;
    if (!ok) {
        fails++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

int main(void) {
    // 100% passthrough
    g_settings.stamina_drain = 100;
    g_settings.infinite_stamina = false;
    check(rt_stamina(f2u(100.0f), f2u(90.0f)) == f2u(90.0f), "100% drain exact passthrough");

    // 50% drain: 100 -> 90 becomes 100 -> 95
    g_settings.stamina_drain = 50;
    check(fabsf(u2f(rt_stamina(f2u(100.0f), f2u(90.0f))) - 95.0f) < 1e-5f, "50% drain halves loss");

    // 25% drain: 100 -> 80 becomes 100 -> 95
    g_settings.stamina_drain = 25;
    check(fabsf(u2f(rt_stamina(f2u(100.0f), f2u(80.0f))) - 95.0f) < 1e-5f, "25% drain quarters loss");

    // 200% drain: 100 -> 90 becomes 100 -> 80, and clamps at 0.0f
    g_settings.stamina_drain = 200;
    check(fabsf(u2f(rt_stamina(f2u(100.0f), f2u(90.0f))) - 80.0f) < 1e-5f, "200% drain doubles loss");
    check(fabsf(u2f(rt_stamina(f2u(5.0f), f2u(1.0f))) - 0.0f) < 1e-5f, "200% drain clamps at 0");

    // The bow's slow motion in midair costs the same at every value, alone and with another cost in the same frame (D1963)
    static const int pcts[] = {25, 50, 75, 100, 150, 200, 300, 400};
    for (size_t i = 0; i < sizeof pcts / sizeof *pcts; i++) {
        g_settings.stamina_drain = pcts[i];
        const float bow = u2f(rt_bow_slow_cost(f2u(6.0f)));
        check(fabsf(u2f(rt_stamina(f2u(500.0f), f2u(500.0f - bow))) - 494.0f) < 1e-3f, "bow: the game's own cost");
        const float both = 500.0f - 6.0f - 2.0f * (float)pcts[i] / 100.0f;
        check(fabsf(u2f(rt_stamina(f2u(500.0f), f2u(500.0f - bow - 2.0f))) - both) < 1e-3f, "bow beside another cost");
        // ... and it empties the wheel, for the game to end the slow motion (its drain is clamped at 0: #1530)
        for (int fps = 30; fps <= 120; fps *= 2) {
            float left = 100.0f;
            int frames = 0;
            const float cost = u2f(rt_bow_slow_cost(f2u(180.0f / (float)fps)));
            while (left > 0.0f && frames < 1000) {
                const float next = left - cost;
                left = u2f(rt_stamina(f2u(left), f2u(next < 0.0f ? 0.0f : next))), frames++;
            }
            check(left == 0.0f, "bow: the wheel ends empty");
            if (pcts[i] == 25 || pcts[i] == 100 || pcts[i] == 400)
                printf("bow, %d%%, %d fps: 100 units last %.3f s\n", pcts[i], fps, (float)frames / (float)fps);
        }
    }
    g_settings.stamina_drain = 100;
    check(rt_bow_slow_cost(f2u(6.1f)) == f2u(6.1f), "bow at 100%: exact passthrough");
    g_settings.stamina_drain = 200;

    // Recovery (new > old) is never scaled
    check(rt_stamina(f2u(50.0f), f2u(80.0f)) == f2u(80.0f), "recovery passes through unchanged");

    // Infinite stamina overrides drain multiplier
    g_settings.infinite_stamina = true;
    check(rt_stamina(f2u(100.0f), f2u(90.0f)) == f2u(100.0f), "infinite_stamina blocks drain");

    // Damage multipliers sanity
    g_settings.damage_taken = 50;
    check(rt_link_life(20, 12) == 16, "50% damage_taken");
    g_settings.damage_dealt = 200;
    check(rt_life_cost(10, 100, 0) == 20, "200% damage_dealt");

    // Cooking great success: off unless the option is on
    g_settings.cook_great_success = false;
    check(rt_cook_great_success() == 0, "cooking great success off");
    g_settings.cook_great_success = true;
    check(rt_cook_great_success() == 1, "cooking great success on");

    // Bow Lift Smuggle Slide: the game's own ray unless the option is on
    g_settings.blss = false;
    check(rt_blss() == 0, "BLSS off");
    g_settings.blss = true;
    check(rt_blss() == 1, "BLSS on");

    printf("test_assists: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
