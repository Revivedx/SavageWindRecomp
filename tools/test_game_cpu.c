// Synthetic CPUID / XGETBV values exercise the production target selection without requiring old hardware.
// make test-game-cpu
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(__x86_64__)
// each feature: where CPUID reports it (leaf, register 0..3 = eax..edx, bit); os_ymm is OSXSAVE plus XCR0's bits
static const struct { const char *name; uint32_t leaf, reg, bit; } features[] = {
    {"sse3", 1, 2, 0},     {"ssse3", 1, 2, 9},   {"sse4.1", 1, 2, 19},     {"sse4.2", 1, 2, 20},
    {"popcnt", 1, 2, 23},  {"cx16", 1, 2, 13},   {"lahf_lm", 0x80000001u, 2, 0},
    {"avx", 1, 2, 28},     {"avx2", 7, 1, 5},    {"bmi", 7, 1, 3},         {"bmi2", 7, 1, 8},
    {"f16c", 1, 2, 29},    {"fma", 1, 2, 12},    {"lzcnt", 0x80000001u, 2, 5}, {"movbe", 1, 2, 22},
    {"os_ymm", 1, 2, 27}};
#define NF (sizeof features / sizeof *features)
#define V2_MASK ((1u << 7) - 1)
#define V3_MASK ((1u << NF) - 1)
static unsigned present, queries;
static uint32_t max_leaf = 7;
static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    (void)sub;
    ++queries;
    memset(r, 0, 16);
    if (leaf == 0) { r[0] = max_leaf; return; }
    if (leaf == 0x80000000u) { r[0] = 0x80000001u; return; }
    for (unsigned i = 0; i < NF; i++)
        if (features[i].leaf == leaf && (present >> i & 1)) r[features[i].reg] |= 1u << features[i].bit;
}
static uint64_t xgetbv(void) { return present >> (NF - 1) & 1 ? 7 : 3; }  // (x87 + SSE always; YMM with os_ymm)
#define GAME_CPU_CPUID cpuid
#define GAME_CPU_XGETBV xgetbv
#endif
#include "game_cpu.h"

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)
int main(void) {
#if defined(__x86_64__)
    present = V3_MASK;
    CHECK(game_cpu_runs("-march=x86-64-v3"));
    CHECK(game_cpu_runs("-march=x86-64-v2"));
    CHECK(queries > 0);
    for (unsigned i = 0; i < NF; ++i) {
        present = V3_MASK & ~(1u << i);
        CHECK(!game_cpu_runs("-march=x86-64-v3"));
        CHECK(game_cpu_runs("-march=x86-64-v2") == (i >= 7));
    }
    present = V2_MASK;
    CHECK(game_cpu_runs("x86-64-v2"));
    CHECK(!game_cpu_runs("x86-64-v3"));
    present = 0;
    CHECK(!game_cpu_runs("x86-64-v2"));
    CHECK(!game_cpu_runs("x86-64-v3"));
    present = V3_MASK, max_leaf = 6;  // (no leaf 7: no AVX2 / BMI to read, so not v3)
    CHECK(!game_cpu_runs("x86-64-v3"));
    CHECK(game_cpu_runs("x86-64-v2"));
    max_leaf = 7;
#else
    CHECK(game_cpu_runs("x86-64-v2"));
    CHECK(game_cpu_runs("x86-64-v3"));
#endif
    CHECK(game_cpu_runs(""));
    CHECK(game_cpu_runs("-march=native"));
    CHECK(game_cpu_runs("-march=haswell"));
    puts("game CPU target checks passed");
    printf("%u checks\n", checks);
    return 0;
}
