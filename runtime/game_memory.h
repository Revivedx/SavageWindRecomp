// The game's memory (settings.h game_memory_mb, Mods > More memory for HD textures): the sizes of the game's heap and of the
// texture pool in it, and which PC gets the third step, Maximum. No game and no renderer (tests/test_game_memory.c);
// runtime/kernel.c uses them.
#pragma once
#include "rt.h"

#define GAME_HEAP_CONSOLE 0xC3000000ull    // 3120 MB
#define GAME_HEAP_LEAST_MORE 0xA000000ull  // 160 MB: with less added, the parts below that grow take more than that
#define GAME_HEAP_ON      0x180000000ull   // 6144 MB: On
#define GAME_HEAP_ON_TOP  0x183000000ull   // (the most a number written in savagewind.ini gives short of Maximum)
#define GAME_HEAP_MAXIMUM 0x200000000ull   // 8192 MB: Maximum, Windows only (rt.h HEAP_MAX_LARGEST)
#define GAME_MEMORY_ON_MB ((int)(GAME_HEAP_ON >> 20))
#define GAME_MEMORY_MAXIMUM_MB ((int)(GAME_HEAP_MAXIMUM >> 20))

typedef struct {
    uint64_t heap;       // what the game asks for at start
    uint64_t limit;      // HEAP_MAX: the renderer's view of it; another one is another variant of the shaders that read it
    uint64_t placement;  // the part of heap for the map's bigger placement lists (runtime/draw_distance.c)
    bool maximum;
} GameMemory;

static inline GameMemory game_memory_plan(int mb, uint64_t placement) {
    GameMemory m = {GAME_HEAP_CONSOLE + placement, HEAP_MAX_CONSOLE, placement, false};
    if (mb <= 0) return m;
    uint64_t want = (uint64_t)mb << 20, room = HEAP_MAX_CONSOLE - GAME_HEAP_CONSOLE;
    if (want < GAME_HEAP_CONSOLE + GAME_HEAP_LEAST_MORE) want = GAME_HEAP_CONSOLE;
    if (want >= GAME_HEAP_MAXIMUM && GAME_HEAP_MAXIMUM + room <= HEAP_MAX_LARGEST) want = GAME_HEAP_MAXIMUM, m.maximum = true;
    else if (want > GAME_HEAP_ON_TOP) want = GAME_HEAP_ON_TOP;
    m.heap = want + placement;
    m.limit = (want + room + 0xFFFFFFull) & ~0xFFFFFFull;  // (16 MB steps)
    return m;
}

// What was added to the game's own heap, less the placement lists' part: the heaps inside it grow by shares of this
static inline uint64_t game_memory_added(const GameMemory *m) { return m->heap - m->placement - GAME_HEAP_CONSOLE; }

// The other big parts of what was added: TexArcWork (kernel.c rt_game_heap_grow), the rest of FixedHeap's
// (rt_game_fixed_heap), ForResourceL or StarterPackMgr inside it (rt_game_resource_heap), and the smaller heaps
// (tools/patches.py _game_heap_pick, those not in FixedHeap: UiHeap 27 MB, HavokMainHeap 10.5, the rest 7)
#define GAME_MEMORY_FIXED_MORE 0x2A00000ull
#define GAME_MEMORY_SMALL_MORE 0x2D00000ull
static inline uint64_t game_memory_textures_work(const GameMemory *m) {
    uint64_t add = game_memory_added(m) / 4;
    return (add > 0x2B000000ull ? 0x2B000000ull : add) & ~0xFFFFFull;
}
static inline uint64_t game_memory_resources(const GameMemory *m) {
    uint64_t add = game_memory_added(m) / 6;
    return add > 0x20000000ull ? 0x20000000ull : add;
}
// What those and a texture pool of so much (500 MB at first) leave of it for the rest of the game; below 0, the game has less
// than on the console. At 2350 and 2516 MB with On it had no room for the map's object placement and crashed as the world
// loaded (#1861, #1762); at 2200 it ran.
static inline int64_t game_memory_left(const GameMemory *m, uint64_t pool) {
    return (int64_t)game_memory_added(m) - (int64_t)(pool - 0x1F400000ull) -
           (int64_t)(game_memory_textures_work(m) + GAME_MEMORY_FIXED_MORE + game_memory_resources(m) + GAME_MEMORY_SMALL_MORE);
}

