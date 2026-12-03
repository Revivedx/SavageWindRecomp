// Synthetic unit test for runtime/level_sensor.c (no game files required).
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "game_sites.h"
#include "level_sensor.h"
#include "rt.h"

GameSites g_site;
volatile int g_rt_unwind;
static uint64_t g_heap_size;
uint64_t kernel_heap_size(void) { return g_heap_size; }

static void assert_unavailable(void) {
    float p = -1.0f, w = -2.0f, e = -3.0f;
    assert(!level_sensor_read(&p, &w, &e));
    assert(p == -1.0f && w == -2.0f && e == -3.0f);
}

int main(void) {
    const uint64_t map_size = 0x10000;
#ifdef _WIN32
    void *mem = VirtualAlloc((void *)(uintptr_t)HEAP_BASE, map_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    assert(mem == (void *)(uintptr_t)HEAP_BASE);
#else
    void *mem = mmap((void *)(uintptr_t)HEAP_BASE, map_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(mem == (void *)(uintptr_t)HEAP_BASE);
#endif
    memset(mem, 0, map_size);
    g_heap_size = map_size;

    // Uninitialized sites
    assert_unavailable();

    uint64_t eco_ptr = 0;
    g_site.ecosystem_mgr = (uint64_t)(uintptr_t)&eco_ptr;
    g_site.level_sensor_off = 0x1d0;

    // Null / invalid Ecosystem pointers
    const uint64_t bad_ptrs[] = {0, 1, HEAP_BASE - 8, HEAP_BASE + 1, HEAP_BASE + map_size - 0x1d0,
                                 HEAP_BASE + map_size, UINT64_MAX - 7};
    for (unsigned i = 0; i < sizeof bad_ptrs / sizeof *bad_ptrs; i++) {
        eco_ptr = bad_ptrs[i];
        assert_unavailable();
    }

    // Valid Ecosystem pointer, invalid LevelSensor pointers
    eco_ptr = HEAP_BASE + 0x100;
    uint64_t *ls_slot = (uint64_t *)(uintptr_t)(eco_ptr + g_site.level_sensor_off);
    const uint64_t bad_ls[] = {0, 4, HEAP_BASE - 8, HEAP_BASE + 4, HEAP_BASE + map_size - 0x10,
                               HEAP_BASE + map_size};
    for (unsigned i = 0; i < sizeof bad_ls / sizeof *bad_ls; i++) {
        *ls_slot = bad_ls[i];
        assert_unavailable();
    }

    // Valid LevelSensor object
    uint64_t ls_addr = HEAP_BASE + 0x1000;
    *ls_slot = ls_addr;
    float *f_pts = (float *)(uintptr_t)(ls_addr + 0x08);
    float *f_wpn = (float *)(uintptr_t)(ls_addr + 0x0c);
    float *f_enm = (float *)(uintptr_t)(ls_addr + 0x10);
    *f_pts = 1250.0f;
    *f_wpn = 15.0f;
    *f_enm = 17.5f;

    // Unwind guard
    g_rt_unwind = 1;
    assert_unavailable();
    g_rt_unwind = 0;

    // Bad offset guards
    g_site.level_sensor_off = 0;
    assert_unavailable();
    g_site.level_sensor_off = 0x1d4;  // misaligned
    assert_unavailable();
    g_site.level_sensor_off = 0x1d0;

    // Valid read (all outputs + partial NULL outputs)
    float p = 0, w = 0, e = 0;
    assert(level_sensor_read(&p, &w, &e));
    assert(p == 1250.0f && w == 15.0f && e == 17.5f);
    p = 0;
    assert(level_sensor_read(&p, NULL, NULL));
    assert(p == 1250.0f);

    // Live update
    *f_pts = 2400.5f;
    *f_wpn = 28.806f;
    *f_enm = 33.607f;
    assert(level_sensor_read(&p, &w, &e));
    assert(p == 2400.5f && w == 28.806f && e == 33.607f);

    // Negative and non-finite values rejected
    const float bad_vals[] = {-1.0f, NAN, INFINITY, -INFINITY};
    for (unsigned i = 0; i < sizeof bad_vals / sizeof *bad_vals; i++) {
        *f_pts = bad_vals[i];
        assert_unavailable();
    }
    *f_pts = 100.0f;
    *f_wpn = NAN;
    assert_unavailable();
    *f_wpn = 1.2f;
    *f_enm = -0.5f;
    assert_unavailable();

#ifdef _WIN32
    VirtualFree(mem, 0, MEM_RELEASE);
#else
    munmap(mem, map_size);
#endif
    puts("level_sensor: all checks passed");
    return 0;
}
