// runtime/nvn/vulkan/rt_glass_keys.c: the keys of window glass. A model file made here (no game data): the shapes
// whose material says glass give keys, spectacles and other materials don't; cut or damaged files are read without
// going past their end; the kept list is refused for other model files and for a file that is not ours.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn/vulkan/rt_glass.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void w16(uint8_t *d, size_t o, uint16_t v) { memcpy(d + o, &v, 2); }
static void w32(uint8_t *d, size_t o, uint32_t v) { memcpy(d + o, &v, 4); }
static void w64(uint8_t *d, size_t o, uint64_t v) { memcpy(d + o, &v, 8); }

enum { N = 0x1000, MODEL = 0x100, VTX = 0x200, SHP = 0x300, MAT = 0x500, LOD = 0x800, NAMES = 0xA00, RELOC = 0xC00, DATA = 0xD00 };
// One model with three shapes, each with its own material (named a, b, c), all on one vertex set. Shape 0 has two
// levels of detail (6 indices of 16 bits using vertices 2..5, 3 indices using 0..2), the others one (3 indices of 8 bits).
static uint8_t *make(const char *a, const char *b, const char *c) {
    uint8_t *d = calloc(1, N);
    const char *names[3] = {a, b, c};
    memcpy(d, "FRES", 4);
    w32(d, 0x18, RELOC), w64(d, 0x28, MODEL), w32(d, RELOC + 0x30, DATA);
    memcpy(d + MODEL, "FMDL", 4);
    w64(d, MODEL + 0x28, VTX), w64(d, MODEL + 0x30, SHP), w64(d, MODEL + 0x40, MAT), w16(d, MODEL + 0x6A, 3);
    memcpy(d + VTX, "FVTX", 4);
    w32(d, VTX + 0x50, 0x80);  // (the vertex buffer: at DATA + 0x80, 64 bytes 0..63)
    for (int i = 0; i < 64; i++) d[DATA + 0x80 + i] = (uint8_t)i;
    size_t name = NAMES;
    for (int k = 0; k < 3; k++) {
        size_t h = SHP + (size_t)k * 0x70, m = MAT + (size_t)k * 0xB8, lod = LOD + (size_t)k * 0x80;
        memcpy(d + h, "FSHP", 4), memcpy(d + m, "FMAT", 4);
        w64(d, h + 0x20, lod), w16(d, h + 0x5E, (uint16_t)k), w16(d, h + 0x62, 0), d[h + 0x67] = k ? 1 : 2;
        w64(d, m + 0x10, name);
        w16(d, name, (uint16_t)strlen(names[k])), memcpy(d + name + 2, names[k], strlen(names[k]));
        name += 0x40;
    }
    uint16_t i0[6] = {2, 3, 4, 4, 3, 5}, i1[3] = {0, 1, 2};
    memcpy(d + DATA, i0, sizeof i0), memcpy(d + DATA + 0x20, i1, sizeof i1);
    w32(d, LOD + 0x20, 0), w32(d, LOD + 0x28, 1), w32(d, LOD + 0x2C, 6);
    w32(d, LOD + 0x38 + 0x20, 0x20), w32(d, LOD + 0x38 + 0x28, 1), w32(d, LOD + 0x38 + 0x2C, 3);
    for (int k = 1; k < 3; k++) {
        d[DATA + 0x40 + k * 8] = 7, d[DATA + 0x41 + k * 8] = 8, d[DATA + 0x42 + k * 8] = (uint8_t)(9 + k);  // (uses 4 and 5 vertices)
        w32(d, LOD + (size_t)k * 0x80 + 0x20, 0x40 + (uint32_t)k * 8), w32(d, LOD + (size_t)k * 0x80 + 0x28, 0), w32(d, LOD + (size_t)k * 0x80 + 0x2C, 3);
    }
    return d;
}

