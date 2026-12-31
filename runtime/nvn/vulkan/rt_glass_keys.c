// Window glass among the game's meshes: the keys (see rt_glass.h). No thread, no game files, no renderer here.
//
// The game's draws do not say what a mesh is made of. Its model files do: every shape names its material. A shape
// whose material's name says glass gives one key for each of its levels of detail, and a draw with the same index
// count, the same number of vertices used and the same first bytes of its first vertex buffer is that shape.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt_glass.h"

uint32_t rt_glass_crc(const uint8_t *p, size_t n) {
    uint32_t c = ~0u;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

static int key_cmp(const void *a, const void *b) {
    const GlassKey *x = a, *y = b;
    if (x->count != y->count) return x->count < y->count ? -1 : 1;
    if (x->used != y->used) return x->used < y->used ? -1 : 1;
    return x->vcrc < y->vcrc ? -1 : x->vcrc > y->vcrc;
}

void rt_glass_sort(GlassKeys *t) {
    if (!t->n) return;
    qsort(t->k, t->n, sizeof *t->k, key_cmp);
    uint32_t u = 0;
    for (uint32_t i = 0; i < t->n; i++)
        if (!u || key_cmp(&t->k[u - 1], &t->k[i])) t->k[u++] = t->k[i];
    t->n = u;
}

bool rt_glass_has(const GlassKey *t, uint32_t n, uint32_t count, uint32_t used, uint32_t vcrc) {
    GlassKey k = {count, used, vcrc};
    return t && n && bsearch(&k, t, n, sizeof k, key_cmp);
}

static bool key_add(GlassKeys *t, GlassKey k) {
    if (t->n == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 512;
        GlassKey *nk = realloc(t->k, sizeof *nk * cap);
        if (!nk) return false;
        t->k = nk, t->cap = cap;
    }
    t->k[t->n++] = k;
    return true;
}

// (little-endian fields, zero when they would lie past the end)
static uint16_t r16(const uint8_t *d, size_t n, uint64_t o) { return o + 2 <= n && o + 2 > o ? (uint16_t)(d[o] | d[o + 1] << 8) : 0; }
static uint32_t r32(const uint8_t *d, size_t n, uint64_t o) {
    return o + 4 <= n && o + 4 > o ? (uint32_t)d[o] | (uint32_t)d[o + 1] << 8 | (uint32_t)d[o + 2] << 16 | (uint32_t)d[o + 3] << 24 : 0;
}
static uint64_t r64(const uint8_t *d, size_t n, uint64_t o) { return o + 8 <= n && o + 8 > o ? r32(d, n, o) | (uint64_t)r32(d, n, o + 4) << 32 : 0; }
static bool is4(const uint8_t *d, size_t n, uint64_t o, const char *m) { return o + 4 <= n && o + 4 > o && !memcmp(d + o, m, 4); }

// (a material's name says glass: "Glass" in it, but not "Glasses", a character's spectacles)
static bool glass_name(const uint8_t *d, size_t n, uint64_t o) {
    uint32_t len = r16(d, n, o);
    if (!o || o + 2 + len > n || o + 2 + len < o) return false;
    const char *s = (const char *)d + o + 2;
    for (uint32_t i = 0; i + 5 <= len; i++)
        if (!memcmp(s + i, "Glass", 5) && !(i + 7 <= len && !memcmp(s + i, "Glasses", 7))) return true;
    return false;
}

// The layout read here: the file's models at the offset in 0x28, 0x78 bytes each; a model's vertex sets (0x60 each),
// shapes (0x70 each) and materials (0xB8 each) at the offsets in 0x28, 0x30 and 0x40, its shape count at 0x6A; a shape's
// levels of detail (0x38 each) at the offset in 0x20, their count at 0x67, its material's and vertex set's numbers at
// 0x5E and 0x62; index and vertex data from the start the file's relocation table gives.
bool rt_glass_file_keys(GlassKeys *out, const uint8_t *d, size_t n) {
    if (!is4(d, n, 0, "FRES")) return true;
    uint64_t models = r64(d, n, 0x28);
    uint32_t reloc = r32(d, n, 0x18), base = r32(d, n, (uint64_t)reloc + 0x30);
    for (uint64_t b = models; is4(d, n, b, "FMDL"); b += 0x78) {
        uint64_t vtx = r64(d, n, b + 0x28), shp = r64(d, n, b + 0x30), mat = r64(d, n, b + 0x40);
        uint32_t nshp = r16(d, n, b + 0x6A);
        for (uint32_t k = 0; k < nshp; k++) {
            uint64_t h = shp + (uint64_t)k * 0x70;
            if (!is4(d, n, h, "FSHP")) break;
            uint64_t m = mat + (uint64_t)r16(d, n, h + 0x5E) * 0xB8, v = vtx + (uint64_t)r16(d, n, h + 0x62) * 0x60;
            if (!is4(d, n, m, "FMAT") || !is4(d, n, v, "FVTX") || !glass_name(d, n, r64(d, n, m + 0x10))) continue;
            uint64_t vb = (uint64_t)base + r32(d, n, v + 0x50), meshes = r64(d, n, h + 0x20);
            if (vb + RT_GLASS_HEAD > n) continue;
            uint32_t vcrc = rt_glass_crc(d + vb, RT_GLASS_HEAD), nlod = h + 0x68 <= n ? d[h + 0x67] : 0;
            for (uint32_t l = 0; l < nlod; l++) {
                uint64_t me = meshes + (uint64_t)l * 0x38;
                uint32_t off = r32(d, n, me + 0x20), fmt = r32(d, n, me + 0x28), cnt = r32(d, n, me + 0x2C);
                uint32_t w = fmt == 0 ? 1 : fmt == 2 ? 4 : 2;
                uint64_t o = (uint64_t)base + off;
                if (!cnt || o > n || (uint64_t)cnt * w > n - o) continue;
                uint32_t lo = ~0u, hi = 0;
                for (uint32_t i = 0; i < cnt; i++) {
                    uint32_t x = w == 1 ? d[o + i] : w == 2 ? r16(d, n, o + (uint64_t)i * 2) : r32(d, n, o + (uint64_t)i * 4);
                    if (x < lo) lo = x;
                    if (x > hi) hi = x;
                }
                if (!key_add(out, (GlassKey){cnt, hi - lo + 1, vcrc})) return false;
            }
        }
    }
    return true;
}

uint64_t rt_glass_mark(uint64_t mark, const char *path, uint64_t size) {  // (FNV-1a over the name and the size)
    for (const char *c = path; *c; c++) mark = (mark ^ (uint8_t)*c) * 0x100000001b3ull;
    for (int i = 0; i < 8; i++) mark = (mark ^ (uint8_t)(size >> (i * 8))) * 0x100000001b3ull;
    return mark;
}

// The file: "SWGK", a version, the key count, the mark, the keys (12 bytes each, as GlassKey).
#define CACHE_MAGIC 0x4b475753u
#define CACHE_VERSION 1u
#define CACHE_MAX 65536u

bool rt_glass_cache_save(const char *path, uint64_t mark, const GlassKey *k, uint32_t n) {
    FILE *f = n <= CACHE_MAX ? fopen(path, "wb") : NULL;
    if (!f) return false;
    uint32_t head[3] = {CACHE_MAGIC, CACHE_VERSION, n};
    bool ok = fwrite(head, 4, 3, f) == 3 && fwrite(&mark, 8, 1, f) == 1 && fwrite(k, sizeof *k, n, f) == n;
    ok = !fclose(f) && ok;
    if (!ok) remove(path);
    return ok;
}

int rt_glass_cache_load(const char *path, uint64_t mark, GlassKeys *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint32_t head[3] = {0, 0, 0};
    uint64_t m = 0;
    int got = 0;
    if (fread(head, 4, 3, f) == 3 && fread(&m, 8, 1, f) == 1 && head[0] == CACHE_MAGIC && head[1] == CACHE_VERSION && head[2] <= CACHE_MAX) {
        GlassKey *k = m == mark ? malloc(sizeof *k * (head[2] + 1)) : NULL;
        if (m != mark) got = 2;
        else if (k && fread(k, sizeof *k, head[2], f) == head[2] && fgetc(f) == EOF) {
            free(out->k);
            *out = (GlassKeys){k, head[2], head[2] + 1};
            k = NULL, got = 1;
            rt_glass_sort(out);  // (a file someone edited must still be a table the search can use)
        }
        free(k);
    }
    fclose(f);
    return got;
}
