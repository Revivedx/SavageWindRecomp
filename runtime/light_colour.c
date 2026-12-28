#include "light_colour.h"

#include <math.h>
#include <string.h>

#include "settings.h"

// (hue in degrees, saturation in percent of the game's own: 100 keeps how strong the game's orange is)
const LightColour g_light_colours[] = {
    {"Game's own", 30, 100},
    {"Warm white", 30, 40},
    {"White", 0, 0},
    {"Red", 0, 130},
    {"Yellow", 55, 110},
    {"Green", 120, 110},
    {"Cyan", 185, 110},
    {"Blue", 225, 130},
    {"Purple", 275, 130},
    {"Pink", 320, 130},
    {"Custom", 0, 100},
};
const int g_light_colour_count = (int)(sizeof g_light_colours / sizeof *g_light_colours);

int *light_colour_fields(int kind) {
    return kind == LIGHT_KIND_LAMP ? &g_settings.lamp_colour : kind == LIGHT_KIND_FIRE ? &g_settings.fire_colour : &g_settings.cycle_colour;
}

void light_colour_reset(int kind) {
    for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
        if (kind >= 0 && kind != k) continue;
        int *f = light_colour_fields(k);
        f[0] = 0, f[1] = 30, f[2] = 100, f[3] = 100;
    }
}

void light_colour_pick(int kind, int colour) {
    int *f = light_colour_fields(kind);
    f[0] = colour < 0 || colour >= g_light_colour_count ? 0 : colour;
    if (f[0] != LIGHT_COLOUR_CUSTOM) f[1] = g_light_colours[f[0]].hue, f[2] = g_light_colours[f[0]].saturation;
}

bool light_colour_any(void) {
    for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
        const int *f = light_colour_fields(k);
        if (f[0] > 0 || f[3] != 100) return true;
    }
    return false;
}

// A kind's hue and saturation: a ready colour's own from the table, whatever the settings hold beside it (a file
// edited by hand, a line of it shared, the control port's set), and the settings' only for Custom
static void kind_hs(const int *f, float *hue, float *sat) {
    int c = f[0] < 0 || f[0] >= g_light_colour_count ? 0 : f[0];
    *hue = (float)(c == LIGHT_COLOUR_CUSTOM ? f[1] : g_light_colours[c].hue);
    *sat = (float)(c == LIGHT_COLOUR_CUSTOM ? f[2] : g_light_colours[c].saturation) / 100.0f;
}

bool light_colour_matrix(int kind, float m[9]) {
    static const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    memcpy(m, id, sizeof id);
    if (kind < 0 || kind >= LIGHT_KIND_COUNT) return false;
    const int *f = light_colour_fields(kind);
    int c = f[0] < 0 || f[0] >= g_light_colour_count ? 0 : f[0];
    float k = (float)f[3] / 100.0f;
    if (c == 0 && f[3] == 100) return false;
    float hue, sat;
    kind_hs(f, &hue, &sat);
    if (c == 0) {  // (the game's colour, brighter or dimmer)
        m[0] = m[4] = m[8] = k;
        return true;
    }
    if (kind == LIGHT_KIND_CYCLE) {  // (a white light: the colour itself, as bright as the white was)
        float s = fminf(sat, 1.0f), h = fmodf(hue, 360.0f) / 60.0f, x = 1.0f - fabsf(fmodf(h, 2.0f) - 1.0f);
        float r = h < 1 ? 1 : h < 2 ? x : h < 4 ? 0 : h < 5 ? x : 1, g = h < 1 ? x : h < 3 ? 1 : h < 4 ? x : 0,
              b = h < 2 ? 0 : h < 3 ? x : h < 5 ? 1 : x;
        float t[3] = {1 - s + s * r, 1 - s + s * g, 1 - s + s * b};
        float l = 0.213f * t[0] + 0.715f * t[1] + 0.072f * t[2];
        float gain = k / fmaxf(fmaxf(l, 0.35f), 1e-3f);  // (a deep blue is not pushed past three times its tint)
        m[0] = t[0] * gain, m[4] = t[1] * gain, m[8] = t[2] * gain;
        return true;
    }
    // A warm colour is taken as white plus a share of the lamps' orange (1 : 0.5 : 0.2). The orange share is swapped
    // for the colour chosen: as luminous as the orange where the hue allows (yellow, green, cyan), and no more than a
    // quarter brighter than the orange's red where it doesn't (red, blue, purple). So a flame's yellow core and red
    // edge both take the new hue, lighter and deeper, and white stays white. (A plain hue rotation took the reds past
    // red: a magenta flame for Red.)
    static const float w[3] = {0.213f, 0.715f, 0.072f}, org[3] = {1.0f, 0.5f, 0.2f};
    float yo = w[0] * org[0] + w[1] * org[1] + w[2] * org[2];
    float co[3] = {org[0] - yo, org[1] - yo, org[2] - yo}, co2 = co[0] * co[0] + co[1] * co[1] + co[2] * co[2];
    float h = fmodf(hue, 360.0f) / 60.0f, x = 1.0f - fabsf(fmodf(h, 2.0f) - 1.0f);
    float t[3] = {h < 1 ? 1 : h < 2 ? x : h < 4 ? 0 : h < 5 ? x : 1, h < 1 ? x : h < 3 ? 1 : h < 4 ? x : 0,
                  h < 2 ? 0 : h < 3 ? x : h < 5 ? 1 : x};
    float yt = w[0] * t[0] + w[1] * t[1] + w[2] * t[2];
    float gain = fminf(yo / fmaxf(yt, 1e-3f), 1.25f), tl = yt * gain;
    float d[3], cw = co[0] + co[1] + co[2];  // (the row that reads the orange share of a colour)
    for (int i = 0; i < 3; i++) d[i] = (co[i] - cw * w[i]) / co2;
    for (int r = 0; r < 3; r++) {
        // (the colour chosen, more or less saturated; with none, white as luminous as the orange)
        float ts = yo + fminf(sat, 1.0f) * (tl - yo) + sat * (t[r] * gain - tl);
        for (int c2 = 0; c2 < 3; c2++) m[r * 3 + c2] = (w[c2] + (ts - yo) * d[c2]) * k;
    }
    return true;
}

