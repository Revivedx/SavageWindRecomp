// Mods > More memory for HD textures (runtime/game_memory.h, #1861): Off and On keep the sizes they had, to the byte, a number
// between them leaves the game what it has on the console, and
// Maximum is only for a PC that can hold it.
#include "game_memory.h"
#include <stdio.h>

uint64_t g_heap_max;
static int bad;
#define CHECK(c) do { if (!(c)) printf("FAIL %d: %s\n", __LINE__, #c), bad++; } while (0)

// kernel.c as it was before Maximum (080-n3 d6372321), for a heap of at most 6.25 GB
static void before(int mb, uint64_t placement, uint64_t *heap, uint64_t *limit, uint64_t *pool) {
    uint64_t console = 0xC3000000ull, h = console + placement, l = 0xD0000000ull;
    if (mb > 0) {
        uint64_t want = (uint64_t)mb << 20, room = 0xD0000000ull - console, largest = 0x190000000ull;
        if (want < console) want = console;
        if (want > largest - room) want = largest - room;
        want &= ~0xFFFFFull;
        h = want + placement;
        l = (want + room + 0xFFFFFFull) & ~0xFFFFFFull;
    }
    uint64_t add = (h - placement - console) / 3 * 2;
    if (add > 0x80000000ull) add = 0x80000000ull;
    *heap = h, *limit = l, *pool = 0x1F400000ull + (add & ~0xFFFFFull);
    if (*pool > 0x7f000000ull) *pool = 0x7f000000ull;
}

