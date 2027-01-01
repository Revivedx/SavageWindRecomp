// Wind strength (runtime/wind.c): 100 % leaves the game's own bits, the rest scales what cloth and plants get.
// usage: test_wind
#include "../runtime/wind.c"
#include <stdio.h>

Settings g_settings;
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
uint64_t plat_now_ns(void) { return 1; }

static int fails, checks;
#define CHECK(x) (checks++, (x) ? 0 : (fails++, printf("FAILED line %d: %s\n", __LINE__, #x)))

static float look(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    u = rt_wind_look(u);
    memcpy(&f, &u, 4);
    return f;
}
static bool cloth(int percent, float x, float y, float z, float by) {
    float v[4] = {x, y, z, 7};
    g_settings.wind_strength = percent;
    rt_wind_cloth((uint64_t)(uintptr_t)v);
    return fabsf(v[0] - x * by) < 1e-5f && fabsf(v[1] - y * by) < 1e-5f && fabsf(v[2] - z * by) < 1e-5f && v[3] == 7;
}

int main(void) {
    g_settings.wind_strength = 100;
    // every kind of value comes back as it was, not only the numbers
    const uint32_t odd[] = {0, 0x80000000u, 1, 0x3eaaaaabu, 0x7f800000u, 0x7fc12345u, 0xff812345u};
    for (size_t i = 0; i < sizeof odd / sizeof *odd; i++) {
        CHECK(rt_wind_look(odd[i]) == odd[i]);
        uint32_t v[3] = {odd[i], odd[i], odd[i]}, was[3];
        memcpy(was, v, sizeof v);
        rt_wind_cloth((uint64_t)(uintptr_t)v);
        CHECK(!memcmp(v, was, sizeof v));
    }
    CHECK(cloth(50, 3, 0, -4, 0.5f) && cloth(200, 3, 0.5f, -4, 2) && cloth(400, 3, 0, -4, 4));
    CHECK(cloth(0, 3, 0, -4, 0.1f) && cloth(-5, 3, 0, -4, 0.1f) && cloth(9999, 3, 0, -4, 4));  // (never 0, never past 400 %)
    CHECK(cloth(400, 0, 0, 0, 4));  // (no wind stays no wind)
    g_settings.wind_strength = 400;
    CHECK(look(0.3f) == 0.6f && look(0) == 0);
    g_settings.wind_strength = 25;
    CHECK(look(0.3f) == 0.15f);
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
