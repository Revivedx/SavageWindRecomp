// Video > Colour > Clarity (runtime/looks.c, runtime/nvn/vulkan/look_passes.h): the shader's own passes, run on the CPU over a
// made-up scene, against what Cemu's Clarity pack gives there. At most 1/255 off in any channel.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../runtime/looks.h"
#include "glsl.h"
#include "look_scene.h"

static int lk_tone;
#define FLOATS(X) X(bloom) X(ring_power) X(ring_inner) X(ring_outer) X(sharp_strength) X(sharp_limit) X(sharp_offset)         \
    X(exposure) X(gamma) X(bleach) X(defog) X(tone_saturation) X(black) X(white) X(strip_amount) X(strip_power)               \
    X(strip_negative) X(dye_amount) X(dye_light) X(dye_saturation) X(crush) X(saturation) X(scan_amount) X(scan_contrast)     \
    X(scan_saturation) X(scan_colour) X(film_power) X(film_contrast) X(film_gamma) X(film_curve) X(film_tone) X(film_amount)  \
    X(film_spread) X(film_fade) X(curve) X(vibrance)
#define BOOLS(X) X(ring_on) X(levels_on) X(exposed_on) X(film_on) X(lift_on) X(curve_on) X(vibrance_on)
#define VECTORS(X) X(fog) X(dye_rgb) X(lift) X(mid) X(gain) X(vibrance_rgb)
#define F(n) static float lk_##n;
#define B(n) static bool lk_##n;
#define V(n) static vec3 lk_##n;
FLOATS(F) BOOLS(B) VECTORS(V)
static const vec2 lk_px(1.0 / 1600, 1.0 / 900);
static bool fogging;
static vec3 fog_patch, fog_grey[12];
static vec3 lk_scene(vec2 uv) { return fogging ? fog_patch : test_scene(uv); }
#define FILM_PASS_SOURCE(...) __VA_ARGS__
#include "../runtime/nvn/vulkan/film_pass.h"
#define LOOK_GLSL(...) __VA_ARGS__
#include "../runtime/nvn/vulkan/look_passes.h"
#include "../runtime/nvn/vulkan/look_fog.h"

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

// The constants as the shader gets them (look_constants' text), read back into the names above
static void use(const Look *l) {
    static char text[8192];
    CHECK(look_constants(l, text, sizeof text) > 0, "%s: constants don't fit", l->id);
    CHECK(look_constants(l, text, 64) == -1, "%s: a short buffer isn't noticed", l->id);
    CHECK(look_constants(l, text, sizeof text) > 0, "%s: constants", l->id);
    int n = 0;
    for (char *s = strtok(text, "\n"); s; s = strtok(NULL, "\n"), n++) {
        char name[40], word[8];
        float a, b, c;
        if (sscanf(s, "const int lk_tone = %d;", &lk_tone) == 1) continue;
        if (sscanf(s, "const float lk_%39[a-z_] = %f;", name, &a) == 2) {
#define F2(n) if (!strcmp(name, #n)) { lk_##n = a; continue; }
            FLOATS(F2)
        } else if (sscanf(s, "const vec3 lk_%39[a-z_] = vec3(%f, %f, %f);", name, &a, &b, &c) == 4) {
#define V2(n) if (!strcmp(name, #n)) { lk_##n = vec3(a, b, c); continue; }
            VECTORS(V2)
        } else if (sscanf(s, "const bool lk_%39[a-z_] = %7[a-z];", name, word) == 2) {
#define B2(n) if (!strcmp(name, #n)) { lk_##n = !strcmp(word, "true"); continue; }
            BOOLS(B2)
        }
        CHECK(false, "%s: not read: %s", l->id, s);
    }
#define ONE(n) +1
    CHECK(n == 1 FLOATS(ONE) BOOLS(ONE) VECTORS(ONE), "%s: %d constants", l->id, n);
}

static const struct { const char *id; int at; float c[3]; } k_numbers[] = {
#include "look_numbers.inc"
};

