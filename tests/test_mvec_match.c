// mvec_match.h: a previous frame's record whose fingerprint jumped is not the draw's (#1785), and the searches choose
// what they chose when they asked for the distance first (#1859)
#include "../runtime/nvn/vulkan/mvec_match.h"
#include <float.h>
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

// A fingerprint: an object's 3x4 world matrix (rotation, then the translation in the last column) and its material's
// first values
static void object(float *f, float x, float y, float z) {
    const float m[24] = {1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z, 0.8f, 0.6f, 0.4f, 1, 0.02f, 0.5f, 0, 0, 1, 1, 1, 1};
    for (int i = 0; i < 24; i++) f[i] = m[i];
}

// ---- the searches as they were (0.7.2): the distance first, then the jump. The choices must be these.
static float old_jump(const float *a, const float *b, int n) {
    float j = 0;
    for (int i = 0; i < n; i++)
        if (isfinite(a[i]) && isfinite(b[i]) && fabsf(a[i] - b[i]) > j) j = fabsf(a[i] - b[i]);
    return j;
}
static bool old_plausible(const MvecRec *r, const MvecRec *q, float d, bool lone, float limit, float *jump) {
    *jump = d > 0 ? old_jump(r->feat, q->feat, r->nfeat < q->nfeat ? r->nfeat : q->nfeat) : 0;
    return (lone && q->prev < 0) || *jump <= fmaxf(limit, 2 * q->jump);
}
static float old_distance(const MvecRec *a, const MvecRec *b) {
    int n = a->nfeat < b->nfeat ? a->nfeat : b->nfeat;
    if (!n || a->nfeat != b->nfeat) return 1;
    if (!memcmp(a->feat, b->feat, (size_t)n * sizeof a->feat[0])) return 0;
    float d = 0;
    for (int i = 0; i < n; i++) {
        float x = a->feat[i], y = b->feat[i];
        if (!isfinite(x) || !isfinite(y)) { d += memcmp(&x, &y, 4) ? 1.0f : 0.0f; continue; }
        float s = fabsf(x) + fabsf(y);
        d += s > 1e-6f ? fabsf(x - y) / s : 0.0f;
    }
    return d / (float)n;
}
static int old_search(const MvecRec *r, const MvecRec *rec, const int32_t *idx, const bool *taken, const bool *rtaken,
                      int lo, int end, int at, float limit, float *dist, float *jump) {
    int best = -1;
    float bd = 2, bj = 0, j;
    for (int k = 0; k <= 2 * 24 && bd > 0; k++) {
        int i = at + (k & 1 ? (k + 1) / 2 : -(k / 2));
        if (i < lo || i >= end || taken[i] || rtaken[idx[i]]) continue;
        const MvecRec *q = &rec[idx[i]];
        if (q->ninst != r->ninst) continue;
        float d = old_distance(r, q);
        if (d >= bd) continue;
        if (old_plausible(r, q, d, end - lo == 1, limit, &j)) bd = d, best = i, bj = j;
    }
    *dist = bd, *jump = bj;
    return best;
}
static int old_search_loose(const MvecRec *r, const MvecRec *rec, const int32_t *idx, const uint64_t *keys2,
                            const bool *rtaken, int lo, int count, float limit, float *dist, float *jump) {
    int best = -1;
    float bd = 0.01f, bj = 0, j;
    for (int i = lo, n = 0; i < count && keys2[i] == r->key2 && n < 64 && bd > 0; i++, n++) {
        if (rtaken[idx[i]]) continue;
        const MvecRec *q = &rec[idx[i]];
        float d = old_distance(r, q);
        if (d >= bd) continue;
        if (old_plausible(r, q, d, false, limit, &j)) bd = d, best = i, bj = j;
    }
    *dist = bd, *jump = bj;
    return best;
}

