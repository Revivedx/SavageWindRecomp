// Runtime actor parameter patches (runtime/services/actor_patch.c), on files made up here: a map unit gets its two
// entries and keeps the rest, a parameter that shares its value with others changes alone, and damaged files are left.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "control_mem.h"
#include "game_sites.h"
#include "services/actor_patch.h"
#include "services/archive.h"

static int failed;
#define CHECK(c) ((c) ? (void)0 : (failed++, (void)printf("%s:%d: %s\n", __FILE__, __LINE__, #c)))

// what the tick reads of the game, given by the test
static uint8_t g_flag[0x18], g_copy[0x18];
static bool g_have_flag = true, g_have_copy = true;
static int g_lists = 6;
static char g_names[2][8][64];
uint32_t ach_crc32(const char *s) { return (uint32_t)crc32(0, (const Bytef *)s, (uInt)strlen(s)); }
bool ach_live_flag(uint32_t hash, uint64_t *obj, bool *s32) {
    (void)hash;
    *obj = (uint64_t)(uintptr_t)g_flag, *s32 = false;
    return g_have_flag;
}
bool ach_live_copy(uint64_t obj, uint64_t *copy) {
    CHECK(obj == (uint64_t)(uintptr_t)g_flag);
    *copy = (uint64_t)(uintptr_t)g_copy;
    return g_have_copy;
}
int ach_live_texts(int which, char out[8][64]) {
    memcpy(out, g_names[which], sizeof g_names[which]);
    return g_lists;
}

GameSites g_site;
bool control_mem_peek(uint64_t a, void *buf, size_t n) { return a && memcpy(buf, (const void *)(uintptr_t)a, n); }

static uint32_t rd(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint8_t f[4096];
static size_t fn;
static uint32_t w32(uint32_t v) { memcpy(f + fn, &v, 4), fn += 4; return (uint32_t)fn - 4; }

static uint32_t names(const char *const *s, uint32_t n) {
    uint32_t at = w32(0xc2u | n << 8), o = 8 + n * 4;
    for (uint32_t i = 0; i < n; i++) w32(o), o += (uint32_t)strlen(s[i]) + 1;
    w32(o);
    for (uint32_t i = 0; i < n; i++) strcpy((char *)f + fn, s[i]), fn += strlen(s[i]) + 1;
    fn = (fn + 3) & ~(size_t)3;
    return at;
}
// Two objects {HashId, UnitConfigName, Zz: a list both share}, ids lo and hi
static void map_make(uint32_t lo, uint32_t hi) {
    static const char *const keys[] = {"HashId", "Objs", "Rails", "UnitConfigName", "Zz"}, *const strs[] = {"A", "Mid", "Z"};
    memset(f, 0, sizeof f), fn = 16;
    uint32_t k = names(keys, 5), s = names(strs, 3), shared = w32(0xc0 | 2 << 8);
    w32(0xd1a0), w32(1), w32(77);
    uint32_t o[2];
    for (uint32_t i = 0; i < 2; i++) {
        o[i] = w32(0xc1 | 3 << 8);
        w32(0xd3000000u | 0), w32(i ? hi : lo), w32(0xa0000000u | 3), w32(i ? 2 : 0), w32(0xc0000000u | 4), w32(shared);
    }
    uint32_t objs = w32(0xc0 | 2 << 8);
    w32(0xc1c1), w32(o[0]), w32(o[1]);
    uint32_t rails = w32(0xc0), root = w32(0xc1 | 2 << 8);
    w32(0xc0000000u | 1), w32(objs), w32(0xc0000000u | 2), w32(rails);
    const uint32_t head[4] = {0x00024259, k, s, root};
    memcpy(f, head, 16);
}
static const char *name(const uint8_t *d, int table, uint32_t i) {
    uint32_t t = rd(d + 4 + table * 4);
    return (const char *)d + t + rd(d + t + 4 + i * 4);
}
static uint32_t field(const uint8_t *d, uint32_t node, const char *key) {
    for (uint32_t i = 0; i < rd(d + node) >> 8; i++)
        if (!strcmp(name(d, 0, rd(d + node + 4 + i * 8) & 0xffffff), key)) return rd(d + node + 8 + i * 8);
    return ~0u;
}
static uint32_t item(const uint8_t *d, uint32_t arr, uint32_t i) {
    return rd(d + arr + 4 + (((rd(d + arr) >> 8) + 3) & ~3u) + i * 4);
}

static void test_map(void) {
    map_make(5, 0xfffffff0u);
    size_t n = 0;
    uint8_t *m = map_unit_patch(f, fn, "Middle", &n);
    CHECK(m && n > fn && n - fn < ACTOR_PATCH_MAP_GROW);
    if (!m) return;
    uint32_t objs = field(m, rd(m + 12), "Objs");
    CHECK(rd(m + objs) == (0xc0 | 4 << 8));
    uint32_t last = 0;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t id = field(m, item(m, objs, i), "HashId");
        CHECK(id > last);
        last = id;
    }
    uint32_t a = item(m, objs, 0), b = item(m, objs, 3), tag = item(m, objs, 1), own = item(m, objs, 2);
    CHECK(!strcmp(name(m, 1, field(m, a, "UnitConfigName")), "A") && !strcmp(name(m, 1, field(m, b, "UnitConfigName")), "Z"));
    CHECK(field(m, a, "Zz") == field(m, b, "Zz"));
    CHECK(!strcmp(name(m, 1, item(m, field(m, a, "Zz"), 0)), "Mid") && item(m, field(m, a, "Zz"), 1) == 77);
    CHECK(!strcmp(name(m, 1, field(m, own, "UnitConfigName")), "Middle"));
    CHECK(field(m, item(m, field(m, tag, "LinksToObj"), 0), "DestUnitHashId") == field(m, own, "HashId"));
    CHECK(rd(m + field(m, rd(m + 12), "Rails")) == 0xc0);
    size_t n2;
    CHECK(!map_unit_patch(m, n, "Middle", &n2));  // (it has them)
    free(m);
    for (size_t cut = 0; cut < fn; cut++) {  // (cut short, and each byte damaged)
        free(map_unit_patch(f, cut, "Middle", &n2));
        uint8_t was = f[cut];
        f[cut] ^= 0xff, free(map_unit_patch(f, fn, "Middle", &n2)), f[cut] = was;
    }
}

