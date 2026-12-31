// cache/voices.bin (voice_cache.h): a header, then for each file {number, size, data}
#include "voice_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "../gamefs.h"

#define MOST (64u << 20)  // (some 2 MB in all; a damaged length asks for no more than this)
#define MAGIC "SWVOICE1"
typedef struct { char magic[8]; uint64_t key; uint32_t n, size, crc, zero; } Head;
typedef struct { uint32_t file, size; } Entry;

static void made_free(VoiceMade *m, int n) {
    for (int i = 0; i < n; i++) free(m[i].data);
    free(m);
}

bool voice_cache_load(const char *path, uint64_t key, VoiceMade **made, int *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    Head h;
    uint8_t *b = NULL;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, MAGIC, 8) && h.key == key && h.size <= MOST &&
              h.n <= h.size / sizeof(Entry) && (b = malloc(h.size + 1)) && fread(b, 1, h.size, f) == h.size &&
              crc32(0, b, h.size) == h.crc;
    fclose(f);
    VoiceMade *m = ok ? calloc((size_t)h.n + 1, sizeof *m) : NULL;
    ok = m != NULL;
    uint32_t at = 0, i = 0;
    for (; ok && i < h.n; i++) {
        Entry e;
        if (h.size - at < sizeof e) { ok = false; break; }
        memcpy(&e, b + at, sizeof e);
        at += sizeof e;
        if (e.size > h.size - at || !(m[i].data = malloc((size_t)e.size + 1))) { ok = false; break; }
        memcpy(m[i].data, b + at, e.size);
        m[i].file = (int)e.file, m[i].size = e.size;
        at += e.size;
    }
    free(b);
    if (!ok) {
        if (m) made_free(m, (int)i);
        return false;
    }
    *made = m, *n = (int)h.n;
    return true;
}

bool voice_cache_store(const char *path, uint64_t key, const VoiceMade *made, int n) {
    uint64_t size = 0;
    for (int i = 0; i < n; i++) size += sizeof(Entry) + made[i].size;
    if (size > MOST) return false;
    uint8_t *b = malloc(size + 1), *w = b;
    if (!b) return false;
    for (int i = 0; i < n; i++) {
        Entry e = {(uint32_t)made[i].file, (uint32_t)made[i].size};
        memcpy(w, &e, sizeof e), w += sizeof e;
        memcpy(w, made[i].data, made[i].size), w += made[i].size;
    }
    Head h = {.key = key, .n = (uint32_t)n, .size = (uint32_t)size, .crc = (uint32_t)crc32(0, b, (uInt)size)};
    memcpy(h.magic, MAGIC, 8);
    char part[1300];
    gf_part(part, sizeof part, path, 1);
    FILE *f = fopen(part, "wb");
    bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(b, 1, size, f) == size;
    if (f) ok &= !fclose(f);
    free(b);
    if (!ok) { remove(part); return false; }
    return gf_put(part, path, NULL);
}
