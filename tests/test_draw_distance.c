// Draw distance's scales of the game's own numbers (runtime/draw_distance.c): Original keeps the game's bits, Medium
// and above reach further, the placement lists get more room (#1556).
// usage: test_draw_distance
#include "../runtime/draw_distance.c"
#include <stdio.h>

Settings g_settings;
GameSites g_site;
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
static char text_buf[32];
void *hle_alloc(size_t n) { return n <= sizeof text_buf ? text_buf : NULL; }
static int names_read;
void guest_call(Cpu *c, uint64_t a) { (void)a; names_read++, c->preempt = 1, c->x[5] = 7, c->v[3] = 9; }
uint64_t framepace_script_now(void) { return 0; }

static int fails, checks;
#define CHECK(x) (checks++, (x) ? 0 : (fails++, printf("FAILED line %d: %s\n", __LINE__, #x)))
static uint32_t bits(float f) { union { float f; uint32_t u; } v = {.f = f}; return v.u; }
static float num(uint32_t u) { union { float f; uint32_t u; } v = {.u = u}; return v.f; }

int main(void) {
    const float dist[] = {30, 64, 150, 500, 999, 1500, 3000};
    for (int lv = 0; lv < DRAWDIST_COUNT; lv++) {
        g_settings.draw_distance = lv;
        int further = lv == DRAWDIST_MEDIUM || lv == DRAWDIST_HIGH;
        for (size_t i = 0; i < sizeof dist / sizeof *dist; i++) {
            uint32_t s = rt_traverse_scale(bits(1.0f), bits(dist[i]));
            if (lv == DRAWDIST_ORIGINAL) CHECK(s == bits(1.0f));
            if (further) CHECK(num(s) >= 1.0f && (dist[i] >= NEAR_MAX || num(s) > 1.0f));
        }
    }
    g_settings.draw_distance = DRAWDIST_MEDIUM;
    const float medium = draw_distance_factor(), medium_far = far_factor();
    g_settings.draw_distance = DRAWDIST_HIGH;
    CHECK(draw_distance_factor() > medium && far_factor() > medium_far && far_factor() == FAR_SAVAGE);
    CHECK(num(rt_traverse_scale(bits(1.0f), bits(3000))) == 2.0f && num(rt_traverse_scale(bits(1.0f), bits(150))) == 1.5f);
    CHECK(medium_far == medium && medium == 1.15f);
    CHECK(rt_grass_blade_slots(0x100) == BLADE_SLOTS_HIGH);
    // Grass distance High needs them with a nearer Draw distance too, and nothing else changes the game's number
    for (int lv = 0; lv < DRAWDIST_COUNT; lv++)
        for (int gd = 0; gd < GRASS_DIST_COUNT; gd++) {
            g_settings.draw_distance = lv, g_settings.grass_distance = gd;
            bool high = lv == DRAWDIST_HIGH || gd == GRASS_DIST_HIGH;
            CHECK(rt_grass_blade_slots(0x100) == (high ? BLADE_SLOTS_HIGH : 0x100u) && rt_grass_blade_cap() == (high ? 511u : 255u));
        }
    g_settings.grass_distance = GRASS_DIST_FOLLOW, g_settings.draw_distance = DRAWDIST_HIGH;
    CHECK(rt_placement_cap(0xd48) == 0xd48 * 3);  // (Savage: its far models reach 2x)
    CHECK(rt_placement_cap(0xd48) * 3 <= 0xffff);  // (a placed model's units keep their u16 index)
    CHECK(rt_placement_heap_extra() >= rt_placement_cap(MASS_HEAP) - MASS_HEAP && rt_placement_heap_extra() < 208u << 20);
    CHECK(rt_placement_pool_size(4096) == POOL_FIELD && rt_placement_pool_size(3000) == 9000);  // (a dungeon: never past it)
    CHECK(rt_placement_pool_size(20000) == 20000);  // (the overworld's: the game makes its own size)
    // room that follows the distance, inside what the heap has under its limit and the units' index
    CHECK(placement_room(1.0f) == 2 && placement_room(1.5f) == 2 && placement_room(2.0f) == 3 && placement_room(3.0f) == 4);
    CHECK(0xd48 * placement_room(8.0f) * 3 <= 0xffff && (placement_room(8.0f) - 1) * MASS_HEAP + 0x200000u < 208u << 20);
    // a near tree goes back to its distant one with more than the camera's turn round the player between the two
    g_settings.draw_distance = DRAWDIST_ORIGINAL;
    CHECK(rt_tree_margin(bits(120.0f), bits(1.0f)) == bits(121.0f));
    g_settings.draw_distance = DRAWDIST_HIGH;
    CHECK(num(rt_tree_margin(bits(120.0f), bits(1.0f))) >= 120.0f + 12.0f);
    // new objects: the game's fade at Original and while many wait, a slower one at a longer distance
    static uint8_t mass[0x300];
    const uint64_t m = (uint64_t)(uintptr_t)mass;
    float *speed = (float *)(mass + 0x98);
    uint32_t *fading = (uint32_t *)(mass + 0x120 + 0x70);
    *speed = 0.2f;
    g_settings.draw_distance = DRAWDIST_ORIGINAL;
    rt_placement_fade(m, 1);
    CHECK(*speed == 0.2f);
    g_settings.draw_distance = DRAWDIST_HIGH;
    rt_placement_fade(m, 1);
    CHECK(*speed > 0.03f && *speed < 0.04f);
    *fading = FADE_BUSY;
    rt_placement_fade(m, 1);
    CHECK(*speed == 0.2f);
    *fading = 0;
    rt_placement_fade(m, 1);
    CHECK(*speed < 0.04f);
    for (int lv = 0; lv < DRAWDIST_COUNT; lv++) {  // (every other level: the game's)
        if (lv == DRAWDIST_HIGH) continue;
        g_settings.draw_distance = lv;
        rt_placement_fade(m, 1);
        CHECK(*speed == 0.2f);
    }
    // the cells where animals and enemies spawn: the game's own distance at Savage, the others as they were
    g_settings.draw_distance = DRAWDIST_HIGH;
    t_cell = true;
    CHECK(rt_traverse_scale(bits(1.0f), bits(150)) == bits(1.0f));
    t_cell = false;
    CHECK(num(rt_traverse_scale(bits(1.0f), bits(150))) > 1.0f);
    g_settings.draw_distance = DRAWDIST_MEDIUM;
    t_cell = true;
    CHECK(rt_traverse_scale(bits(1.0f), bits(150)) == bits(1.15f));
    t_cell = false;
    // Savage reads no object's name (#1947), and one at 1000 m, as the dragons' targets are, stays at the game's distance.
    // Medium does read them, for the creatures.
    static uint64_t guest_stack[256], object[16];
    static Cpu cpu;
    g_site.byml_get_string = g_site.byml_sstr_vt = 1;
    cpu.sp = (uint64_t)(uintptr_t)(guest_stack + 200);
    cpu.x[0] = (uint64_t)(uintptr_t)object;
    rt_traverse_obj(&cpu);
    g_settings.draw_distance = DRAWDIST_HIGH;
    CHECK(rt_traverse_scale(bits(1.0f), bits(1000)) == bits(1.0f));
    CHECK(num(rt_traverse_scale(bits(1.0f), bits(150))) == 1.5f && num(rt_traverse_scale(bits(1.0f), bits(3000))) == 2.0f);
    CHECK(!names_read);
    g_settings.draw_distance = DRAWDIST_MEDIUM;
    rt_traverse_scale(bits(1.0f), bits(150));
    CHECK(names_read == 1);
    CHECK(cpu.preempt == 1 && cpu.x[5] == 0 && cpu.v[3] == 0);  // (a hand-over asked for during the call stays asked)
    // the count of the objects left out
    rt_log_bytes = 0;
    for (uint32_t i = 0; i < 40; i++) rt_placement_add(6, i < 35 ? i : 35, 35);
    rt_placement_add(6, 0, 35);
    CHECK(!draw_trial_step(1));
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
