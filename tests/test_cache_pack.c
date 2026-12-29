// The shader caches' pack (runtime/nvn/vulkan/cache_pack.c): kept over a reopen, one writer, damage, threads.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../runtime/nvn/vulkan/cache_pack.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static const char *dir;
static char bin[600], idx[600];

static size_t len_of(uint64_t id) { return 1 + (size_t)(id * 7919 % 20000); }
static void fill(uint8_t *d, uint64_t id, size_t n, int salt) { for (size_t i = 0; i < n; i++) d[i] = (uint8_t)(id * 31 + i * 7 + (size_t)salt); }
static bool put(CachePack *p, uint64_t id, int salt) {
    size_t n = len_of(id);
    uint8_t *d = malloc(n);
    fill(d, id, n, salt);
    bool ok = cache_pack_put(p, id, d, n);
    free(d);
    return ok;
}
static bool good(CachePack *p, uint64_t id, int salt) {
    size_t n = 0, want = len_of(id);
    uint8_t *g = cache_pack_get(p, id, &n), *d = malloc(want);
    fill(d, id, want, salt);
    bool ok = g && n == want && !memcmp(g, d, n);
    free(g);
    free(d);
    return ok;
}
static CachePack *shared;
static void *hammer(void *arg) {
    uint64_t base = 100000 + (uint64_t)(uintptr_t)arg * 10000;
    for (uint64_t i = 0; i < 1500; i++) {
        if (!put(shared, base + i, 3)) return (void *)1;
        if (!good(shared, base + i / 2, 3)) return (void *)1;
    }
    return NULL;
}
static void poke(const char *path, long at, const char *bytes, size_t n) {
    FILE *f = fopen(path, "r+b");
    fseek(f, at, at < 0 ? SEEK_END : SEEK_SET);
    fwrite(bytes, 1, n, f);
    fclose(f);
}