// The fog under a look (look_fog.h) against the look over a scene with the fog already in it: how much each changes the picture
static float fog_off_mean;
static void fog(const Look *l) {
    fogging = true;
    for (int i = 0; i < 12; i++) fog_grey[i] = fog_look(vec3(fog_step(i)));
    static const float air[4][3] = {{0.9f, 1.2f, 1.6f}, {1.6f, 0.9f, 0.4f}, {0.10f, 0.14f, 0.25f}, {4, 3, 2}};
    float sum = 0, want = 0, most = 0, old = 0;
    int n = 0;
    for (int at = 0; at < 200; at++)
        for (int a = 0; a < 4; a++)
            for (float amount = 0; amount < 0.43f; amount += 0.14f) {
                vec3 shown = vec3(1) - exp(-(test_scene(test_at(at)))), light = vec3(1) - exp(-vec3(air[a][0], air[a][1], air[a][2]));
                vec3 c = fog_look(shown), clear = fog_unlook(c), right = fog_look(mix(shown, light, amount)) - c;
                vec3 made = fog_relook(mix(clear, light, amount), clear, c) - c, flat = mix(c, fog_look(light), amount) - c;
                if (amount == 0) { CHECK(dot(abs(made), vec3(1)) == 0, "%s: no fog, and the picture changes", l->id); continue; }
                float d = dot(abs(made - right), vec3(1)) / 3;
                sum += d, most = fmaxf(most, d), want += dot(abs(right), vec3(1)) / 3, old += dot(abs(flat - right), vec3(1)) / 3, n++;
            }
    fogging = false;
    printf("  %-18s the fog changes %.1f/255, %.1f off (at most %.1f; the look's colours mixed: %.1f off)\n", l->id, want / n * 255, sum / n * 255,
           most * 255, old / n * 255);
    CHECK(sum < want * 0.35f, "%s: the fog is off", l->id);  // (a colour the look took to black or white can't be read back)
    fog_off_mean = fmaxf(fog_off_mean, sum / want);
}

int main(void) {
    CHECK(!look_at(0) && !look_at(-1) && !look_at(look_count()), "Off or past the end is a look");
    CHECK(!strcmp(look_id(0), "off") && look_index("off") == 0 && look_index("no such look") == 0, "Off's name");
    for (int i = 1; i < look_count(); i++) {
        CHECK(look_index(look_id(i)) == i, "look %d isn't found by its name", i);
        const Look *l = look_at(i);
        CHECK((l->sharp_strength > 0) == (l->sharp_limit > 0), "%s: sharpening half set", l->id);
    }
    const char *last = "";
    int looks = 0;
    float worst = 0, all = 0;
    for (const auto &k : k_numbers) {
        int i = look_index(k.id);
        if (strcmp(last, k.id)) {
            if (looks && worst > 0) printf("  %-18s at most %.3f/255 off\n", last, worst * 255);
            last = k.id, worst = 0;
            CHECK(i, "%s: no such look", k.id);
            if (i) looks++, use(look_at(i)), fog(look_at(i));
        }
        if (!i) continue;
        vec2 uv = test_at(k.at);
        vec3 c = look_picture(uv, test_bloom(uv), true);
        float d = fmaxf(fabsf(c.r - k.c[0]), fmaxf(fabsf(c.g - k.c[1]), fabsf(c.b - k.c[2])));
        CHECK(d <= 1.0f / 255, "%s, place %d: %.5f %.5f %.5f, not %.5f %.5f %.5f", k.id, k.at, c.r, c.g, c.b, k.c[0], k.c[1], k.c[2]);
        worst = fmaxf(worst, d), all = fmaxf(all, d);
    }
    if (worst > 0) printf("  %-18s at most %.3f/255 off\n", last, worst * 255);
    printf("the fog under a look: at most %.0f%% off what the look makes of the same fog in the scene\n", fog_off_mean * 100);
    CHECK(looks == look_count() - 1, "%d looks have numbers, %d are offered", looks, look_count() - 1);
    printf("looks: %d as in Clarity, at most %.3f/255 off; %d bad\n", looks, all * 255, bad);
    return bad ? 1 : 0;
}
