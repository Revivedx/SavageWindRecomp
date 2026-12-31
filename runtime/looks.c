#include "looks.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// The numbers of the presets of Cemu's Clarity graphic pack (https://github.com/cemu-project/cemu_graphic_packs,
// src/BreathOfTheWild/Enhancements), dedicated to the public domain (CC0 1.0). Clarity: Jamie and Kiri, with Crementif.
// Presets: Serfrost, Bruz, CellHunter, Jamie, t3nka, The Complaining Gamer, Visk, Silentverge (Survival of the Wild), Godot,
// Hexaae, MaranBr, YeMaoWuXin, Cobalt; Contrasty, Filmic and the User-Defined values come without a name.
// A pass that a preset leaves off has no numbers here.
static const Look k_looks[] = {
    {"serfrost", "Serfrost's Preset", .bloom = 0.3f, .ring_power = 1.15f, .ring_inner = 0.793f, .ring_outer = 0.87f,
      .sharp_strength = 0.45f, .sharp_limit = 0.085f, .sharp_offset = 1, .tone = LOOK_TONE_HABLE, .exposure = 1.1f,
      .gamma = 1, .black = 5, .white = 210, .strip_amount = 0.3f, .strip_power = 6, .strip_negative = 0.88f, .dye_amount = 1,
      .dye_rgb = {-0.12f, -0.25f, -0.15f}, .dye_light = 0.4f, .dye_saturation = 0.9f, .saturation = 0.07f, .film = true,
      .film_power = 1, .film_contrast = 1.03f, .film_gamma = 1, .film_curve = 1.5f, .film_tone = 0.68f, .film_amount = 0.6f,
      .film_spread = -0.35f, .film_fade = 0.1f, .lift = {1.027f, 1.027f, 1.027f}, .mid = {0.83f, 0.83f, 0.83f},
      .gain = {1.1f, 1.1f, 1.1f}, .vibrant = true, .vibrance = 0.45f, .vibrance_rgb = {1, 1, 1.3f}},
    {"serfrost_dim", "Serfrost's Preset (Dim Display)", .bloom = 0.7f, .ring_power = 1.2f, .ring_inner = 0.793f,
      .ring_outer = 0.87f, .tone = LOOK_TONE_HABLE, .exposure = 1.17f, .gamma = 1.05f, .black = 1, .white = 235,
      .dye_amount = 1.2f, .dye_rgb = {-0.09f, -0.09f, 0}, .dye_light = 0.4f, .dye_saturation = 1.15f, .saturation = 0.07f,
      .film = true, .film_power = 1, .film_contrast = 1, .film_gamma = 1, .film_curve = 1, .film_tone = 1.68f,
      .film_amount = 0.48f, .film_spread = -0.17f, .film_fade = 0.08f, .lift = {1.027f, 1.027f, 1.027f},
      .mid = {0.83f, 0.83f, 0.83f}, .gain = {1.1f, 1.1f, 1.1f}, .vibrant = true, .vibrance = 0.45f, .vibrance_rgb = {1, 1, 1}},
    {"serfrost_bright", "Serfrost's Preset (Bright Display)", .bloom = 0.4f, .ring_power = 1.2f, .ring_inner = 0.793f,
      .ring_outer = 0.87f, .tone = LOOK_TONE_HABLE, .exposure = 1.17f, .gamma = 0.98f, .black = 2, .white = 300,
      .dye_amount = 1.2f, .dye_rgb = {-0.09f, -0.09f, 0}, .dye_light = 0.4f, .dye_saturation = 1.1f, .saturation = 0.07f,
      .film = true, .film_power = 1, .film_contrast = 1, .film_gamma = 1, .film_curve = 1, .film_tone = 1.68f,
      .film_amount = 0.48f, .film_spread = -0.17f, .film_fade = 0.08f, .lift = {1.027f, 1.027f, 1.027f},
      .mid = {0.83f, 0.83f, 0.83f}, .gain = {1.1f, 1.1f, 1.1f}, .vibrant = true, .vibrance = 0.15f, .vibrance_rgb = {1, 1, 1}},
    {"bruz", "Bruz's Preset", .bloom = 0.3f, .tone = LOOK_TONE_HABLE, .exposure = 1.17f, .gamma = 0.9f, .black = 0,
      .white = 255, .strip_amount = 0.3f, .strip_power = 8, .strip_negative = 0.88f, .dye_amount = 3,
      .dye_rgb = {0.05f, 0.02f, 0.12f}, .dye_light = 0.4f, .dye_saturation = 1, .exposed = true, .crush = 0, .film = true,
      .film_power = 1, .film_contrast = 1.03f, .film_gamma = 1, .film_curve = 1.5f, .film_tone = 0.68f, .film_amount = 0.6f,
      .film_spread = -0.25f, .film_fade = 0, .lift = {1, 1, 1}, .mid = {1, 1, 1}, .gain = {1, 1, 1}, .vibrance = 0.15f,
      .vibrance_rgb = {1, 1, 1}},
    {"cellhunter", "CellHunter's Preset", .bloom = 0.215f, .ring_power = 1.2f, .ring_inner = 1.05f, .ring_outer = 1,
      .tone = LOOK_TONE_GAME, .exposure = 1, .gamma = 1, .dye_amount = 1, .dye_rgb = {0.1f, 0.15f, 0.15f}, .dye_light = 0.1f,
      .dye_saturation = 0.8f, .saturation = 0.05f, .film = true, .film_power = 0.7f, .film_contrast = 1, .film_gamma = 1,
      .film_curve = 0.7f, .film_tone = 1.75f, .film_amount = 0.6f, .film_spread = -0.15f, .film_fade = 0.05f, .lift = {1, 1, 1},
      .mid = {1, 0.965f, 1.01f}, .gain = {1, 0.975f, 1.01f}, .curve = 0.115f, .vibrant = true, .vibrance = 0.335f,
      .vibrance_rgb = {0.7f, 0.9f, 0.7f}},
    {"jamie", "Jamie's Preset", .bloom = 0.02f, .ring_power = 1, .ring_inner = 1, .ring_outer = 0.8f, .sharp_strength = 0.35f,
      .sharp_limit = 0.85f, .sharp_offset = 1, .tone = LOOK_TONE_HABLE, .exposure = 1.17f, .gamma = 1, .exposed = true,
      .crush = 0, .scan_amount = 0.2f, .scan_contrast = 0.1f, .scan_saturation = 0, .scan_colour = 1,
      .lift = {0.98f, 0.98f, 0.98f}, .mid = {1, 1, 1}, .gain = {1, 1, 1}, .vibrance = 0.15f, .vibrance_rgb = {1, 1, 1}},
    {"t3nka", "t3nka Neutral+", .bloom = 0.3f, .ring_power = 1.5f, .ring_inner = 0.793f, .ring_outer = 0.87f,
      .tone = LOOK_TONE_HABLE, .exposure = 1.17f, .gamma = 1, .exposed = true, .crush = 0, .vibrance = 0.15f,
      .vibrance_rgb = {1, 1, 1}},
    {"complaining_gamer", "The Complaining Gamer's Preset", .bloom = 0.33f, .ring_power = 1.02f, .ring_inner = 0.793f,
      .ring_outer = 0.87f, .sharp_strength = 0.25f, .sharp_limit = 0.85f, .sharp_offset = 1, .tone = LOOK_TONE_HABLE,
      .exposure = 1.17f, .gamma = 1, .dye_amount = 0.4f, .dye_rgb = {0, 0, 0}, .dye_light = 1, .dye_saturation = 0.51f,
      .saturation = 0.25f, .lift = {1, 1, 1}, .mid = {0.6f, 0.6f, 0.6f}, .gain = {1, 1, 1}, .curve = 0.65f, .vibrant = true,
      .vibrance = 0.15f, .vibrance_rgb = {1, 1, 1}},
    {"viskclarity", "ViskClarity Preset", .bloom = 4.05f, .ring_power = 1.3f, .ring_inner = 0.793f, .ring_outer = 0.87f,
      .sharp_strength = 0.5f, .sharp_limit = 0.085f, .sharp_offset = 0, .tone = LOOK_TONE_HABLE, .exposure = 0.6f, .gamma = 1,
      .black = 2, .white = 285, .strip_amount = 0.2f, .strip_power = 4, .strip_negative = 0.88f, .dye_amount = 0.4f,
      .dye_rgb = {0, 0, 0}, .dye_light = 0, .dye_saturation = 1, .saturation = 0, .film = true, .film_power = 0.5f,
      .film_contrast = 1, .film_gamma = 0.7f, .film_curve = 1.5f, .film_tone = 0.65f, .film_amount = 0.85f, .film_spread = 0,
      .film_fade = 0.1f, .lift = {0.994f, 0.994f, 0.994f}, .mid = {1, 0.99f, 1}, .gain = {1, 0.99f, 1}, .curve = -0.35f,
      .vibrant = true, .vibrance = 0.5f, .vibrance_rgb = {1, 1, 1}},
    {"contrasty", "Contrasty Preset", .bloom = 0.02f, .tone = LOOK_TONE_BLEACH, .exposure = 1.17f, .gamma = 0.81f,
      .bleach = 0.3f, .defog = 0, .fog = {1, 1, 1}, .tone_saturation = 0, .exposed = true, .crush = 0, .curve = 0.65f,
      .vibrance = 0.15f, .vibrance_rgb = {1, 1, 1}},
    {"filmic", "Filmic Preset", .bloom = 0.02f, .ring_power = 1.2f, .ring_inner = 1, .ring_outer = 0.8f,
      .sharp_strength = 0.35f, .sharp_limit = 0.85f, .sharp_offset = 1, .tone = LOOK_TONE_HABLE, .exposure = 1.17f,
      .gamma = 1, .exposed = true, .crush = 0, .scan_amount = 0.2f, .scan_contrast = 0.1f, .scan_saturation = 2,
      .scan_colour = 1.5f, .film = true, .film_power = 0.5f, .film_contrast = 1, .film_gamma = 1, .film_curve = 1.5f,
      .film_tone = 0.68f, .film_amount = 0.85f, .film_spread = -0.15f, .film_fade = 0.4f, .curve = 0.65f, .vibrant = true,
      .vibrance = 0.15f, .vibrance_rgb = {1, 1, 1}},
    {"sotw_warmer", "Survival of the Wild Preset (Warmer)", .bloom = 0.75f, .ring_power = 1.2f, .ring_inner = 0.793f,
      .ring_outer = 0.87f, .sharp_strength = 0.15f, .sharp_limit = 0.35f, .sharp_offset = 0.1f, .tone = LOOK_TONE_GAME,
      .exposure = 1.17f, .gamma = 0.97f, .saturation = 0.07f, .lift = {1, 1, 1}, .mid = {0.95f, 0.95f, 0.95f}, .gain = {1, 1, 1},
      .vibrant = true, .vibrance = 3, .vibrance_rgb = {0.102656f, 0.050158f, 0.102186f}},
    {"sotw_colder", "Survival of the Wild Preset (Colder)", .bloom = 0.75f, .sharp_strength = 0.22f, .sharp_limit = 0.35f,
      .sharp_offset = 0.05f, .tone = LOOK_TONE_GAME, .exposure = 1.17f, .gamma = 0.97f, .dye_amount = 1.2f,
      .dye_rgb = {-0.1f, -0.09f, 0.05f}, .dye_light = 0.3f, .dye_saturation = 1.1f, .saturation = 0.07f, .lift = {1, 1, 1},
      .mid = {0.93f, 0.93f, 0.93f}, .gain = {1, 1, 1}, .curve = 0.1f, .vibrant = true, .vibrance = 2,
      .vibrance_rgb = {0.142656f, 0.000158f, 0.172186f}},
    {"godot", "Godot's Mexican Preset", .bloom = 0.684f, .ring_power = 0.8f, .ring_inner = 0.8f, .ring_outer = 1.1f,
      .sharp_strength = 0.23f, .sharp_limit = 0.035f, .sharp_offset = 1, .tone = LOOK_TONE_REINHARD, .exposure = 0.69f,
      .gamma = 1, .black = 5, .white = 167, .exposed = true, .crush = 0, .scan_amount = 0.1f, .scan_contrast = 0.1f,
      .scan_saturation = 0.6f, .scan_colour = 0.8f, .film = true, .film_power = 0.7f, .film_contrast = 0.8f,
      .film_gamma = 0.93f, .film_curve = 1.5f, .film_tone = 0.69f, .film_amount = 0.3f, .film_spread = -0.5f, .film_fade = 0,
      .curve = 0.92f, .vibrance = 0.15f, .vibrance_rgb = {1, 1, 1}},
    {"hexaae", "Hexaae's Clear Preset", .bloom = 0.593f, .ring_power = 1.56f, .ring_inner = 0.86f, .ring_outer = 0.84f,
      .tone = LOOK_TONE_GAME, .exposure = 1.17f, .gamma = 0.9f, .black = 0, .white = 277, .saturation = -0.006f},
    {"maranbr", "MaranBr Preset (Little More Intense)", .bloom = 0.4f, .ring_power = 1.15f, .ring_inner = 0.793f,
      .ring_outer = 0.87f, .tone = LOOK_TONE_HABLE, .exposure = 1.12f, .gamma = 1, .dye_amount = 1, .dye_rgb = {0, 0, 0},
      .dye_light = 0.5f, .dye_saturation = 1, .saturation = 0.07f, .curve = 0.32f},
    {"yemaowuxin_bright", "YeMaoWuXin's Preset (Bright colors)", .bloom = 0.75f, .ring_power = 1.3f, .ring_inner = 0.8f,
      .ring_outer = 0.8f, .sharp_strength = 0.85f, .sharp_limit = 0.35f, .sharp_offset = 0, .tone = LOOK_TONE_GAME,
      .exposure = 1, .gamma = 1, .saturation = 0.07f, .lift = {1, 1, 1}, .mid = {0.95f, 0.95f, 0.95f},
      .gain = {1.075f, 1.075f, 1.125f}, .vibrant = true, .vibrance = 3, .vibrance_rgb = {0.102656f, 0.050158f, 0.102186f}},
    {"yemaowuxin_vivid", "YeMaoWuXin's Preset (Vivid and clear)", .bloom = 0.75f, .ring_power = 1.3f, .ring_inner = 0.8f,
      .ring_outer = 0.8f, .sharp_strength = 0.85f, .sharp_limit = 0.35f, .sharp_offset = 0, .tone = LOOK_TONE_GAME,
      .exposure = 1, .gamma = 1, .saturation = 0.07f, .lift = {1, 1, 1}, .mid = {0.97f, 0.96f, 0.98f}, .gain = {1.05f, 1, 1.05f},
      .vibrant = true, .vibrance = 2.5f, .vibrance_rgb = {0.082656f, 0.055158f, 0.102186f}},
    {"cobalt", "Cobalt's Preset (Saturated & Bright)", .bloom = 1, .tone = LOOK_TONE_GAME, .exposure = 1.17f, .gamma = 1,
      .saturation = 0.17f, .curve = 0.74f, .vibrant = true, .vibrance = 0, .vibrance_rgb = {1, 1, 1}},
    {"clarity_default", "Clarity's User-Defined Preset", .bloom = 1, .tone = LOOK_TONE_GAME, .exposure = 1.17f, .gamma = 1,
      .saturation = 0.18f},
};
_Static_assert(sizeof k_looks / sizeof k_looks[0] == LOOK_MOST, "looks.h LOOK_MOST");