int main(void) {
    static const uint64_t placements[] = {0, 22u << 20, 100u << 20};
    int same = 0, cut = 0;
    uint64_t a;
    for (int p = 0; p < 3; p++)
        for (int mb = -1; mb < 8192; mb++) {
            uint64_t h, l, t;
            before(mb, placements[p], &h, &l, &t);
            GameMemory m = game_memory_plan(mb, placements[p]);
            uint64_t pool = game_memory_pool(&m, 0x1F400000ull, false, 0, &a);
            // (between Off and On the pool was more than fits: now it is less, and the rest of the game has what it has on the
            // console. A heap of hardly more than that is the game's own.)
            GameMemory was = {h, l, placements[p], false};
            bool fits = h == GAME_HEAP_CONSOLE + placements[p] || game_memory_left(&was, t) >= 0;
            bool ok = fits ? m.heap == h && m.limit == l && pool == t
                           : !game_memory_added(&m) ? mb < 3280 && pool == 0x1F400000ull
                                                    : m.heap == h && m.limit == l && pool < t && a == t && pool >= 0x1F400000ull &&
                                                          game_memory_left(&m, pool) >= 0 && game_memory_left(&m, pool + (1u << 20)) < 0;
            ok = ok && !m.maximum, cut += !fits;
            if (!ok && bad++ < 5) printf("FAIL: %d MB isn't what it was\n", mb);
            same += ok;
        }
    GameMemory off = game_memory_plan(0, 0), on = game_memory_plan(GAME_MEMORY_ON_MB, 0), most = game_memory_plan(GAME_MEMORY_MAXIMUM_MB, 22u << 20);
    CHECK(off.heap == 3120ull << 20 && off.limit == 3328ull << 20 && !game_memory_added(&off) && game_memory_pool(&off, 0x1F400000ull, false, 0, &a) == 0x1F400000ull);
    CHECK(on.heap == 6144ull << 20 && on.limit == 6352ull << 20 && game_memory_pool(&on, 0x1F400000ull, false, 0, &a) == 2032ull << 20);
    CHECK(game_memory_textures_work(&on) == 688ull << 20 && game_memory_resources(&on) == 504ull << 20);
    CHECK(!game_memory_textures_work(&off) && !game_memory_resources(&off));
    // What the pool leaves for the rest of the game: 2200 MB of pool with On ran, 2350 and 2516 crashed as the world loaded
    CHECK(game_memory_left(&on, 2032ull << 20) == 213ll << 20 && game_memory_left(&on, 2200ull << 20) > 0);
    CHECK(game_memory_left(&on, 2350ull << 20) < 0 && game_memory_left(&on, 2516ull << 20) < 0);
    // SAVAGEWIND_TEXTURE_POOL_UNCAPPED: it asks for that 2516 and gets what fits, less with bigger shrine packs (#1762's: 33 MB)
    uint64_t most_on = game_memory_pool(&on, 0x1F400000ull, true, 0, &a);
    CHECK(a == 2516ull << 20 && most_on == 2245ull << 20 && game_memory_left(&on, most_on) == 0);
    CHECK(game_memory_pool(&on, 0x1F400000ull, true, 33ull << 20, &a) == 2212ull << 20 && a == 2516ull << 20);
    CHECK(game_memory_pool(&on, 0x1F400000ull, true, 256ull << 20, &a) == 2032ull << 20);  // (never less than without it)
    for (int mb = 0; mb < 8192; mb++) {
        GameMemory m = game_memory_plan(mb, 60ull << 20);
        uint64_t normal = game_memory_pool(&m, 0x1F400000ull, false, 0, &a), more = game_memory_pool(&m, 0x1F400000ull, true, 0, &a);
        CHECK(more == normal || (more > normal && more <= a && game_memory_left(&m, more) >= 0));
        CHECK(more != 2350ull << 20 && more != 2516ull << 20);
    }
    CHECK(HEAP_BASE + HEAP_MAX_LARGEST <= GUEST_HI && GUEST_HI <= 1ull << 39 && GUEST_HI >= GUEST_HI_SAID);
    // The notice that More memory for HD textures would help: Off when the game started and still Off, 16 GB of RAM or more
    CHECK(game_memory_notice(0, 0, 32680) && game_memory_notice(0, 0, 16300) && game_memory_notice(0, 0, 15360));
    CHECK(!game_memory_notice(0, 0, 15359) && !game_memory_notice(0, 0, 8100));
    CHECK(!game_memory_notice(GAME_MEMORY_ON_MB, GAME_MEMORY_ON_MB, 32680));   // (On, and the pool is full all the same)
    CHECK(!game_memory_notice(0, GAME_MEMORY_ON_MB, 32680));                   // (turned on already: from the next start)
    CHECK(!game_memory_notice(GAME_MEMORY_ON_MB, 0, 32680));                   // (not what this start's textures ran into)
    GameMemoryCard c = {.nvidia = true, .vram_mb = 12113, .alloc_max = ~0ull};
#ifdef _WIN32
    CHECK(most.maximum && most.heap == (8192ull + 22) << 20 && most.limit == 8400ull << 20 && most.limit <= HEAP_MAX_LARGEST);
    CHECK(game_memory_pool(&most, 0x1F400000ull, false, 0, &a) == 3500ull << 20);
    CHECK(game_memory_left(&most, 3500ull << 20) > game_memory_left(&on, 2032ull << 20));
    CHECK(game_memory_left(&most, 3500ull << 20) == 785ll << 20);
    CHECK(game_memory_pool(&most, 0x1F400000ull, true, 0, &a) == 3500ull << 20 && a == 3500ull << 20);
    CHECK(game_memory_plan(100000, 0).heap == 8192ull << 20);
    CHECK(game_memory_maximum_why(32680, 0, NULL) == GAME_MEMORY_FITS && game_memory_maximum_why(32680, 0, &c) == GAME_MEMORY_FITS);
    CHECK(game_memory_maximum_why(16300, 0, NULL) == GAME_MEMORY_RAM && game_memory_maximum_why(24500, 0, &c) == GAME_MEMORY_RAM);
    c.vram_mb = 8188; CHECK(game_memory_maximum_why(32680, 0, &c) == GAME_MEMORY_FITS);
    c.vram_mb = 6144; CHECK(game_memory_maximum_why(32680, 0, &c) == GAME_MEMORY_VRAM);
    c.vram_mb = 12113, c.alloc_max = 4096ull << 20; CHECK(game_memory_maximum_why(32680, 0, &c) == GAME_MEMORY_DRIVER);  // (#1748)
    c.alloc_max = 8400ull << 20; CHECK(game_memory_maximum_why(32680, 0, &c) == GAME_MEMORY_FITS);
    c.sparse = true; CHECK(game_memory_maximum_why(32680, 0, &c) == GAME_MEMORY_SPARSE);
    // Too little memory free at the start (18.5 GB), told last: the other reasons don't go away by closing programs
    CHECK(game_memory_maximum_why(32680, 17000, &c) == GAME_MEMORY_SPARSE && game_memory_maximum_why(16300, 9000, NULL) == GAME_MEMORY_RAM);
    c.sparse = false; CHECK(game_memory_maximum_why(32680, 18943, &c) == GAME_MEMORY_FREE);
    CHECK(game_memory_maximum_why(32680, 18944, &c) == GAME_MEMORY_FITS && game_memory_maximum_why(32680, 12000, NULL) == GAME_MEMORY_FREE);
    c.sparse = false, c.nvidia = false; CHECK(game_memory_maximum_why(65000, 0, &c) == GAME_MEMORY_CARD);
#else
    uint64_t h, l, t;
    before(8192, 22u << 20, &h, &l, &t);
    CHECK(!most.maximum && most.heap == h && most.limit == l && HEAP_MAX_LARGEST == 0x190000000ull);  // (as before: a 6192 MB one)
    CHECK(game_memory_maximum_why(65000, 0, &c) == GAME_MEMORY_SYSTEM);
#endif
    printf("game memory: %d sizes right, %d of them cut to what fits, %d bad\n", same, cut, bad);
    return bad != 0;
}