// A pack with one parameter file: two objects, {P 4, Q 5} and {R 15, S: P's value}
static void pack_make(bool five) {
    memset(f, 0, sizeof f);
    const size_t at = 0x80, root = at + 0x30, objs = root + 12, par = objs + 16, data = par + 32;
    const uint32_t obj[2] = {0xa35b001cu, 0x70d63d87u}, key[4] = {0x3c786c90u, 1, 0x29130600u, 2};
    const uint32_t val[4] = {0, 1, 2, 0}, ints[3] = {4, five ? 5 : 6, 15};
    memcpy(f + at, "AAMP\2\0\0\0", 8);
    fn = root + 8, w32((uint32_t)(objs - root) / 4 | 2 << 16);
    fn = objs;
    for (int i = 0; i < 2; i++) { size_t o = fn; w32(obj[i]), w32((uint32_t)(par + (size_t)i * 16 - o) / 4 | 2 << 16); }
    for (int i = 0; i < 4; i++) { size_t p = fn; w32(key[i]), w32(2u << 24 | (uint32_t)(data + val[i] * 4 - p) / 4); }
    for (int i = 0; i < 3; i++) w32(ints[i]);
    size_t end = fn;
    memcpy(f, "SARC\x14\0\xff\xfe", 8);
    fn = 8, w32((uint32_t)end), w32(0x80), w32(0x100);
    memcpy(f + fn, "SFAT\x0c\0\1\0e\0\0\0", 12), fn += 12;
    w32(1), w32(0x01000000), w32(0), w32((uint32_t)(end - at));
    memcpy(f + fn, "SFNT\x08\0\0\0a.bgparamlist", 21);
    fn = end;
}
static uint32_t param(int i) {
    size_t p = 0x80 + 0x30 + 12 + 16 + (size_t)i * 8;
    return rd(f + p + (rd(f + p + 4) & 0xffffff) * 4);
}

static void test_params(void) {
    pack_make(true);
    CHECK(param(0) == 4 && param(1) == 5 && param(2) == 15 && param(3) == 4);
    CHECK(actor_params_patch(f, fn));
    CHECK(param(0) == 5 && param(1) == 5 && param(2) == 65 && param(3) == 4);
    CHECK(actor_params_patch(f, fn) && param(0) == 5 && param(2) == 65);
    pack_make(false);  // (no other int with the value: nothing changes)
    CHECK(!actor_params_patch(f, fn) && param(0) == 4 && param(2) == 15);
}