int look_count(void) { return 1 + LOOK_MOST; }
const Look *look_at(int i) { return i >= 1 && i <= LOOK_MOST ? &k_looks[i - 1] : NULL; }

const char *look_name(int i) {
    const Look *l = look_at(i);
    return l ? l->name : "Off";
}

const char *look_id(int i) {
    const Look *l = look_at(i);
    return l ? l->id : "off";
}

int look_index(const char *id) {
    for (int i = 1, n = look_count(); i < n; i++)
        if (!strcmp(look_id(i), id)) return i;
    return 0;
}

typedef struct { char *out; size_t cap, n; } Text;
static void put(Text *t, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    int k = vsnprintf(t->n < t->cap ? t->out + t->n : NULL, t->n < t->cap ? t->cap - t->n : 0, fmt, a);
    va_end(a);
    if (k > 0) t->n += (size_t)k;
}
static void put_f(Text *t, const char *name, float v) { put(t, "const float lk_%s = %.9e;\n", name, (double)v); }
static void put_b(Text *t, const char *name, bool v) { put(t, "const bool lk_%s = %s;\n", name, v ? "true" : "false"); }
static void put_v(Text *t, const char *name, const float v[3]) {
    put(t, "const vec3 lk_%s = vec3(%.9e, %.9e, %.9e);\n", name, (double)v[0], (double)v[1], (double)v[2]);
}

