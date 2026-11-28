// The compiler's complete x86-64 levels, not a subset of the instructions a game library may use.
//
// Read from CPUID and XGETBV here, not __builtin_cpu_supports("x86-64-v2"/"x86-64-v3"): those test level bits the
// compiler's runtime fills in, and the libgcc of the Linux build's Ubuntu 22.04 (GCC 11) never does, so every CPU
// failed the check and the AppImage refused to start ("needs a CPU with SSE4.2", on a Steam Deck too). The levels as
// the psABI defines them: v2 = CMPXCHG16B, LAHF/SAHF, POPCNT, SSE3, SSE4.1, SSE4.2, SSSE3; v3 = v2 + AVX, AVX2, BMI1,
// BMI2, F16C, FMA, LZCNT, MOVBE, and the OS saving the YMM registers (OSXSAVE, XCR0 bits 1 and 2).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#if defined(__x86_64__)
#ifndef GAME_CPU_CPUID  // (tools/test_game_cpu.c gives synthetic ones)
#include <cpuid.h>
static inline void game_cpu_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    __cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]);
}
static inline uint64_t game_cpu_xgetbv(void) {
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (uint64_t)hi << 32 | lo;
}
#define GAME_CPU_CPUID game_cpu_cpuid
#define GAME_CPU_XGETBV game_cpu_xgetbv
#endif

// 0, 2 or 3: the highest complete level the CPU and the OS give
static inline int game_cpu_level(void) {
    uint32_t r[4], max, ext_max, ecx1, ebx7 = 0, ecx81 = 0;
    GAME_CPU_CPUID(0, 0, r);
    max = r[0];
    if (max < 1) return 0;
    GAME_CPU_CPUID(1, 0, r);
    ecx1 = r[2];
    if (max >= 7) {
        GAME_CPU_CPUID(7, 0, r);
        ebx7 = r[1];
    }
    GAME_CPU_CPUID(0x80000000u, 0, r);
    ext_max = r[0];
    if (ext_max >= 0x80000001u) {
        GAME_CPU_CPUID(0x80000001u, 0, r);
        ecx81 = r[2];
    }
#define B(x, n) (((x) >> (n)) & 1)
    bool v2 = B(ecx1, 0) && B(ecx1, 9) && B(ecx1, 13) && B(ecx1, 19) && B(ecx1, 20) && B(ecx1, 23) && B(ecx81, 0);
    if (!v2) return 0;
    bool v3 = B(ecx1, 12) && B(ecx1, 22) && B(ecx1, 27) && B(ecx1, 28) && B(ecx1, 29) &&  // FMA MOVBE OSXSAVE AVX F16C
              B(ebx7, 3) && B(ebx7, 5) && B(ebx7, 8) && B(ecx81, 5);                       // BMI1 AVX2 BMI2 LZCNT
#undef B
    if (v3 && (GAME_CPU_XGETBV() & 6) != 6) v3 = false;  // (the OS saves XMM and YMM)
    return v3 ? 3 : 2;
}
#endif

// Other GENARCH values and non-x86 targets keep their existing unchecked behaviour.
static inline bool game_cpu_runs(const char *arch) {
#if defined(__x86_64__)
    if (strstr(arch, "x86-64-v3")) return game_cpu_level() >= 3;
    if (strstr(arch, "x86-64-v2")) return game_cpu_level() >= 2;
#endif
    (void)arch;
    return true;
}
