// mvec_match.h: a previous frame's record whose fingerprint jumped is not the draw's (#1785)
#include "../runtime/nvn/vulkan/mvec_match.h"
#include <stdio.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// A fingerprint: an object's 3x4 world matrix (rotation, then the translation in the last column) and its material's
// first values
static void object(float *f, float x, float y, float z) {
    const float m[24] = {1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z, 0.8f, 0.6f, 0.4f, 1, 0.02f, 0.5f, 0, 0, 1, 1, 1, 1};
    for (int i = 0; i < 24; i++) f[i] = m[i];
}

int main(void) {
    float a[24], b[24];
    // Two still trees of one mesh 72 m apart (2026-12-19, the save's place: fingerprint distance 0.0009): refused
    object(a, 1971.9f, 281.8f, 972.6f);
    object(b, 2042.3f, 281.8f, 972.6f);
    CHECK(mvec_fingerprint_jump(a, b, 24) > 70 && !mvec_jump_plausible(mvec_fingerprint_jump(a, b, 24), 0, 1));
    // Trees a few metres apart in a forest: refused too
    object(b, 1971.9f, 281.8f, 975.6f);
    CHECK(!mvec_jump_plausible(mvec_fingerprint_jump(a, b, 24), 0, 1));
    // The same tree: equal fingerprints
    object(b, 1971.9f, 281.8f, 972.6f);
    CHECK(mvec_fingerprint_jump(a, b, 24) == 0 && mvec_jump_plausible(0, 0, 1));
    // An object that stood still starts to move (5 cm, a turn of its rotation): kept
    object(b, 1971.95f, 281.8f, 972.6f);
    b[0] = 0.99f, b[2] = 0.14f;
    CHECK(mvec_jump_plausible(mvec_fingerprint_jump(a, b, 24), 0, 1));
    // A fast object (1.5 m a frame) going on at 2.5 m: kept; one that moved 1.5 m and now 4 m away: refused
    object(b, 1974.4f, 281.8f, 972.6f);
    CHECK(mvec_jump_plausible(mvec_fingerprint_jump(a, b, 24), 1.5f, 1));
    object(b, 1975.9f, 281.8f, 972.6f);
    CHECK(!mvec_jump_plausible(mvec_fingerprint_jump(a, b, 24), 1.5f, 1));
    // Values that are no finite floats don't count (they are compared in the fingerprint distance)
    union { unsigned u; float f; } nan_bits = {0x7fc00001u};
    object(b, 1971.9f, 281.8f, 972.6f);
    b[20] = nan_bits.f;
    CHECK(mvec_fingerprint_jump(a, b, 24) == 0);
    // No limit (SAVAGEWIND_MVEC_JUMP=0 in mvec.c: INFINITY): everything is kept, as before
    object(b, 2042.3f, 281.8f, 972.6f);
    CHECK(mvec_jump_plausible(mvec_fingerprint_jump(a, b, 24), 0, INFINITY));
    if (fails) return 1;
    printf("mvec match: ok\n");
    return 0;
}