// The table of all actors: two with the parameter (a name made up to have its crc32), one without
static void test_map_pack(void) {
    static const char path[] = "Map/MainField/E-5/E-5_Static.smubin";
    static uint8_t p[4096];
    size_t zn = 0, n = 0, un = 0, mn = 0;
    static const uint8_t head[8];
    map_make(5, 0xfffffff0u);
    uint8_t *z = yaz0_pack_smallest(f, fn, head, &zn);
    const uint32_t base = 0x100, h[] = {0x43524153, 0xfeff0014, (uint32_t)(base + 8 + zn), base, 0x100, 0x54414653, 0x2000c, 0x65,
                                        1, 0x01000000, 0, 6, 2, 0x01000001, 8, (uint32_t)(8 + zn), 0x544e4653, 8};
    memcpy(p, h, sizeof h), memcpy(p + sizeof h, "abc", 4), memcpy(p + sizeof h + 4, path, sizeof path);
    memcpy(p + base, "other", 6), memcpy(p + base + 8, z, zn);
    uint8_t *o = map_pack_patch(p, base + 8 + zn, "Middle", &n), *m = map_unit_patch(f, fn, "Middle", &mn);
    const char *name_;
    const uint8_t *d;
    size_t dn;
    CHECK(o && sarc_count(o, n) == 2 && rd(o + 8) == n);
    if (!o) return;
    CHECK(sarc_node(o, n, 0, &name_, &d, &dn) && dn == 6 && !memcmp(d, "other", 6));
    CHECK(sarc_node(o, n, 1, &name_, &d, &dn) && !strcmp(name_, path));
    uint8_t *u = yaz0_unpack(d, dn, &un);
    CHECK(u && un == mn && !memcmp(u, m, mn));
    CHECK(!map_pack_patch(o, n, "Middle", &mn));  // (it has them)
    free(o), free(m), free(u), free(z);
}

static void test_info(void) {
    static const char *const keys[] = {"Actors", "count65_FwtO", "name"}, *const strs[] = {"A", "Middle", "Middle2"};
    memset(f, 0, sizeof f), fn = 16;
    uint32_t k = names(keys, 3), s = names(strs, 3), o[3];
    for (uint32_t i = 0; i < 3; i++) {
        o[i] = w32(0xc1 | (i ? 2u : 1u) << 8);
        if (i) w32(0xd1000000u | 1), w32(4);
        w32(0xa0000000u | 2), w32(i ? 3 - i : 0);
    }
    uint32_t list = w32(0xc0 | 3 << 8);
    w32(0xc1c1c1), w32(o[0]), w32(o[1]), w32(o[2]);
    uint32_t root = w32(0xc1 | 1 << 8);
    w32(0xc0000000u | 0), w32(list);
    const uint32_t head[4] = {0x00024259, k, s, root};
    memcpy(f, head, 16);
    CHECK(!actor_info_patch(f, fn));  // (no actor yet)
    actor_patch_name("Actor/Pack/Middle.x");
    static uint8_t was[sizeof f];
    memcpy(was, f, sizeof f);
    CHECK(actor_info_patch(f, fn) && field(f, o[2], keys[1]) == 5 && field(f, o[1], keys[1]) == 4);
    int differ = 0;
    for (size_t i = 0; i < fn; i++) differ += f[i] != was[i];
    CHECK(differ == 1);
    memcpy(f, was, sizeof f);
    for (size_t cut = 0; cut < fn; cut++) {  // (cut short, and each byte damaged)
        uint8_t *c = malloc(cut + 1);  // (its own size, for a checker of reads past the end)
        memcpy(c, was, cut), actor_info_patch(c, cut), free(c);
        f[cut] ^= 0xff, actor_info_patch(f, fn), memcpy(f, was, sizeof f);
    }
    actor_patch_name("Actor/Pack/Nobody.x");
    CHECK(!actor_info_patch(f, fn) && !memcmp(f, was, fn));
    actor_patch_name("");
}

