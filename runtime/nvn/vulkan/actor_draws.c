// Which of the game's things a draw is of (Accessibility > Outlines, #1379): the model file its vertices are in. A model
// (a BFRES file: "FRES", its size at +0x1c and its name at +0x10) is loaded whole into the game's heap at a page
// boundary, and its vertex buffers are drawn from there. Read only; the game's code isn't touched. Render thread.
#include <string.h>

#include "../../kernel.h"
#include "../../rt.h"
#include "actor_draws.h"

#define PAGE 0x1000ull
#define REACH (48ull << 20)  // (no model file of the game is larger)

static struct { uint64_t page; uint32_t when; uint8_t kind; } memo[4096];

static uint64_t file_of(uint64_t a) {
    uint64_t top = HEAP_BASE + kernel_heap_size();
    if (a < HEAP_BASE || a >= top) return 0;
    for (uint64_t p = a & ~(PAGE - 1); p >= HEAP_BASE && a - p < REACH; p -= PAGE) {
        const uint32_t *w = (const uint32_t *)(uintptr_t)p;
        if (w[0] == 0x53455246 && w[1] == 0x20202020) return a - p < w[7] ? p : 0;
    }
    return 0;
}

const char *actor_draw_file(uint64_t vertices) {
    uint64_t p = file_of(vertices);
    if (!p) return NULL;
    uint32_t off = *(const uint32_t *)(uintptr_t)(p + 0x10), size = *(const uint32_t *)(uintptr_t)(p + 0x1c);
    return off && off + 64 < size ? (const char *)(uintptr_t)(p + off) : NULL;
}

// Things to pick up, by the start of their model's name (what grows has the scenery's Obj_)
static const char *const items[] = {
    "Item_", "Obj_Mashroom", "Obj_Fruit", "Obj_Acorn_", "Obj_Nut_", "Obj_PlantCarrot", "Obj_Plant_Aloe", "Obj_Plant_Artichoke",
    "Obj_Plant_Radish", "Obj_Plant_Get_Radish", "Obj_Plant_Lotus", "Obj_Plant_Herb", "Obj_FlowerBellflower",
    "Obj_FlowerChemical", "Obj_FlowerPrincess", "Obj_FlowerVioletCliff", "DgnObj_KeySmall", "Animal_Beetle",
    "Animal_Butterfly", "Animal_Crab", "Animal_Dragonfly", "Animal_Firefly", "Animal_Insect"};

static int kind_of(uint64_t a) {
    const char *n = actor_draw_file(a);
    if (!n) return ACTOR_NONE;
    if (!strncmp(n, "Enemy_", 6)) return ACTOR_ENEMY;
    if (!strncmp(n, "Item_Conductor", 14)) return ACTOR_NONE;  // (the Sheikah Slate at Link's belt)
    for (unsigned i = 0; i < sizeof items / sizeof *items; i++)
        if (!strncmp(n, items[i], strlen(items[i]))) return ACTOR_ITEM;
    return ACTOR_NONE;
}

int actor_draw_kind(uint64_t vertices, uint32_t frame) {
    uint64_t page = vertices / PAGE;
    unsigned h = (unsigned)((page * 0x9e3779b97f4a7c15ull) >> 52);
    if (memo[h].page == page && frame - memo[h].when < 60) return memo[h].kind;  // (the heap's place is used again later)
    memo[h].page = page, memo[h].when = frame - (h & 31);  // (not all of them looked up again in the same frame)
    return memo[h].kind = (uint8_t)kind_of(vertices);
}
