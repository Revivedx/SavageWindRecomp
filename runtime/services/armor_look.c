// Gameplay > Armor look: what Link wears keeps its defense, effects, set and price, and looks like another piece.
// An armor is an actor, and everything about it is in its pack (Actor/Pack/<name>.sbactorpack): a file of links
// (ActorLink) to its model, physics and animation lists, and one of numbers (GeneralParamList). The pack served for the
// worn armor (fs.c armor_look_patch) is the other armor's, with the worn one's own links and numbers in it: only the
// links to what is seen are the other's, and the few numbers that say how it is seen (its cloth, how hair and hood go
// with it). Both files are the game's AAMP format, made from the player's own files each time the game starts.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "archive.h"
#include "armor_look.h"

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

typedef struct { uint8_t *d; size_t n, cap; } Buf;

static bool buf_room(Buf *b, size_t more) {
    if (b->n + more <= b->cap) return true;
    size_t cap = (b->n + more) * 2;
    uint8_t *d = realloc(b->d, cap);
    if (!d) return false;
    b->d = d, b->cap = cap;
    return true;
}
static bool buf_add(Buf *b, const void *p, size_t n) {
    if (!buf_room(b, n)) return false;
    memcpy(b->d + b->n, p, n);
    b->n += n;
    return true;
}
static bool buf_align(Buf *b, size_t a) {
    size_t n = (a - b->n % a) % a;
    if (!buf_room(b, n)) return false;
    memset(b->d + b->n, 0, n);
    b->n += n;
    return true;
}

// ---- AAMP (version 2, little-endian): the parameter `key` (crc32 of its name) of the root list's object `obj`
// Returns where its entry is (0: none); its type, and where its value is.
enum { T_VEC3 = 4, T_STR32 = 7, T_STR64 = 8, T_STR256 = 15, T_STR = 20 };
static size_t param(const uint8_t *d, size_t n, uint32_t obj, uint32_t key, int *type, size_t *at) {
    if (n < 0x3C || memcmp(d, "AAMP", 4) || u32(d + 4) != 2) return 0;
    size_t root = 0x30 + (size_t)u32(d + 20);
    if (root + 12 > n) return 0;
    uint32_t objs = u32(d + root + 8);
    for (uint32_t i = 0; i < objs >> 16; i++) {
        size_t o = root + (objs & 0xffff) * 4 + i * 8;
        if (o + 8 > n) return 0;
        if (u32(d + o) != obj) continue;
        uint32_t params = u32(d + o + 4);
        for (uint32_t k = 0; k < params >> 16; k++) {
            size_t p = o + (params & 0xffff) * 4 + k * 8;
            if (p + 8 > n) return 0;
            if (u32(d + p) != key) continue;
            uint32_t v = u32(d + p + 4);
            *type = (int)(v >> 24), *at = p + (v & 0xffffff) * 4;
            return *at + 4 <= n ? p : 0;
        }
    }
    return 0;
}
static bool is_str(int type) { return type == T_STR32 || type == T_STR64 || type == T_STR256 || type == T_STR; }
static const char *str_at(const uint8_t *d, size_t n, size_t at) {
    return memchr(d + at, 0, n - at) ? (const char *)d + at : NULL;
}

// The parameter of `from` in `to`: a string goes to the end of the file, anything else in its place. One that either
// lacks stays as it is.
static bool param_copy(Buf *to, const uint8_t *from, size_t fn, uint32_t obj, uint32_t key) {
    int tf, tt;
    size_t vf, vt, p = param(to->d, to->n, obj, key, &tt, &vt);
    if (!p || !param(from, fn, obj, key, &tf, &vf) || is_str(tf) != is_str(tt)) return true;
    if (!is_str(tf)) {
        size_t n = tf == T_VEC3 ? 12 : 4;
        if (tf != tt || vf + n > fn || vt + n > to->n) return true;
        memcpy(to->d + vt, from + vf, n);
        return true;
    }
    const char *s = str_at(from, fn, vf), *old = str_at(to->d, to->n, vt);
    if (!s || !old) return false;
    if (!strcmp(s, old)) return true;
    size_t was = to->n;
    if (!buf_align(to, 4) || (to->n - p) / 4 > 0xffffff) return false;
    size_t at = to->n;
    if (!buf_add(to, s, strlen(s) + 1) || !buf_align(to, 4)) return false;
    put32(to->d + p + 4, (uint32_t)tt << 24 | (uint32_t)((at - p) / 4));
    put32(to->d + 12, (uint32_t)to->n);                                   // the file's size, and its strings'
    put32(to->d + 40, u32(to->d + 40) + (uint32_t)(to->n - was));
    return true;
}