static void test_pack(void) {
    static uint8_t d[9000];
    static const uint8_t head[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint32_t r = 1;
    for (int kind = 0; kind < 4; kind++)
        for (size_t n = 0; n <= sizeof d; n = n < 40 ? n + 1 : n * 2 + 977 > sizeof d && n < sizeof d ? sizeof d : n * 2 + 977) {
            for (size_t i = 0; i < n; i++) {
                r = r * 1103515245u + 12345;
                d[i] = kind == 0 ? 0 : kind == 1 ? (uint8_t)(r >> 16) : kind == 2 ? (uint8_t)(r >> 16 & 1) : (uint8_t)(i / 7 * (i % 5));
            }
            size_t zn = 0, un = 0;
            uint8_t *z = yaz0_pack_smallest(d, n, head, &zn), *u = z ? yaz0_unpack(z, zn, &un) : NULL;
            CHECK(z && u && un == n && !memcmp(u, d, n) && !memcmp(z + 8, head, 8) && zn <= 16 + n + (n + 7) / 8);
            free(z), free(u);
        }
}

static void test_tick(void) {
    actor_patch_tick();
    CHECK(!(g_flag[0xb] & 1) && !(g_copy[0x10] & 1));  // (no actor: nothing patched)
    actor_patch_name("Actor/Pack/Middle.x");
    g_have_copy = false, actor_patch_tick(), g_have_copy = true;
    CHECK(!(g_flag[0xb] & 1) && !(g_copy[0x10] & 1));  // (both or neither)
    actor_patch_tick();
    CHECK((g_flag[0xb] & 1) && (g_copy[0x10] & 1));
    strcpy(g_names[0][5], "Middle"), actor_patch_tick();
    CHECK(!(g_flag[0xb] & 1) && !(g_copy[0x10] & 1));
    g_names[0][5][0] = 0;
    for (int t = 0; t < 2; t++) {
        strcpy(g_names[t][4], "Middle");
        actor_patch_tick();
        CHECK(!(g_flag[0xb] & 1) && !(g_copy[0x10] & 1));
        g_names[t][4][0] = 0;
        actor_patch_tick();
        CHECK((g_flag[0xb] & 1) && (g_copy[0x10] & 1));
    }
    g_lists = 0;
    actor_patch_tick();
    CHECK(!(g_flag[0xb] & 1) && !(g_copy[0x10] & 1));
}

// The player's object linked to one with a state, which the tick marks while its "first time" bit is on
static void test_state(void) {
    static uint64_t info[16], player[32], obj[0x200], state[4], at = 1;
    static char text[64] = "Middle";
    uint32_t *bits = (uint32_t *)&state[1];
    at = (uint64_t)(uintptr_t)info, g_site.player_info = (uint64_t)(uintptr_t)&at;
    info[12] = (uint64_t)(uintptr_t)player, obj[2] = (uint64_t)(uintptr_t)text;
    obj[0xb10 / 8] = (uint64_t)(uintptr_t)state, state[2] = (uint64_t)(uintptr_t)obj;
    *bits = 0x420;
    actor_patch_tick();
    CHECK(*bits == 0x420);  // (not linked)
    player[16] = (uint64_t)(uintptr_t)obj;
    strcpy(text, "Middle2"), actor_patch_tick();
    CHECK(*bits == 0x420);  // (another actor)
    strcpy(text, "Middle"), actor_patch_tick();
    CHECK(*bits == 0xc20);
    *bits &= ~0x400u, actor_patch_tick();
    CHECK(*bits == 0x20);
    *bits = 0x820, actor_patch_tick();
    CHECK(*bits == 0x820);  // (the game's own bit stays)
    // the flag keeps its value, whatever the lists say, while the object that was linked is in the world
    g_lists = 6, g_flag[0xb] = 0, ((uint8_t *)obj)[0x64] = 1, actor_patch_tick();
    player[16] = 0, actor_patch_tick();
    CHECK(*bits == 0x820 && !(g_flag[0xb] & 1));
    ((uint8_t *)obj)[0x64] = 2, actor_patch_tick();
    CHECK(g_flag[0xb] & 1);
    ((uint8_t *)obj)[0x64] = 1, player[16] = (uint64_t)(uintptr_t)obj, strcpy(g_names[0][1], "Middle"), actor_patch_tick();
    CHECK(g_flag[0xb] & 1);
    ((uint8_t *)obj)[0x64] = 2, player[16] = 0, actor_patch_tick();
    CHECK(!(g_flag[0xb] & 1));
    g_names[0][1][0] = 0;
    // the entry after the save's: it was the map's own (linked with the flag on), so it doesn't count until a save is read
    strcpy(g_names[0][5], "Middle"), actor_patch_tick();
    CHECK(g_flag[0xb] & 1);
    actor_patch_save_read(), actor_patch_tick();
    CHECK(!(g_flag[0xb] & 1));
    ((uint8_t *)obj)[0x64] = 1, player[16] = (uint64_t)(uintptr_t)obj, actor_patch_tick();  // (one the game made)
    ((uint8_t *)obj)[0x64] = 2, player[16] = 0, actor_patch_tick();
    CHECK(!(g_flag[0xb] & 1));
    g_names[0][5][0] = 0;
    g_site.player_info = 0;
}

int main(void) {
    test_map();
    test_map_pack();
    test_params();
    test_info();
    test_pack();
    test_tick();
    test_state();
    printf(failed ? "actor patch: %d failed\n" : "actor patch: ok\n", failed);
    return failed != 0;
}
