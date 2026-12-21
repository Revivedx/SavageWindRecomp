// Per-object motion vectors (mvec.c): whether a previous frame's record can be a draw's, by how far its fingerprint
// moved (tests/test_mvec_match.c)
#pragma once
#include <math.h>
#include <stdbool.h>

// The largest change of a fingerprint value between two fingerprints of n values (finite values: the others count in
// mvec.c's fingerprint_distance)
static inline float mvec_fingerprint_jump(const float *a, const float *b, int n) {
    float j = 0;
    for (int i = 0; i < n; i++)
        if (isfinite(a[i]) && isfinite(b[i]) && fabsf(a[i] - b[i]) > j) j = fabsf(a[i] - b[i]);
    return j;
}

// A record whose fingerprint changed by jump can be the draw's when the object moved at most twice as far as between
// the record and its own match (rec_jump: 0 when it stood still or had none), or limit (world units)
static inline bool mvec_jump_plausible(float jump, float rec_jump, float limit) { return jump <= fmaxf(limit, 2 * rec_jump); }