// Whether to say that More memory for HD textures would help, once textures haven't fitted for a minute (runtime/blood_moon.c):
// Off at this start and still Off, and 16 GB of RAM (Windows says a little less than the PC has)
#define GAME_MEMORY_NOTICE_RAM_MB (15 * 1024)
static inline bool game_memory_notice(int started_mb, int set_mb, int ram_mb) {
    return started_mb <= 0 && set_mb <= 0 && ram_mb >= GAME_MEMORY_NOTICE_RAM_MB;
}

// The models' texture pool (kernel.c rt_game_texture_pool): two thirds of what was added, 2032 MB in all at most, or 3500 MB
// with Maximum; never more than leaves the rest of the game what it has on the console, which a number between Off and On in
// savagewind.ini did (4096 crashed as the world loaded). uncapped (SAVAGEWIND_TEXTURE_POOL_UNCAPPED): past the 2032 MB as well;
// packs: what bigger shrine packs take (kernel.c shrine_extra). *asked: what it would be without that.
#define GAME_MEMORY_POOL_ON 0x7f000000ull
static inline uint64_t game_memory_pool(const GameMemory *m, uint64_t size, bool uncapped, uint64_t packs, uint64_t *asked) {
    if (m->maximum) return *asked = 0xDAC00000ull;
    uint64_t add = game_memory_added(m) / 3 * 2;
    if (add > 0x80000000ull) add = 0x80000000ull;
    uint64_t total = size + (add & ~0xFFFFFull);
    if (total > GAME_MEMORY_POOL_ON && !uncapped) total = GAME_MEMORY_POOL_ON;
    *asked = total;
    if (!add) return total;
    int64_t over = (int64_t)packs - game_memory_left(m, total);
    if (over > 0) total -= ((uint64_t)over + 0xFFFFFull) & ~0xFFFFFull;
    uint64_t least = m->heap - m->placement >= GAME_HEAP_ON ? GAME_MEMORY_POOL_ON : size;  // (On's is never cut)
    return total < least || total > *asked ? least : total;
}

// Why this PC can't have Maximum. It takes 13 to 15 GB of RAM and up to 4.7 GB of video memory with a pack (#1861), and has
// only run on Windows with an NVIDIA card: past 4 GB the other drivers read the game's memory in another way (exec.c
// vk_translator_setup), and so do NVIDIA's that give it in two pieces (#1748), whose second one would be past what a shader
// can read. "Use less RAM" (sparse_heap) hasn't run with it either.
typedef enum { GAME_MEMORY_FITS, GAME_MEMORY_SYSTEM, GAME_MEMORY_CARD, GAME_MEMORY_RAM, GAME_MEMORY_VRAM, GAME_MEMORY_DRIVER,
               GAME_MEMORY_SPARSE, GAME_MEMORY_FREE } GameMemoryWhy;
typedef struct { bool nvidia, sparse; uint64_t vram_mb, alloc_max; } GameMemoryCard;  // (alloc_max: the driver's most at once)
#define GAME_MEMORY_MAXIMUM_RAM_MB 30000   // (32 GB, less what Windows and the board keep)
#define GAME_MEMORY_MAXIMUM_VRAM_MB 7600   // (8 GB, less what the driver keeps)
// The memory (RAM and page file) that has to be free at the start, 18.5 GB: 14.5 for the game, and 4 left for Windows and the
// other programs. Measured with the HD pack over 28 minutes about the map: 14.1 GB taken after ten minutes, then nearly level,
// 14.5 at most. Out of it, any program of the PC can fail, not only this one.
#define GAME_MEMORY_MAXIMUM_FREE_MB (14848 + 4096)

static inline GameMemoryWhy game_memory_maximum_why(int ram_mb, int free_mb, const GameMemoryCard *card) {  // (free_mb 0, card NULL: not known)
#ifndef _WIN32
    return GAME_MEMORY_SYSTEM;
#endif
    if (card && !card->nvidia) return GAME_MEMORY_CARD;
    if (ram_mb < GAME_MEMORY_MAXIMUM_RAM_MB) return GAME_MEMORY_RAM;
    if (card && card->vram_mb < GAME_MEMORY_MAXIMUM_VRAM_MB) return GAME_MEMORY_VRAM;
    if (card && card->alloc_max < game_memory_plan(GAME_MEMORY_MAXIMUM_MB, 0).limit) return GAME_MEMORY_DRIVER;
    if (card && card->sparse) return GAME_MEMORY_SPARSE;
    return free_mb && free_mb < GAME_MEMORY_MAXIMUM_FREE_MB ? GAME_MEMORY_FREE : GAME_MEMORY_FITS;  // (last: it can change)
}
