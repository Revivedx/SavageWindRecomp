// Accessibility > Outlines: which model files, and which models of a file, count as things to pick up
// (runtime/nvn/vulkan/actor_draws.c). The files here are made up: the fields it reads, laid out as in memory.
// usage: test_actor_draws
#include <stdio.h>
#include <stdlib.h>

#include "../runtime/cpu.h"
#include "../runtime/kernel.h"
#include "../runtime/rt.h"
static uint64_t heap;
#undef HEAP_BASE
#define HEAP_BASE heap
#define HEAP_BYTES 0x40000ull
uint64_t kernel_heap_size(void) { return HEAP_BYTES; }
#include "../runtime/nvn/vulkan/actor_draws.c"

static int fails, checks;
#define CHECK(x) (checks++, (x) ? 0 : (fails++, printf("FAILED line %d: %s\n", __LINE__, #x)))

#define FILE_BYTES 0x8000u
#define BUFFER 0x4000u
static void put32(uint64_t a, uint32_t v) { memcpy((void *)(uintptr_t)a, &v, 4); }
static void put64(uint64_t a, uint64_t v) { memcpy((void *)(uintptr_t)a, &v, 8); }
static void put_name(uint64_t a, const char *n) {
    const uint16_t len = (uint16_t)strlen(n);
    memcpy((void *)(uintptr_t)a, &len, 2), memcpy((void *)(uintptr_t)(a + 2), n, len + 1u);
}

// A file at f with n models, whose vertices start 0x300 apart
static void make_file(uint64_t f, const char *name, const char *const *models, int n) {
    memset((void *)(uintptr_t)f, 0, FILE_BYTES);
    memcpy((void *)(uintptr_t)f, "FRES    ", 8);
    put32(f + 0x10, 0x3000 + 2), put_name(f + 0x3000, name);
    put32(f + 0x1c, FILE_BYTES);
    put64(f + 0x28, f + 0xd0), put64(f + 0x90, f + 0x2000), put64(f + 0x2008, f + BUFFER);
    put32(f + 0xbc, (uint32_t)n);
    for (int i = 0; i < n; i++) {
        const uint64_t m = f + 0xd0 + 0x78u * (unsigned)i, set = f + 0x1000 + 0x60u * (unsigned)i, s = f + 0x3100 + 0x80u * (unsigned)i;
        memcpy((void *)(uintptr_t)m, "FMDL", 4);
        put_name(s, models[i]);
        put64(m + 0x10, s), put64(m + 0x28, set), put32(m + 0x68, 1);
        put32(set + 0x50, 0x300u * (unsigned)i);
    }
}

int main(void) {
    char *mem = malloc(HEAP_BYTES + PAGE);
    heap = ((uint64_t)(uintptr_t)mem + PAGE - 1) & ~(PAGE - 1);
    memset((void *)(uintptr_t)heap, 0, HEAP_BYTES);
    const uint64_t a = heap, b = heap + FILE_BYTES;
    static const char *const lotus[] = {"Obj_FruitLotusSeeds_A", "Obj_Plant_Lotus_A_01", "Obj_Plant_Lotus_A_02", "Obj_Plant_Lotus_A_03"};
    make_file(a, "Obj_Plant_Lotus_A", lotus, 4);
    // the seeds and the pads share their file, and the page their vertices are in
    for (uint32_t frame = 100; frame < 103; frame++) {
        CHECK(actor_draw_kind(a + BUFFER, frame) == ACTOR_ITEM);
        for (unsigned i = 1; i < 4; i++) CHECK(actor_draw_kind(a + BUFFER + 0x300 * i, frame) == ACTOR_NONE);
    }
    CHECK(actor_draw_kind(a + BUFFER + 0x2ff, 103) == ACTOR_ITEM);
    // a file that isn't laid out like that: no outline, and nothing read outside it
    put64(a + 0x28, heap + HEAP_BYTES);
    CHECK(actor_draw_kind(a + BUFFER, 104) == ACTOR_NONE);

    static const struct { const char *name; int kind; } files[] = {
        {"Obj_Plant_Radish_A", ACTOR_ITEM}, {"Obj_Plant_Get_Radish_A", ACTOR_ITEM}, {"Obj_FlowerPrincess_A", ACTOR_ITEM},
        {"Item_Roast_24", ACTOR_ITEM}, {"Enemy_Bokoblin", ACTOR_ENEMY}, {"Obj_Plant_Weed_A", ACTOR_NONE},
        {"Obj_FlowerPrincess_A_Demo", ACTOR_NONE}, {"Item_Conductor", ACTOR_NONE}, {"Item_Parastole2", ACTOR_NONE},
        {"Item_RemoteBombCube", ACTOR_NONE}};
    static const char *const one[] = {"model"};
    for (unsigned i = 0; i < sizeof files / sizeof *files; i++) {
        make_file(b, files[i].name, one, 1);
        if (actor_draw_kind(b + BUFFER, 1000 + 200 * i) != files[i].kind) fails++, printf("FAILED: %s\n", files[i].name);
        checks++;
    }
    free(mem);
    printf("actor draws: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