// (a pass that is off gets numbers that divide by nothing: its code is compiled before it is dropped)
static float or1(float v) { return v != 0 ? v : 1; }

int look_constants(const Look *l, char *out, size_t cap) {
    Text t = {out, cap, 0};
    static const float one[3] = {1, 1, 1};
    put(&t, "const int lk_tone = %d;\n", l->tone);
    put_f(&t, "bloom", l->bloom);
    put_b(&t, "ring_on", l->ring_power != 0);
    put_f(&t, "ring_power", l->ring_power), put_f(&t, "ring_inner", l->ring_inner), put_f(&t, "ring_outer", l->ring_outer);
    put_f(&t, "sharp_strength", l->sharp_strength), put_f(&t, "sharp_limit", l->sharp_limit);
    put_f(&t, "sharp_offset", l->sharp_offset);
    put_f(&t, "exposure", or1(l->exposure)), put_f(&t, "gamma", or1(l->gamma)), put_f(&t, "bleach", l->bleach);
    put_f(&t, "defog", l->defog), put_v(&t, "fog", l->fog), put_f(&t, "tone_saturation", l->tone_saturation);
    put_b(&t, "levels_on", l->white != 0), put_f(&t, "black", l->black), put_f(&t, "white", or1(l->white));
    put_f(&t, "strip_amount", l->strip_amount), put_f(&t, "strip_power", or1(l->strip_power));
    put_f(&t, "strip_negative", or1(l->strip_negative));
    put_f(&t, "dye_amount", l->dye_amount), put_v(&t, "dye_rgb", l->dye_rgb), put_f(&t, "dye_light", l->dye_light);
    put_f(&t, "dye_saturation", l->dye_saturation);
    put_b(&t, "exposed_on", l->exposed), put_f(&t, "crush", l->crush), put_f(&t, "saturation", l->saturation);
    put_f(&t, "scan_amount", l->scan_amount), put_f(&t, "scan_contrast", l->scan_contrast);
    put_f(&t, "scan_saturation", l->scan_saturation), put_f(&t, "scan_colour", or1(l->scan_colour));
    put_b(&t, "film_on", l->film), put_f(&t, "film_power", or1(l->film_power)), put_f(&t, "film_contrast", l->film_contrast);
    put_f(&t, "film_gamma", or1(l->film_gamma)), put_f(&t, "film_curve", or1(l->film_curve));
    put_f(&t, "film_tone", or1(l->film_tone)), put_f(&t, "film_amount", l->film_amount);
    put_f(&t, "film_spread", l->film_spread), put_f(&t, "film_fade", l->film_fade);
    bool lift = l->gain[0] != 0;
    put_b(&t, "lift_on", lift), put_v(&t, "lift", lift ? l->lift : one), put_v(&t, "mid", lift ? l->mid : one);
    put_v(&t, "gain", lift ? l->gain : one);
    put_b(&t, "curve_on", l->curve != 0), put_f(&t, "curve", l->curve);
    put_b(&t, "vibrance_on", l->vibrant), put_f(&t, "vibrance", l->vibrance), put_v(&t, "vibrance_rgb", l->vibrance_rgb);
    return t.n < cap ? (int)t.n : -1;
}
