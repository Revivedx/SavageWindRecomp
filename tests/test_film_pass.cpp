// runtime/nvn/vulkan/film_pass.h against tests/data/film_pass.csv: look, colour in, colour out, 510 for each of the eight
// looks, the original effect's own output (numbers only). The GLSL is compiled here as C++, with the few vector operations
// it uses. In the game a graphics card's pow and exp add their own rounding.
#include <math.h>
#include <stdio.h>
#include <string.h>

struct vec3 {
    float x, y, z;
    vec3(float a) : x(a), y(a), z(a) {}
    vec3(float a, float b, float c) : x(a), y(b), z(c) {}
};
#define OP(o) \
    [[maybe_unused]] static vec3 operator o(vec3 a, vec3 b) { return vec3(a.x o b.x, a.y o b.y, a.z o b.z); } \
    [[maybe_unused]] static vec3 operator o(vec3 a, float b) { return a o vec3(b); } \
    [[maybe_unused]] static vec3 operator o(float a, vec3 b) { return vec3(a) o b; }
OP(+) OP(-) OP(*)
#define EACH2(name, f) static vec3 name(vec3 a, vec3 b) { return vec3(f(a.x, b.x), f(a.y, b.y), f(a.z, b.z)); }
static float step(float edge, float v) { return v < edge ? 0.0f : 1.0f; }
static float max(float a, float b) { return a < b ? b : a; }
EACH2(pow, powf) EACH2(max, fmaxf) EACH2(min, fminf) EACH2(step, step)
static vec3 clamp(vec3 v, vec3 lo, vec3 hi) { return min(max(v, lo), hi); }
static vec3 sqrt(vec3 v) { return vec3(sqrtf(v.x), sqrtf(v.y), sqrtf(v.z)); }
static float dot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static vec3 mix(vec3 a, vec3 b, float t) { return a + (b - a) * t; }

#define FILM_PASS_SOURCE(...) __VA_ARGS__
#include "nvn/vulkan/film_pass.h"

static const struct { const char *name; float n[8]; } k_looks[] = {
    {"Bruz", {1.0f, 1.03f, 1.0f, 1.5f, 0.68f, 0.60f, -0.25f, 0.0f}},
    {"Filmic", {0.5f, 1.0f, 1.0f, 1.5f, 0.68f, 0.85f, -0.15f, 0.4f}},
    {"CellHunter", {0.7f, 1.0f, 1.0f, 0.7f, 1.75f, 0.60f, -0.15f, 0.05f}},
    {"Serfrost Bright", {1.0f, 1.0f, 1.0f, 1.0f, 1.68f, 0.48f, -0.17f, 0.08f}},
    {"Serfrost Dim", {1.0f, 1.0f, 1.0f, 1.0f, 1.68f, 0.48f, -0.17f, 0.08f}},
    {"Serfrost", {1.0f, 1.03f, 1.0f, 1.5f, 0.68f, 0.60f, -0.35f, 0.1f}},
    {"ViskClarity", {0.5f, 1.0f, 0.7f, 1.5f, 0.65f, 0.85f, 0.0f, 0.1f}},
    {"Godot", {0.7f, 0.8f, 0.93f, 1.5f, 0.69f, 0.3f, -0.50f, 0.0f}},
};
enum { LOOKS = sizeof k_looks / sizeof *k_looks };

int main(int argc, char **argv) {
    FILE *f = fopen(argc > 1 ? argv[1] : "tests/data/film_pass.csv", "r");
    if (!f) { printf("FAIL: no table\n"); return 1; }
    char line[256];
    int rows[LOOKS] = {0}, unknown = 0;
    float worst[LOOKS] = {0};
    if (!fgets(line, sizeof line, f)) line[0] = 0;  // (the header)
    while (fgets(line, sizeof line, f)) {
        char look[32];
        float i[3], o[3];
        if (sscanf(line, "%31[^,],%f,%f,%f,%f,%f,%f", look, i, i + 1, i + 2, o, o + 1, o + 2) != 7) { unknown++; continue; }
        int k = 0;
        while (k < LOOKS && strcmp(look, k_looks[k].name)) k++;
        if (k == LOOKS) { unknown++; continue; }
        const float *n = k_looks[k].n;
        vec3 r = film_pass(vec3(i[0], i[1], i[2]), n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7]);
        float d = fmaxf(fabsf(r.x - o[0]), fmaxf(fabsf(r.y - o[1]), fabsf(r.z - o[2]))) * 255;
        if (!(d <= worst[k])) worst[k] = d;  // (also not a number)
        rows[k]++;
    }
    fclose(f);
    int fails = unknown != 0;
    for (int k = 0; k < LOOKS; k++) {
        bool ok = rows[k] == 510 && worst[k] < 0.05f;
        printf("%-16s %d colours, at most %.5f of 255 off%s\n", k_looks[k].name, rows[k], worst[k], ok ? "" : "  FAIL");
        fails += !ok;
    }
    printf("film pass: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