static int classify_light(const float rgb[3], const float pos[3], float radius, float size, const float link[3]) {
    if (!(rgb[0] > rgb[2]) || !(rgb[0] > 0.0f)) return -1;
    float g = rgb[1] / rgb[0], b = rgb[2] / rgb[0];
#define X(green, blue, tg, tb) || (fabsf(g - green) < tg && fabsf(b - blue) < tb)
    if (0 LIGHT_LAMP_COLOURS(X)) return LIGHT_KIND_LAMP;
#undef X
    if (fabsf(g - 0.36f) < 0.02f && fabsf(b - 0.032f) < 0.015f) return LIGHT_KIND_FIRE;
    if (link && pos && radius >= 10.0f && fabsf(size - 0.1f) < 0.015f &&
        g > 0.25f && g < 0.40f && b > 0.04f && b < 0.18f) {
        float dx = pos[0] - link[0], dy = pos[1] - link[1], dz = pos[2] - link[2];
        if (dx * dx + dz * dz < 1.44f && dy >= 1.8f && dy <= 3.2f) return LIGHT_KIND_FIRE;
    }
    return -1;
}

// (as the local light pass's shader tells them apart: the lamps' lights by LIGHT_LAMP_COLOURS, a campfire's or a
//  standing torch's is 1 : 0.36 : 0.032; any other light is left as it is)
void light_colour_apply(float rgb[3]) {
    light_colour_apply_at(rgb, NULL, 0.0f, 0.0f, NULL);
}

void light_colour_apply_at(float rgb[3], const float pos[3], float radius, float size, const float link[3]) {
    int kind = classify_light(rgb, pos, radius, size, link);
    if (kind < 0) return;
    float m[9];
    if (!light_colour_matrix(kind, m)) return;
    float o[3];
    for (int i = 0; i < 3; i++) o[i] = fmaxf(m[i * 3] * rgb[0] + m[i * 3 + 1] * rgb[1] + m[i * 3 + 2] * rgb[2], 0.0f);
    memcpy(rgb, o, sizeof o);
}

void light_colour_block(void *out) {
    float b[LIGHT_KIND_COUNT * 4 + 3][4];
    uint32_t on = 0;
    memset(b, 0, sizeof b);
    for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
        float m[9];
        if (light_colour_matrix(k, m)) on |= 1u << k;
        for (int r = 0; r < 3; r++) memcpy(b[k * 3 + r], m + r * 3, 12);
        // (what glows: a flame keeps each pixel's brightness and saturation and takes this hue)
        const int *f = light_colour_fields(k);
        float hue, sat;
        kind_hs(f, &hue, &sat);
        float h = fmodf(hue, 360.0f) / 60.0f, x = 1.0f - fabsf(fmodf(h, 2.0f) - 1.0f);
        float *t = b[LIGHT_KIND_COUNT * 3 + k];
        t[0] = h < 1 ? 1 : h < 2 ? x : h < 4 ? 0 : h < 5 ? x : 1, t[1] = h < 1 ? x : h < 3 ? 1 : h < 4 ? x : 0;
        t[2] = h < 2 ? 0 : h < 3 ? x : h < 5 ? 1 : x;
        t[3] = f[0] > 0 && f[0] < g_light_colour_count ? sat : -1.0f;
        b[LIGHT_KIND_COUNT * 4][k] = (float)f[3] / 100.0f;
    }
    b[LIGHT_KIND_COUNT * 4][3] = LIGHT_FLAME_PALE;
    memcpy(b[LIGHT_KIND_COUNT * 4 + 1], &on, 4);
    memcpy(out, b, sizeof b);
}

uint32_t light_colour_serial(void) {
    static int last[LIGHT_KIND_COUNT][4];
    static uint32_t serial = 1;
    for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
        const int *f = light_colour_fields(k);
        if (memcmp(last[k], f, sizeof last[k])) memcpy(last[k], f, sizeof last[k]), serial++;
    }
    return serial;
}