static uint32_t seed = 1859;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return seed % n; }
static float bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static float odd_value(void) {
    switch (rnd(12)) {
    case 0: return NAN;
    case 1: return bits(0x7fc00000u + rnd(4));  // (numbers that are none, with other bits)
    case 2: return INFINITY;
    case 3: return -INFINITY;
    case 4: return FLT_MAX;
    case 5: return -FLT_MAX;
    case 6: return bits(0x7f000000u - 2 + rnd(5));  // (about half the largest float)
    case 7: return -0.0f;
    case 8: return bits(rnd(3));  // (denormal)
    case 9: return 5e-7f;
    case 10: return bits(rnd(UINT32_MAX));
    default: return 0;
    }
}

// Random draws against random records, by both searches, old and new: the same place, distance and jump
static void compare(int rounds) {
    enum { CAP = 160 };
    static MvecRec rec[CAP], r;
    static int32_t idx[CAP];
    static bool taken[CAP], rtaken[CAP];
    static uint64_t keys2[CAP];
    static const float limits[] = {1, 1, 1, 0.001f, 5, INFINITY}, steps[] = {0, 1e-4f, 0.01f, 0.5f, 1, 2, 3, 70};
    static const uint8_t sizes[] = {48, 48, 36, 24, 12, 4, 1, 0};
    static const int counts[] = {0, 1, 2, 23, 24, 25, 26, 48, 49, 50, 63, 64, 65, 66, 100, CAP};
    long found[2] = {0}, none[2] = {0}, moved = 0, ties = 0, odd_dist = 0, wrong = 0;
    for (int t = 0; t < rounds; t++) {
        int n = rnd(3) ? counts[rnd(sizeof counts / sizeof *counts)] : (int)rnd(CAP + 1);
        uint8_t nfeat = sizes[rnd(sizeof sizes)];
        float limit = limits[rnd(6)], step = steps[rnd(8)], base[MVEC_FEAT];
        bool odd = !rnd(3), whole = rnd(2);  // (whole: jumps of exactly the limit and equal distances)
        int free_of = (int)rnd(4) * 3, keys = 1 + (int)rnd(3);
        for (int i = 0; i < MVEC_FEAT; i++) base[i] = whole ? (float)rnd(5) : (float)rnd(4000000) / 1000 - 2000;
        for (int k = 0; k <= n && k <= CAP; k++) {
            MvecRec *q = k < n ? &rec[k] : &r;
            memset(q, 0, sizeof *q);
            q->nfeat = rnd(40) ? nfeat : sizes[rnd(sizeof sizes)];
            q->ninst = !rnd(20);
            q->prev = (int32_t)rnd(3) - 1;
            q->jump = rnd(2) ? 0 : whole ? (float)rnd(4) : (float)rnd(3000) / 1000;
            memcpy(q->feat, base, sizeof base);
            int changes = rnd(4) ? (int)rnd(4) : (int)rnd(MVEC_FEAT);
            for (int c = 0; c < changes; c++) q->feat[rnd(MVEC_FEAT)] += step * (whole ? (float)rnd(3) - 1 : (float)rnd(2001) / 1000 - 1);
            if (odd) for (int c = (int)rnd(3); c > 0; c--) q->feat[rnd(MVEC_FEAT)] = odd_value();
            q->huge = mvec_huge(q->feat, q->nfeat);
        }
        for (int i = 0; i < n; i++) idx[i] = i, taken[i] = free_of && !rnd((uint32_t)free_of), rtaken[i] = free_of && !rnd((uint32_t)free_of);
        for (int i = n - 1; i > 0; i--) { int o = (int)rnd((uint32_t)i + 1); int32_t x = idx[i]; idx[i] = idx[o], idx[o] = x; }
        for (int i = 0; i < n; i++) keys2[i] = (uint64_t)(i * keys / n);
        r.key2 = rnd((uint32_t)keys);
        for (int loose = 0; loose < 2; loose++) {
            float d0 = 0, j0 = 0, d1 = 0, j1 = 0;
            int a, b, lo = n ? (int)rnd((uint32_t)n) : 0;
            if (loose) {
                for (lo = 0; lo < n && keys2[lo] < r.key2; ) lo++;
                a = old_search_loose(&r, rec, idx, keys2, rtaken, lo, n, limit, &d0, &j0);
                b = mvec_search_loose(&r, rec, idx, keys2, rtaken, lo, n, limit, &d1, &j1);
            } else {
                if (!n) continue;
                if (rnd(2)) lo = 0;
                int end = rnd(2) ? n : lo + 1 + (int)rnd((uint32_t)(n - lo)), at = lo + (int)rnd((uint32_t)(end - lo));
                a = old_search(&r, rec, idx, taken, rtaken, lo, end, at, limit, &d0, &j0);
                b = mvec_search(&r, rec, idx, taken, rtaken, lo, end, at, limit, &d1, &j1);
            }
            if (a != b || memcmp(&d0, &d1, 4) || memcmp(&j0, &j1, 4)) {
                if (wrong++ < 5) printf("round %d search %d: place %d / %d, distance %g / %g, jump %g / %g\n", t, loose, a, b, d0, d1, j0, j1);
            }
            a < 0 ? none[loose]++ : found[loose]++;
            if (a >= 0) {
                moved += j0 > 0, odd_dist += isnan(d0);
                for (int i = 0; i < n; i++)
                    if (i != a && old_distance(&r, &rec[idx[i]]) == d0) { ties++; break; }
            }
        }
    }
    printf("mvec match: %d rounds, near search %ld found %ld none, loose %ld found %ld none; %ld moved, %ld with a tie, "
           "%ld with no number for a distance; %ld different\n",
           rounds, found[0], none[0], found[1], none[1], moved, ties, odd_dist, wrong);
    CHECK(!wrong && found[0] && none[0] && found[1] && none[1] && moved && ties && odd_dist);
}

