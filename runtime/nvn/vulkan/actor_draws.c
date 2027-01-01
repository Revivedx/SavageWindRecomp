// Which of the game's things a draw is of (Accessibility > Outlines, #1379): the model file its vertices are in. A model
// (a BFRES file: "FRES", its size at +0x1c and its name at +0x10) is loaded whole into the game's heap at a page
// boundary, and its vertex buffers are drawn from there. Read only; the game's code isn't touched. Render thread.
#include <string.h>

#include "../../cpu.h"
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

// The name of the one of the file's models (0x78 bytes each, "FMDL") that has the vertices, or NULL. A model's vertex
// sets (0x60 bytes each) say where in the file's buffer they start; the game's loader has made the file's offsets
// addresses.
static const char *model_of(uint64_t file, uint64_t vertices) {
    const uint64_t end = file + LD32(file + 0x1c);
#define INSIDE(a, n) ((a) >= file && (a) < end && end - (a) >= (n))
    const uint64_t models = LD64(file + 0x28), info = LD64(file + 0x90);
    const unsigned count = LD16(file + 0xbc);
    if (!INSIDE(models, count * 0x78ull) || !INSIDE(info, 0x10)) return NULL;
    const uint64_t buffer = LD64(info + 8);
    uint64_t best = 0, name = 0;
    for (unsigned i = 0; i < count; i++) {
        const uint64_t m = models + i * 0x78ull, sets = LD64(m + 0x28);
        const unsigned nsets = LD16(m + 0x68);
        if (LD32(m) != 0x4c444d46 || !INSIDE(sets, nsets * 0x60ull)) return NULL;
        for (unsigned j = 0; j < nsets; j++) {
            const uint64_t at = buffer + LD32(sets + j * 0x60ull + 0x50);
            if (at <= vertices && at > best) best = at, name = LD64(m + 0x10);
        }
    }
    return best && INSIDE(name, 64) ? (const char *)(uintptr_t)(name + 2) : NULL;  // (its length comes before it)
#undef INSIDE
}

static bool starts(const char *name, const char *with) { return !strncmp(name, with, strlen(with)); }

// Things to pick up, by the start of their model's name (what grows has the scenery's Obj_)
static const char *const items[] = {
    "Item_", "Obj_Mashroom", "Obj_Fruit", "Obj_Acorn_", "Obj_Nut_", "Obj_PlantCarrot", "Obj_Plant_Aloe", "Obj_Plant_Artichoke",
    "Obj_Plant_Radish", "Obj_Plant_Get_Radish", "Obj_Plant_Herb", "Obj_FlowerBellflower",
    "Obj_FlowerChemical", "Obj_FlowerPrincess", "Obj_FlowerVioletCliff", "DgnObj_KeySmall", "Animal_Beetle",
    "Animal_Butterfly", "Animal_Crab", "Animal_Dragonfly", "Animal_Firefly", "Animal_Insect"};
// ... and what isn't one: Link's own things and the flowers of cutscenes
static const char *const not_items[] = {
    "Item_Conductor", "Item_Parastole", "Item_RemoteBomb", "Obj_FlowerPrincess_A_Demo", "Obj_FlowerPrincess_B_Demo"};
// The lotus pads are scenery in the same file as the seeds that grow on them (#1995): told apart draw by draw
#define ACTOR_LOTUS 3

static int kind_of(uint64_t a) {
    const char *n = actor_draw_file(a);
    if (!n) return ACTOR_NONE;
    if (starts(n, "Enemy_")) return ACTOR_ENEMY;
    if (starts(n, "Obj_Plant_Lotus")) return ACTOR_LOTUS;
    for (unsigned i = 0; i < sizeof not_items / sizeof *not_items; i++)
        if (starts(n, not_items[i])) return ACTOR_NONE;
    for (unsigned i = 0; i < sizeof items / sizeof *items; i++)
        if (starts(n, items[i])) return ACTOR_ITEM;
    return ACTOR_NONE;
}

static int kind_now(int kind, uint64_t vertices) {
    if (kind != ACTOR_LOTUS) return kind;
    const uint64_t file = file_of(vertices);
    const char *model = file ? model_of(file, vertices) : NULL;
    return model && starts(model, "Obj_FruitLotusSeeds") ? ACTOR_ITEM : ACTOR_NONE;
}

int actor_draw_kind(uint64_t vertices, uint32_t frame) {
    uint64_t page = vertices / PAGE;
    unsigned h = (unsigned)((page * 0x9e3779b97f4a7c15ull) >> 52);
    if (memo[h].page == page && frame - memo[h].when < 60) return kind_now(memo[h].kind, vertices);  // (the heap's place is used again later)
    memo[h].page = page, memo[h].when = frame - (h & 31);  // (not all of them looked up again in the same frame)
    return kind_now(memo[h].kind = (uint8_t)kind_of(vertices), vertices);
}
