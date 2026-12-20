// A fragment shader binary of the game's (a 0x30-byte NVN header, the SPH, then the Maxwell code) that samples a
// depth-compare texture with the LOD the hardware works out inside a loop: TEX / TEX.B with depth compare and no LOD of
// its own, or TEXS 2D with depth compare (texture_info 4), between a backward BRA and its target. In BOTW these are the
// light shafts of agl_technique.sharcb (36 shaders: up to 8 loops over the shadow cascades), and AMD's Windows driver
// crashed compiling three of them (#1766): translate.c maxwell_dref_grad, precompile.c amd_loop_shadow. Nothing else
// of the game's has such a sample in a loop. The code ends where the translator's does (translate.c code_end), so any
// size that covers it gives the same answer. tests/test_loop_shadow.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline bool loop_shadow_sample(const uint8_t *blob, size_t max_size) {
    if (max_size <= 0x80) return false;
    const uint8_t *c = blob + 0x80;
    size_t n = (max_size - 0x80) / 8, end = 0;
    if (n > 8192) n = 8192;
    for (size_t i = 0; i < n; i++) {  // (code_end: a branch to itself after the code, or a zero word)
        uint64_t w;
        if (i % 4 == 0) continue;
        memcpy(&w, c + i * 8, 8);
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && (int64_t)(w << 20) >> 40 == -8 && end) break;
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    for (size_t i = 1; i < end; i++) {
        uint64_t w;
        if (i % 4 == 0) continue;  // (scheduling words)
        memcpy(&w, c + i * 8, 8);
        if ((w & 0xfff0000000000020ull) != 0xe240000000000000ull) continue;  // BRA (translate.c flow_kind)
        int64_t to = (int64_t)i * 8 + 8 + ((int64_t)(w << 20) >> 40);  // (bits 20-43, signed)
        if (to < 0 || to > (int64_t)i * 8) continue;  // (forward)
        for (size_t j = (size_t)to / 8; j < i; j++) {
            uint64_t x;
            if (j % 4 == 0) continue;
            memcpy(&x, c + j * 8, 8);
            bool tex = (x & 0xfc38000000000000ull) == 0xc038000000000000ull && (x >> 50 & 1) && !(x >> 55 & 7);
            bool tex_b = (x & 0xfff8000000000000ull) == 0xdeb8000000000000ull && (x >> 50 & 1) && !(x >> 37 & 7);
            bool texs = (x & 0xf600000000000000ull) == 0xd000000000000000ull && (x >> 53 & 15) == 4;
            if (tex || tex_b || texs) return true;
        }
    }
    return false;
}
