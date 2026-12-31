// The scene and bloom test_looks.cpp puts under the looks: made up, from black to about 12, with edges a pixel wide
static inline vec3 test_scene(vec2 uv) {
    float x = uv.x * 1600, y = uv.y * 900;
    float light = expf(sinf(x * 0.021f) * 2.2f + cosf(y * 0.017f) * 1.6f - 1.4f);
    float edge = 1 + 0.35f * sinf(x * 1.3f) * cosf(y * 1.1f);
    return vec3(1.0 + 0.9 * sinf(x * 0.05f), 1.0 + 0.8 * sinf(y * 0.04f + 1), 1.0 + 0.9 * cosf((x + y) * 0.03f)) * (light * edge);
}
static inline vec3 test_bloom(vec2 uv) { return vec3(0.30, 0.22, 0.12) * (1.0 + sinf(uv.x * 9) * cosf(uv.y * 7)); }
static inline vec2 test_at(int i) { return vec2((37.5 + (i * 197) % 1520) / 1600, (21.5 + (i * 113) % 850) / 900); }
