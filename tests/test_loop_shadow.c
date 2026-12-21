// runtime/nvn/maxwell/loop_shadow.h: which fragment shader binaries sample a depth-compare texture with the LOD the
// hardware works out inside a loop (AMD's driver crashed compiling some, #1766). Made-up binaries, of the layout the
// game's have: a 0x80-byte header, then code with a scheduling word before every three instructions.
#include <stdio.h>
#include <string.h>
#include "nvn/maxwell/loop_shadow.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

#define NOP 0x50b0000000070f00ull
#define TEX_DC (0xc038000000000000ull | 1ull << 50 | 1ull << 29)        // TEX 2D, depth compare, no LOD of its own
#define TEX_DC_LZ (TEX_DC | 1ull << 55)                                    // ... at LOD 0
#define TEX_PLAIN (0xc038000000000000ull | 1ull << 29)                     // no depth compare
#define TEX_B_DC (0xdeb8000000000000ull | 1ull << 50 | 1ull << 29)         // bindless
#define TEX_B_DC_LL (TEX_B_DC | 3ull << 37)                                // ... with an explicit LOD
#define TEXS_DC (0xd000000000000000ull | 4ull << 53)                       // TEXS 2D depth compare
#define TEXS_2D (0xd000000000000000ull | 1ull << 53)                       // TEXS 2D

// BRA at word `at` to word `to`
static uint64_t bra(int at, int to) {
    int64_t off = (int64_t)to * 8 - ((int64_t)at * 8 + 8);
    return 0xe240000000000000ull | ((uint64_t)off & 0xffffff) << 20 | 0xf;
}

static uint8_t code[0x80 + 8 * 64];
static size_t make(const uint64_t *w, int n) {
    memset(code, 0, sizeof code);
    for (int i = 0; i < n; i++) memcpy(code + 0x80 + 8 * i, &w[i], 8);
    return 0x80 + 8 * (size_t)n;
}

// words 1-3 and 5-7 are instructions (0 and 4: scheduling): a loop from word 1 back from word 6
static bool loop_with(uint64_t inside) {
    uint64_t w[8] = {0, NOP, inside, NOP, 0, NOP, bra(6, 1), NOP};
    return loop_shadow_sample(code, make(w, 8));
}

int main(void) {
    // the light shafts' kind
    CHECK(loop_with(TEX_DC));
    CHECK(loop_with(TEX_B_DC));
    CHECK(loop_with(TEXS_DC));
    // not that kind
    CHECK(!loop_with(TEX_DC_LZ));
    CHECK(!loop_with(TEX_B_DC_LL));
    CHECK(!loop_with(TEX_PLAIN));
    CHECK(!loop_with(TEXS_2D));
    CHECK(!loop_with(NOP));
    {  // a branch forward over the sample: no loop
        uint64_t w[8] = {0, bra(1, 6), TEX_DC, NOP, 0, NOP, NOP, NOP};
        CHECK(!loop_shadow_sample(code, make(w, 8)));
    }
    {  // the sample after the loop
        uint64_t w[8] = {0, NOP, NOP, bra(3, 1), 0, NOP, TEX_DC, NOP};
        CHECK(!loop_shadow_sample(code, make(w, 8)));
    }
    {  // a loop to its own branch (bra self: the end of the code) after a sample
        uint64_t w[8] = {0, NOP, TEX_DC, bra(3, 3), 0, NOP, NOP, NOP};
        CHECK(!loop_shadow_sample(code, make(w, 8)));
    }
    {  // a backward branch's bits in a scheduling word are no branch
        uint64_t w[8] = {0, NOP, TEX_DC, NOP, bra(4, 1), NOP, NOP, NOP};
        CHECK(!loop_shadow_sample(code, make(w, 8)));
    }
    {  // a branch to a target from a constant buffer (bit 5)
        uint64_t w[8] = {0, NOP, TEX_DC, NOP, 0, NOP, bra(6, 1) | 0x20, NOP};
        CHECK(!loop_shadow_sample(code, make(w, 8)));
    }
    {  // a branch to before the code
        uint64_t w[8] = {0, NOP, TEX_DC, NOP, 0, NOP, bra(6, -4), NOP};
        CHECK(!loop_shadow_sample(code, make(w, 8)));
    }
    {  // nested: the sample in the inner loop, seen from the outer one too
        uint64_t w[12] = {0, NOP, NOP, NOP, 0, TEX_DC, bra(6, 5), NOP, 0, NOP, bra(10, 1), NOP};
        CHECK(loop_shadow_sample(code, make(w, 12)));
    }
    // cut short: nothing past the size is read
    CHECK(!loop_shadow_sample(code, 0x80));
    CHECK(!loop_shadow_sample(code, 0));
    {
        uint64_t w[8] = {0, NOP, TEX_DC, NOP, 0, NOP, bra(6, 1), NOP};
        make(w, 8);
        CHECK(!loop_shadow_sample(code, 0x80 + 8 * 6));
        CHECK(loop_shadow_sample(code, 0x80 + 8 * 7));
    }
    if (!fails) printf("loop_shadow: all passed\n");
    return fails != 0;
}