static uint32_t crc(const char *s) { return (uint32_t)crc32(0, (const Bytef *)s, (uInt)strlen(s)); }

// ---- SARC
typedef struct { const char *name; const uint8_t *d; size_t n; uint32_t hash; } File;

static int by_hash(const void *a, const void *b) {
    uint32_t x = ((const File *)a)->hash, y = ((const File *)b)->hash;
    return x < y ? -1 : x > y;
}

static uint8_t *sarc_make(File *f, int nf, size_t *out_n) {
    uint32_t data_align = 0x100;  // (what the game's own packs use at most: cloth)
    Buf b = {0};
    size_t names = 0, at = 0;
    for (int i = 0; i < nf; i++) {
        f[i].hash = 0;
        for (const char *p = f[i].name; *p; p++) f[i].hash = f[i].hash * 101 + (uint32_t)(int8_t)*p;
        names += (strlen(f[i].name) + 4) & ~(size_t)3;
    }
    qsort(f, (size_t)nf, sizeof *f, by_hash);
    size_t data = (0x14 + 12 + (size_t)nf * 16 + 8 + names + data_align - 1) & ~(size_t)(data_align - 1);
    const uint8_t head[0x20] = {'S', 'A', 'R', 'C', 0x14, 0, 0xFF, 0xFE, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0,
                                'S', 'F', 'A', 'T', 12, 0, (uint8_t)nf, (uint8_t)(nf >> 8), 101, 0, 0, 0};
    bool ok = buf_add(&b, head, sizeof head);
    size_t name_at = 0;
    for (int i = 0; ok && i < nf; i++) {
        at = (at + data_align - 1) & ~(size_t)(data_align - 1);
        uint32_t node[4] = {f[i].hash, 0x01000000u | (uint32_t)(name_at / 4), (uint32_t)at, (uint32_t)(at + f[i].n)};
        ok = buf_add(&b, node, sizeof node);
        at += f[i].n;
        name_at += (strlen(f[i].name) + 4) & ~(size_t)3;
    }
    ok = ok && buf_add(&b, "SFNT\x08\0\0\0", 8);
    for (int i = 0; ok && i < nf; i++) ok = buf_add(&b, f[i].name, strlen(f[i].name) + 1) && buf_align(&b, 4);
    for (int i = 0; ok && i < nf; i++) ok = buf_align(&b, data_align) && buf_add(&b, f[i].d, f[i].n);
    if (!ok) { free(b.d); return NULL; }
    put32(b.d + 8, (uint32_t)b.n), put32(b.d + 12, (uint32_t)data);
    *out_n = b.n;
    return b.d;
}

static bool find(const uint8_t *d, size_t n, const char *name, const uint8_t **f, size_t *fn) {
    uint32_t off, s, e;
    if (sarc_find(d, n, name, &off, &s, &e) < 0 || e <= s || (size_t)off + e > n) return false;
    *f = d + off + s, *fn = e - s;
    return true;
}

// The name of an armor's numbers file: its links say which
static bool params_name(const uint8_t *link, size_t n, char *out, size_t cap) {
    int type;
    size_t at;
    if (!param(link, n, crc("LinkTarget"), crc("GParamUser"), &type, &at) || !is_str(type)) return false;
    const char *s = str_at(link, n, at);
    return s && (size_t)snprintf(out, cap, "Actor/GeneralParamList/%s.bgparamlist", s) < cap;
}