static bool plausible(const float *a, const float *b, float rec_jump, float limit) {
    return mvec_fingerprint_jump(a, b, 24, mvec_jump_limit(rec_jump, limit)) >= 0;
}

int main(int argc, char **argv) {
    float a[24], b[24];
    // Two still trees of one mesh 72 m apart (2026-12-19, the save's place: fingerprint distance 0.0009): refused
    object(a, 1971.9f, 281.8f, 972.6f);
    object(b, 2042.3f, 281.8f, 972.6f);
    CHECK(mvec_fingerprint_jump(a, b, 24, INFINITY) > 70 && !plausible(a, b, 0, 1));
    // Trees a few metres apart in a forest: refused too
    object(b, 1971.9f, 281.8f, 975.6f);
    CHECK(!plausible(a, b, 0, 1));
    // The same tree: equal fingerprints
    object(b, 1971.9f, 281.8f, 972.6f);
    CHECK(mvec_fingerprint_jump(a, b, 24, INFINITY) == 0 && plausible(a, b, 0, 1));
    // An object that stood still starts to move (5 cm, a turn of its rotation): kept
    object(b, 1971.95f, 281.8f, 972.6f);
    b[0] = 0.99f, b[2] = 0.14f;
    CHECK(plausible(a, b, 0, 1));
    // A fast object (1.5 m a frame) going on at 2.5 m: kept; one that moved 1.5 m and now 4 m away: refused
    object(b, 1974.4f, 281.8f, 972.6f);
    CHECK(plausible(a, b, 1.5f, 1));
    object(b, 1975.9f, 281.8f, 972.6f);
    CHECK(!plausible(a, b, 1.5f, 1));
    // Values that are no finite floats don't count (they are compared in the fingerprint distance)
    union { unsigned u; float f; } nan_bits = {0x7fc00001u};
    object(b, 1971.9f, 281.8f, 972.6f);
    b[20] = nan_bits.f;
    CHECK(mvec_fingerprint_jump(a, b, 24, INFINITY) == 0);
    // No limit (SAVAGEWIND_MVEC_JUMP=0 in mvec.c: INFINITY): everything is kept, as before
    object(b, 2042.3f, 281.8f, 972.6f);
    CHECK(plausible(a, b, 0, INFINITY));
    compare(argc > 1 ? atoi(argv[1]) : 200000);
    if (fails) return 1;
    printf("mvec match: ok\n");
    return 0;
}
