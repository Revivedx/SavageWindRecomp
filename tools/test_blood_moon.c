// The blood moon request (runtime/blood_moon.c): the game's relief request found in synthetic code, and a request that
// waits for play before it reaches the game; then the reason of one the game starts by itself, taken once and with the
// heaps' figures (#1762). No game files or renderer. make test-blood-moon
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/blood_moon.c"
#ifdef _WIN32
#include <windows.h>
static void *map_at(uint64_t a, size_t n) { return VirtualAlloc((void *)(uintptr_t)a, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
#else
#include <sys/mman.h>
static void *map_at(uint64_t a, size_t n) {
    void *p = mmap((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
#endif

GameSites g_site;
static bool menu_up, title;
bool menu_input_captured(void) { return menu_up; }
bool framepace_title_ui(void) { return title; }
bool framepace_loading_ui(void) { return false; }
bool framepace_paused(void) { return false; }
bool framepace_in_event(void) { return false; }
void (*rt_crash_memory_note)(void);
bool control_mem_peek(uint64_t a, void *b, size_t n) {
    if (!guest_pointer(a, n)) return false;
    memcpy(b, (const void *)(uintptr_t)a, n);
    return true;
}
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

static void put64(uint64_t a, uint64_t v) { *(uint64_t *)(uintptr_t)a = v; }
static void put32(uint64_t a, uint32_t v) { *(uint32_t *)(uintptr_t)a = v; }

// The game's objects, as far as the log line reads them, in memory where the guest's is
static bool test_reason(void) {
    uint64_t m = GUEST_LO + 0x200000000ull;  // (free address space in this test)
    if (map_at(m, 0xa00000) != (void *)(uintptr_t)m) return false;
    uint64_t owner = m, object = m + 0x100, status = m + 0x200, mgr = m + 0x1000, heap = m + 0x300, list = mgr + 0x9c0928;
    uint64_t tex = m + 0x400, handle = m + 0x600, unit = m + 0x900, pool = m + 0x9d0000;
    assert(!take_reason(owner));  // not made yet
    put64(owner, object), put64(object + 0x28, status);
    assert(!take_reason(owner));
    put32(status + 8, WHY_TEXTURES);  // (a cause noted, no moon asked for)
    assert(!take_reason(owner) && *(uint32_t *)(uintptr_t)(status + 8) == WHY_TEXTURES);
    put32(status + 8, WHY_RESOURCES | WHY_HEAP_S);  // (another heap low: not the textures)
    assert(take_reason(owner) == (WHY_RESOURCES | WHY_HEAP_S) && !blood_moon_textures_out());
    put32(status + 8, WHY_RESOURCES | WHY_TEXTURES);
    assert(take_reason(owner) == (WHY_RESOURCES | WHY_TEXTURES) && blood_moon_textures_out() && !take_reason(owner));

    // one heap watched (64 of 100 MB), a pool with 500 of 512 MB taken and a texture that did not fit
    const char *heap_name = "ForResourceS", *tex_name = "Model/Test.Tex.bfres";
    strcpy((char *)(uintptr_t)(m + 0x800), heap_name), strcpy((char *)(uintptr_t)(m + 0x840), tex_name);
    float share = 5;
    put32(list + 0x14, 8), put64(list + 8, unit + 8), put64(unit + 8 + 8, list);
    put64(heap + 0x28, m + 0x800), put64(unit + 0x20, heap), memcpy((void *)(uintptr_t)(unit + 0x28), &share, 4);
    put64(unit + 0xa8, 64ull << 20), put32(unit + 0xd0, 100u << 20);
    put64(mgr + 0x9c0c40, tex), put64(tex + 0x20, pool);
    put64(pool + 0x5db8, 500ull << 20), put64(pool + 0x5dc0, 12ull << 20);
    put32(tex + 0x118 + 0x14, 0x118), put64(tex + 0x120, handle + 0x118), put64(handle + 0x118 + 8, tex + 0x118);
    *(uint8_t *)(uintptr_t)(handle + 0x19) = 2, put64(handle + 0x168, m + 0x840);
    char fig[600];
    resource_figures(mgr, 1, fig, sizeof fig);
    assert(!strcmp(fig, "ForResourceS 64 of 100 MB, texture pool 500 of 512 MB, 1 textures without room, first Model/Test.Tex.bfres"));
    resource_figures(0, 1, fig, sizeof fig);
    assert(!fig[0]);
    // a second one left out: both named in a crash's report, one in the blood moon's line
    put64(handle + 0x118 + 8, m + 0xc18), put64(m + 0xc18 + 8, tex + 0x118);
    *(uint8_t *)(uintptr_t)(m + 0xb00 + 0x19) = 5, put64(m + 0xb00 + 0x168, m + 0x800);
    resource_figures(mgr, 6, fig, sizeof fig);
    assert(strstr(fig, "2 textures without room, first Model/Test.Tex.bfres, ForResourceS"));
    resource_figures(mgr, 1, fig, sizeof fig);
    assert(!strcmp(strstr(fig, "2 textures"), "2 textures without room, first Model/Test.Tex.bfres"));
    return true;
}

int main(void) {
    uint32_t code[128] = {0};
    // Accessor at +0x100: singleton at +0x1000, tail call backwards to predicate at +0x20.
    code[0x100 / 4] = 0xb0000008;
    code[0x104 / 4] = 0x91000108;
    code[0x108 / 4] = 0xf9400100;
    code[0x10c / 4] = 0x17ffffc5;
    code[0x34 / 4] = 0xb9417408;
    code[0x38 / 4] = 0xaa0003f4;
    code[0x3c / 4] = 0x37600228;  // tbnz w8, #12, +0x80
    code[0x80 / 4] = 0x12137908;
    code[0x84 / 4] = 0xb9017688;
    assert(find_relief_root(code, sizeof code, MAIN_BASE, MAIN_BASE + 0x1000, MAIN_BASE + 0x2000) == MAIN_BASE + 0x1000);
    code[0x80 / 4] ^= 1;  // reject a branch that does not consume the relief bit
    assert(!find_relief_root(code, sizeof code, MAIN_BASE, MAIN_BASE + 0x1000, MAIN_BASE + 0x2000));
    code[0x80 / 4] ^= 1;
    code[0x3c / 4] = 0x3767ffe8;  // branch beyond the supplied image
    assert(!find_relief_root(code, sizeof code, MAIN_BASE, MAIN_BASE + 0x1000, MAIN_BASE + 0x2000));
    code[0x3c / 4] = 0x37600228;
    assert(!find_relief_root(code, sizeof code, MAIN_BASE, MAIN_BASE + 0x1800, MAIN_BASE + 0x2000));
    assert(!find_relief_root(code, 0x80, MAIN_BASE, MAIN_BASE + 0x1000, MAIN_BASE + 0x2000));
    assert(signed_imm(0x3ffffff, 26) == -1);
    assert(!guest_pointer(0, 1) && !guest_pointer(GUEST_HI - 1, 8));
    assert(guest_pointer(GUEST_LO, 8));

    // No world: refused. On the title: refused. A pending request stays while a menu is up, and a reset drops it.
    assert(!blood_moon_request() && !blood_moon_pending());
    title = true;
    assert(!blood_moon_request());
    title = false;
    atomic_store(&pending, true);
    menu_up = true;
    blood_moon_frame();
    assert(blood_moon_pending());
    relief_root = MAIN_BASE + 0x1000;
    blood_moon_reset();
    assert(!blood_moon_pending() && !relief_root);
    menu_up = false;
    blood_moon_frame();
    bool reason = test_reason();
    printf("blood moon: relief layout, no world, title, waiting behind a menu and reset%s passed\n",
           reason ? ", the reason and its figures" : "");
}