uint8_t *armor_look_pack(const char *real, const uint8_t *rp, size_t rn, const char *look, const uint8_t *lp, size_t ln,
                         size_t *out_n, uint32_t *link_grow, uint32_t *param_grow) {
    static const char recipe[] = "Actor/Recipe/";
    char rlink[96], llink[96], rparam[128], lparam[128];
    snprintf(rlink, sizeof rlink, "Actor/ActorLink/%s.bxml", real);
    snprintf(llink, sizeof llink, "Actor/ActorLink/%s.bxml", look);
    const uint8_t *rl, *ll, *rg, *lg;
    size_t rln, lln, rgn, lgn;
    if (!find(rp, rn, rlink, &rl, &rln) || !find(lp, ln, llink, &ll, &lln)) return NULL;
    if (!params_name(rl, rln, rparam, sizeof rparam) || !params_name(ll, lln, lparam, sizeof lparam)) return NULL;
    if (!find(rp, rn, rparam, &rg, &rgn) || !find(lp, ln, lparam, &lg, &lgn)) return NULL;

    Buf links = {0}, params = {0};
    File *files = NULL;
    uint8_t *out = NULL;
    int nl = sarc_count(lp, ln), nr = sarc_count(rp, rn), nf = 0;
    if (nl <= 0 || nr <= 0 || nl + nr > 0xfff0 || !(files = malloc((size_t)(nl + nr + 2) * sizeof *files))) return NULL;
    bool ok = buf_add(&links, rl, rln) && buf_add(&params, rg, rgn);
    static const char *const seen[] = {"ModelUser", "ASUser", "PhysicsUser", "AttentionUser", "LODUser", "BoneControlUser",
                                       "ElinkUser", "SlinkUser", "XlinkUser", "AnimationInfo", "RgConfigListUser",
                                       "RgBlendWeightUser"};
    for (size_t i = 0; ok && i < sizeof seen / sizeof *seen; i++)
        ok = param_copy(&links, ll, lln, crc("LinkTarget"), crc(seen[i]));
    // The numbers about how it is seen: Armor (its cloth's name and three more about the cloth), ArmorHead (where the
    // hood goes and which it is; not which monsters a mask fools) and ArmorUpper (all of them)
    static const struct { const char *obj; uint32_t key; } how[] = {
        {"Armor", 0x625fd8d4}, {"Armor", 0x9cd704e8}, {"Armor", 0x5a4de481}, {"Armor", 0x1eda0689},
        {"ArmorHead", 0x945dc558}, {"ArmorHead", 0x3ddc2727},
        {"ArmorUpper", 0x0ba7b837}, {"ArmorUpper", 0x21786c3f}, {"ArmorUpper", 0x4632d089}, {"ArmorUpper", 0x27ec19b7},
        {"ArmorUpper", 0xb7d0e4cf}};
    for (size_t i = 0; ok && i < sizeof how / sizeof *how; i++)
        ok = param_copy(&params, lg, lgn, crc(how[i].obj), how[i].key);
    for (int i = 0; ok && i < nl; i++) {
        File f = {0};
        if (!sarc_node(lp, ln, i, &f.name, &f.d, &f.n) || !f.name) ok = false;
        else if (strcmp(f.name, llink) && strcmp(f.name, lparam) && strcmp(f.name, rparam) && strncmp(f.name, recipe, sizeof recipe - 1))
            files[nf++] = f;
    }
    // What the worn armor's own links still name: the materials that make it, in the packs of the pieces with upgrades
    for (int i = 0; ok && i < nr; i++) {
        File f = {0};
        if (!sarc_node(rp, rn, i, &f.name, &f.d, &f.n) || !f.name) ok = false;
        else if (!strncmp(f.name, recipe, sizeof recipe - 1)) files[nf++] = f;
    }
    if (ok) {
        files[nf++] = (File){rlink, links.d, links.n, 0};
        files[nf++] = (File){rparam, params.d, params.n, 0};
        out = sarc_make(files, nf, out_n);
        *link_grow = (uint32_t)(links.n - rln), *param_grow = (uint32_t)(params.n - rgn);
    }
    free(files), free(links.d), free(params.d);
    return out;
}