int main(void) {
    uint8_t head[64];
    for (int i = 0; i < 64; i++) head[i] = (uint8_t)i;
    uint32_t crc = rt_glass_crc(head, 64);
    CHECK(rt_glass_crc((const uint8_t *)"123456789", 9) == 0xCBF43926u);

    // glass, spectacles, something else: only the first shape's two levels of detail
    uint8_t *d = make("Mt_Window_Glass", "Mt_Glasses", "Mt_Wood");
    GlassKeys t = {0};
    CHECK(rt_glass_file_keys(&t, d, N) && t.n == 2);
    rt_glass_sort(&t);
    CHECK(rt_glass_has(t.k, t.n, 6, 4, crc) && rt_glass_has(t.k, t.n, 3, 3, crc));
    CHECK(!rt_glass_has(t.k, t.n, 3, 4, crc) && !rt_glass_has(t.k, t.n, 6, 4, crc + 1) && !rt_glass_has(NULL, 0, 6, 4, crc));
    free(d);

    // the name anywhere in it; twice the same shape is one key after the sort
    d = make("Mt_Wood", "GlassDoor", "Mt_GlassesGlass");
    GlassKeys u = {0};
    CHECK(rt_glass_file_keys(&u, d, N) && u.n == 2);
    CHECK(rt_glass_file_keys(&u, d, N) && u.n == 4);
    rt_glass_sort(&u);
    CHECK(u.n == 2 && rt_glass_has(u.k, u.n, 3, 4, crc) && rt_glass_has(u.k, u.n, 3, 5, crc));
    free(u.k);

    // every cut of the file, and every byte of its tables damaged: no read past the end (run under a checker to see
    // it), never more keys than its levels of detail
    for (size_t n = 0; n <= N; n += 7) {
        uint8_t *c = malloc(n ? n : 1);
        memcpy(c, d, n);
        GlassKeys v = {0};
        CHECK(rt_glass_file_keys(&v, c, n) && v.n <= 4);
        free(v.k), free(c);
    }
    for (size_t o = 0; o < DATA; o++) {
        uint8_t keep = d[o];
        GlassKeys v = {0};
        d[o] = 0xFF;
        CHECK(rt_glass_file_keys(&v, d, N));
        d[o] = keep;
        free(v.k);
    }
    free(d);
    GlassKeys none = {0};
    CHECK(rt_glass_file_keys(&none, (const uint8_t *)"Yaz0", 4) && !none.n);

    // the number of the model files: their names, sizes and order all count
    uint64_t m1 = rt_glass_mark(rt_glass_mark(RT_GLASS_MARK0, "Model/A.sbfres", 10), "Model/B.sbfres", 20);
    CHECK(m1 != rt_glass_mark(rt_glass_mark(RT_GLASS_MARK0, "Model/A.sbfres", 10), "Model/B.sbfres", 21));
    CHECK(m1 != rt_glass_mark(rt_glass_mark(RT_GLASS_MARK0, "Model/A.sbfres", 10), "Model/C.sbfres", 20));
    CHECK(m1 != rt_glass_mark(RT_GLASS_MARK0, "Model/A.sbfres", 10));

    // the kept list: back as saved; not for other model files; not from a cut file or one that is not ours
    const char *path = "test_rt_glass.tmp";
    GlassKeys r = {0};
    CHECK(rt_glass_cache_load(path, m1, &r) == 0);
    CHECK(rt_glass_cache_save(path, m1, t.k, t.n));
    CHECK(rt_glass_cache_load(path, m1, &r) == 1 && r.n == 2 && rt_glass_has(r.k, r.n, 6, 4, crc) && rt_glass_has(r.k, r.n, 3, 3, crc));
    CHECK(rt_glass_cache_load(path, m1 + 1, &r) == 2 && r.n == 2);
    FILE *f = fopen(path, "rb");
    uint8_t whole[64];
    size_t got = f ? fread(whole, 1, sizeof whole, f) : 0;
    if (f) fclose(f);
    CHECK(got == 12 + 8 + 2 * sizeof(GlassKey));
    for (size_t cut = 0; cut < got + 2; cut++) {
        if (cut == got) continue;
        f = fopen(path, "wb");
        if (f) fwrite(whole, 1, cut < got ? cut : got, f);
        if (f && cut > got) fputc(0, f);  // (a byte too many)
        if (f) fclose(f);
        GlassKeys v = {0};
        CHECK(rt_glass_cache_load(path, m1, &v) == 0 && !v.n);
        free(v.k);
    }
    whole[0] ^= 1;
    f = fopen(path, "wb");
    if (f) fwrite(whole, 1, got, f), fclose(f);
    CHECK(rt_glass_cache_load(path, m1, &r) == 0);
    CHECK(rt_glass_cache_save(path, m1, NULL, 0) && rt_glass_cache_load(path, m1, &r) == 1 && r.n == 0);
    remove(path);
    free(r.k), free(t.k);
    printf(fails ? "test_rt_glass: %d FAILED\n" : "test_rt_glass: ok\n", fails);
    return fails != 0;
}
