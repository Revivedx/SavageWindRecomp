// runtime/services/voice_cache.c: what was stored comes back whole, and only for its key; a damaged file gives nothing
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "services/voice_cache.h"

#define FILE_AT "voice_cache_test.bin"

static uint8_t *all(size_t *n) {
    FILE *f = fopen(FILE_AT, "rb");
    assert(f);
    uint8_t *b = malloc(1 << 16);
    *n = fread(b, 1, 1 << 16, f);
    fclose(f);
    return b;
}
static void put(const uint8_t *b, size_t n) {
    FILE *f = fopen(FILE_AT, "wb");
    assert(f && fwrite(b, 1, n, f) == n);
    fclose(f);
}

int main(void) {
    uint8_t a[300], b[1] = {7};
    for (int i = 0; i < 300; i++) a[i] = (uint8_t)(i * 7);
    const VoiceMade in[3] = {{5, a, sizeof a}, {41061, b, 1}, {9, a, 0}};
    VoiceMade *out = NULL;
    int n = 0;
    remove(FILE_AT);
    assert(!voice_cache_load(FILE_AT, 1, &out, &n));
    assert(voice_cache_store(FILE_AT, 0x1234567890ull, in, 3));
    assert(voice_cache_store(FILE_AT, 0x1234567891ull, in, 3));  // (over the one there)
    assert(!voice_cache_load(FILE_AT, 0x1234567890ull, &out, &n) && !out);
    assert(voice_cache_load(FILE_AT, 0x1234567891ull, &out, &n) && n == 3);
    for (int i = 0; i < 3; i++) {
        assert(out[i].file == in[i].file && out[i].size == in[i].size && !memcmp(out[i].data, in[i].data, in[i].size));
        free(out[i].data);
    }
    free(out), out = NULL;

    size_t len;
    uint8_t *good = all(&len);
    for (size_t k = 0; k < len; k++) {  // cut short anywhere
        put(good, k);
        assert(!voice_cache_load(FILE_AT, 0x1234567891ull, &out, &n) && !out);
    }
    for (size_t k = 0; k < len; k++) {  // one byte wrong anywhere (but the header's last four, which say nothing)
        if (k >= 28 && k < 32) continue;
        good[k] ^= 0x41;
        put(good, len);
        assert(!voice_cache_load(FILE_AT, 0x1234567891ull, &out, &n) && !out);
        good[k] ^= 0x41;
    }
    free(good);
    assert(voice_cache_store(FILE_AT, 3, in, 0) && voice_cache_load(FILE_AT, 3, &out, &n) && n == 0);
    free(out);
    remove(FILE_AT);
    puts("voice cache: ok");
    return 0;
}