// ---- ActorInfo: BYML, little endian. A dictionary is a type byte (0xc1), a 24-bit count and that many entries of a
// 24-bit key number, a type byte and a 32-bit value; keys and strings are numbers in two sorted tables of names.
typedef struct { const uint8_t *d; size_t n; } Byml;

static uint32_t node_count(Byml b, uint32_t at, uint8_t type, uint32_t each) {
    if (at + 4ull > b.n || b.d[at] != type) return 0;
    uint32_t count = u32(b.d + at) >> 8;
    return at + 4ull + (uint64_t)count * each <= b.n ? count : 0;
}
static const char *table_name(Byml b, uint32_t table, uint32_t i) {
    if (i >= node_count(b, table, 0xc2, 4)) return "";
    uint64_t at = (uint64_t)table + u32(b.d + table + 4 + 4 * i);
    return at < b.n && memchr(b.d + at, 0, b.n - at) ? (const char *)b.d + at : "";
}
// The place of a key's value in a dictionary, 0 if it hasn't got it (as this type)
static uint32_t value_at(Byml b, uint32_t dict, const char *key, uint8_t type) {
    uint32_t keys = u32(b.d + 4), n = node_count(b, dict, 0xc1, 8);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = dict + 4 + 8 * i;
        if (b.d[e + 3] == type && !strcmp(table_name(b, keys, u32(b.d + e) & 0xffffff), key)) return e + 4;
    }
    return 0;
}

int armor_look_info(uint8_t *d, size_t n, const char *part, const char *look) {
    enum { STRING = 0xa0, ARRAY = 0xc0, BOOLEAN = 0xd0, INTEGER = 0xd1 };
    static const struct { const char *key; uint8_t type; } seen[] = {
        {"bfres", STRING}, {"mainModel", STRING}, {"armorHeadMantleType", INTEGER}, {"armorUpperUseMantleType", INTEGER},
        {"armorUpperDisableSelfMantle", BOOLEAN}};
    Byml b = {d, n};
    if (n < 16 || d[0] != 'Y' || d[1] != 'B') return 0;
    uint32_t strings = u32(d + 8), list = value_at(b, u32(d + 12), "Actors", ARRAY);
    if (!list) return 0;
    list = u32(d + list);
    uint32_t count = node_count(b, list, ARRAY, 5);  // (a type byte and a value each)
    uint64_t values = (list + 4ull + count + 3) & ~3ull;
    if (values + 4ull * count > n) return 0;
    uint32_t from = 0;
    int done = 0;
    for (int pass = 0; pass < 2; pass++)  // the look's own entry first
        for (uint32_t i = 0; i < count; i++) {
            uint32_t actor = u32(d + values + 4 * i), at = value_at(b, actor, "name", STRING);
            const char *name = at ? table_name(b, strings, u32(d + at)) : "";
            if (!pass) {
                if (!strcmp(name, look)) { from = actor; break; }
                continue;
            }
            if (!from || actor == from || strncmp(name, "Armor_", 6) || name[6] < '0' || name[6] > '9' || !strstr(name, part))
                continue;
            for (size_t k = 0; k < sizeof seen / sizeof *seen; k++) {
                uint32_t to = value_at(b, actor, seen[k].key, seen[k].type), src = value_at(b, from, seen[k].key, seen[k].type);
                if (to && src) put32(d + to, u32(d + src));
            }
            // the memory the actor's parts get: enough for either
            uint32_t to = value_at(b, actor, "instSize", INTEGER), src = value_at(b, from, "instSize", INTEGER);
            if (to && src && u32(d + src) > u32(d + to)) put32(d + to, u32(d + src));
            done++;
        }
    return done;
}
