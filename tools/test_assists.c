// Synthetic unit tests for runtime/assists.c (including stamina_drain multiplier, #968).
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "settings.h"

Settings g_settings = {.weapon_wear = 100, .damage_taken = 100, .damage_dealt = 100, .stamina_drain = 100};

static uint64_t fake_now_ns = 1000000000ull;
uint64_t plat_now_ns(void) { return fake_now_ns; }  // (assists.c times Link's last damage and auto-parry trigger)

uint32_t rt_stamina(uint32_t oldv, uint32_t newv);
int32_t rt_link_life(int32_t oldv, int32_t newv);
uint32_t rt_life_cost(uint32_t cost, int32_t life, int whose);
int rt_cook_great_success(void);
int rt_auto_parry_check(uint64_t player, uint32_t flags_c40);
int rt_auto_parry_hit(uint64_t player, uint32_t flags_c40);
void rt_auto_parry_on_enter(void);
int rt_auto_parry_trig_active(void);
int rt_auto_dodge_pick_dir_for_test(const char *atk);
int rt_auto_dodge_trig_active(void);
int rt_auto_dodge_consume_dir(void);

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

    // Auto shield parry: requires option on and guarding bit (0x10), arms Shield bash trigger until enter or timeout
    g_settings.auto_shield_parry = false;
    check(rt_auto_parry_check(0, 0x10) == 0, "auto parry off ignores guard");
    check(rt_auto_parry_trig_active() == 0, "auto parry off does not arm trigger");

    g_settings.auto_shield_parry = true;
    check(rt_auto_parry_check(0, 0x00) == 0, "auto parry requires guarding bit");
    check(rt_auto_parry_trig_active() == 0, "not guarding does not arm trigger");

    check(rt_auto_parry_check(0, 0x10) == 1, "auto parry triggers while guarding");
    check(rt_auto_parry_trig_active() == 1, "auto parry arms Shield bash trigger");
    rt_auto_parry_on_enter();
    check(rt_auto_parry_trig_active() == 0, "PlayerGuardJust enter clears trigger");
    check(rt_auto_parry_check(0, 0x08) == 1, "auto parry protects during recovery while ZL held");
    check(rt_auto_parry_check(0, 0x00) == 0, "recovery protection stops when ZL released");

    check(rt_auto_parry_hit(0, 0x10) == 1, "auto parry hit bypasses Daruk while guarding");
    check(rt_auto_parry_trig_active() == 1, "auto parry hit arms trigger");
    fake_now_ns += 50ull * 1000000ull;
    check(rt_auto_parry_trig_active() == 1, "trigger stays active within 100ms window");
    fake_now_ns += 100ull * 1000000ull;
    check(rt_auto_parry_trig_active() == 0, "trigger expires after 100ms timeout");
    fake_now_ns += 600ull * 1000000ull;
    check(rt_auto_parry_check(0, 0x08) == 0, "recovery protection expires after 600ms");

    // Auto perfect dodge: attack type -> dodge direction mapping and default disarmed state
    check(rt_auto_dodge_pick_dir_for_test("Left") == 1, "Left attack -> BackJump");
    check(rt_auto_dodge_pick_dir_for_test("Right") == 1, "Right attack -> BackJump");
    check(rt_auto_dodge_pick_dir_for_test("Clap") == 1, "Clap attack -> BackJump");
    check(rt_auto_dodge_pick_dir_for_test("Upper") == 2, "Upper attack -> SideStep");
    check(rt_auto_dodge_pick_dir_for_test("Lower") == 2, "Lower attack -> SideStep");
    check(rt_auto_dodge_pick_dir_for_test("Stab") == 2, "Stab attack -> SideStep");
    check(rt_auto_dodge_pick_dir_for_test("Rush") == 2, "Rush attack -> SideStep");
    check(rt_auto_dodge_pick_dir_for_test("Dive") == 2, "Dive attack -> SideStep");
    g_settings.auto_perfect_dodge = false;
    check(rt_auto_dodge_trig_active() == 0, "auto dodge disarmed by default");
    check(rt_auto_dodge_consume_dir() == 0, "auto dodge consume returns 0 when disarmed");

    printf("test_assists: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