int main(int argc, char **argv) {
    dir = argc > 1 ? argv[1] : "build/test_cache_pack.d";
#ifdef _WIN32
    mkdir(dir);
#else
    mkdir(dir, 0755);
#endif
    snprintf(bin, sizeof bin, "%s/pack.bin", dir);
    snprintf(idx, sizeof idx, "%s/pack.idx", dir);
    remove(bin), remove(idx);

    CachePack *p = cache_pack_open(dir);
    CHECK(p && !cache_pack_has(p, 5));
    size_t n;
    CHECK(!cache_pack_get(p, 5, &n) && !cache_pack_put(p, 5, "", 0));
    for (uint64_t i = 0; i < 9000; i++) CHECK(put(p, i, 0));  // (id 0 too; past the table's first size)
    CHECK(put(p, 7, 1));                                      // again: the last one counts
    CHECK(good(p, 0, 0) && good(p, 8999, 0) && good(p, 7, 1) && !cache_pack_has(p, 9000));

    CachePack *q = cache_pack_open(dir);  // a second one reads and does not add
    CHECK(q && good(q, 42, 0) && !put(q, 9000, 0));
    cache_pack_close(q);
    CHECK(put(p, 9000, 0));
    cache_pack_close(p);

    p = cache_pack_open(dir);  // reopened
    for (uint64_t i = 0; i <= 9000; i++) CHECK(good(p, i, i == 7));
    struct stat st;  // read ahead: the whole of pack.bin, past several of its 4 MB pieces
    CHECK(stat(bin, &st) == 0 && st.st_size > (8 << 20) && cache_pack_read_ahead(dir) == (uint64_t)st.st_size);
    CHECK(cache_pack_read_ahead("no such folder") == 0 && good(p, 4321, 0) && put(p, 9002, 0));  // (still the writer)
    // some held in memory: each is given out once, then read as ever; one stored again since is the new one
    uint64_t ids[700], need = 0, sum = 0;
    for (uint64_t i = 0; i < 700; i++) ids[i] = (i * 13 + i / 100 * 900) % 9500;  // (runs, long gaps, some not there)
    ids[1] = ids[0];
    for (int i = 0; i < 700; i++) {
        bool again = false;
        for (int j = 0; j < i; j++) again |= ids[j] == ids[i];
        if (!again && cache_pack_has(p, ids[i])) sum += len_of(ids[i]);
    }
    CHECK(cache_pack_hold(p, ids, 700, sum - 1, &need) == 0 && need == sum);  // (no room for them)
    CHECK(cache_pack_hold(p, ids, 700, sum, &need) == sum && need == sum);
    CHECK(put(p, ids[5], 4) && good(p, ids[5], 4) && put(p, ids[5], ids[5] == 7));
    FILE *lost = fopen(bin, "r+b");  // (from memory: the file's bytes are others now)
    uint8_t keep[4096], other[4096];
    memset(other, 0x5A, sizeof other);
    fseek(lost, 0, SEEK_SET);
    CHECK(fread(keep, 1, sizeof keep, lost) == sizeof keep);
    fseek(lost, 0, SEEK_SET);
    fwrite(other, 1, sizeof other, lost);
    fflush(lost);
    uint64_t n0, n1, ns0, ns1;
    cache_pack_reads(&n0, &ns0);
    CHECK(ids[0] == 0 && good(p, 0, 0));
    cache_pack_reads(&n1, &ns1);
    CHECK(n1 == n0 && ns1 == ns0);  // (nothing read)
    fseek(lost, 0, SEEK_SET);
    fwrite(keep, 1, sizeof keep, lost);
    fclose(lost);
    for (int r = 0; r < 2; r++)
        for (int i = 0; i < 700; i++) CHECK(cache_pack_has(p, ids[i]) ? good(p, ids[i], ids[i] == 7) : ids[i] == 9001 || ids[i] > 9002);
    cache_pack_reads(&n0, &ns0);
    CHECK(good(p, 0, 0));
    cache_pack_reads(&n1, &ns1);
    CHECK(n1 == n0 + 1 && ns1 >= ns0);
    CHECK(cache_pack_hold(p, ids, 700, 1u << 30, &need) == sum);  // (twice, and closed with some left)
    CHECK(cache_pack_hold(p, ids, 0, 1u << 30, &need) == 0 && need == 0);
    CHECK(cache_pack_hold(p, ids, 700, 1u << 30, &need) == sum);
    CHECK(put(p, 9001, 0));
    cache_pack_close(p);

    poke(bin, -3, "\xAA\xBB\xCC", 3);     // the last entry's bytes damaged
    poke(idx, 32 * 20, "\x01\x02\x03", 3);  // an index entry damaged (id 20)
    FILE *f = fopen(idx, "ab");
    fwrite("half an entry", 1, 13, f);
    fclose(f);
    p = cache_pack_open(dir);
    CHECK(cache_pack_has(p, 9001) && !cache_pack_get(p, 9001, &n) && !cache_pack_has(p, 9001));
    CHECK(!cache_pack_has(p, 20) && good(p, 19, 0) && good(p, 21, 0));
    CHECK(put(p, 9001, 2) && put(p, 20, 2) && good(p, 9001, 2));
    cache_pack_close(p);
    p = cache_pack_open(dir);
    CHECK(good(p, 9001, 2) && good(p, 20, 2) && good(p, 9000, 0));
    cache_pack_close(p);

    CHECK(truncate(bin, 1000000) == 0);  // the data cut short, the index whole
    p = cache_pack_open(dir);
    CHECK(good(p, 0, 0) && !cache_pack_has(p, 9000) && put(p, 9000, 5));
    cache_pack_close(p);
    p = cache_pack_open(dir);
    CHECK(good(p, 9000, 5) && good(p, 1, 0));
    // (the entries that pointed past the cut point into the new bytes now: told by their crc)
    for (uint64_t i = 0; i < 9000; i++) { uint8_t *d = cache_pack_get(p, i, &n); CHECK(!d || n == len_of(i)); free(d); }

    shared = p;
    pthread_t t[8];
    for (uintptr_t i = 0; i < 8; i++) pthread_create(&t[i], NULL, hammer, (void *)i);
    for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); CHECK(!r); }
    cache_pack_close(p);
    p = cache_pack_open(dir);
    for (uint64_t i = 0; i < 8; i++) CHECK(good(p, 100000 + i * 10000 + 1499, 3));
    cache_pack_close(p);
    remove(bin), remove(idx), rmdir(dir);
    printf("test_cache_pack: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
