// Draw distance's scales of the game's own numbers (runtime/draw_distance.c): Original keeps the game's bits, Medium
// and above reach further, the placement lists get more room (#1556).
// usage: test_draw_distance
#include "../runtime/draw_distance.c"
#include <stdio.h>

Settings g_settings;
GameSites g_site;
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
void *hle_alloc(size_t n) { (void)n; return NULL; }
void guest_call(Cpu *c, uint64_t a) { (void)c, (void)a; }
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
    CHECK(draw_distance_factor() > medium && far_factor() > medium_far && far_factor() <= FAR_MAX);
    CHECK(rt_grass_blade_slots(0x100) == BLADE_SLOTS_HIGH);
    CHECK(rt_placement_cap(0xd48) == 0xd48 * PLACEMENT_ROOM);
    CHECK(rt_placement_cap(0xd48) * 3 <= 0xffff);  // (a placed model's units keep their u16 index)
    CHECK(rt_placement_heap_extra() >= rt_placement_cap(MASS_HEAP) - MASS_HEAP && rt_placement_heap_extra() < 208u << 20);
    CHECK(rt_placement_pool_size(4096) == 8192 && rt_placement_pool_size(9000) == POOL_FIELD);
    CHECK(rt_placement_pool_size(20000) == 20000);  // (the overworld's: the game makes its own size)
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
