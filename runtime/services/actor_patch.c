// Runtime actor parameter patches: an actor's parameters and the map unit it is in, changed in memory on the player's
// own copy of the files as the game's image is laid out (fs.c actor_patches), from folders and from a .nup alike.
// Nothing on disk and nothing in the save changes. Names are matched by their crc32, as the game's own formats do.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "../achievements.h"
#include "../control_mem.h"
#include "../game_sites.h"
#include "../rt.h"
#include "actor_patch.h"
#include "archive.h"

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

// ---- the parameters (AAMP, version 2): int parameters of the root list's objects, by the crc32 of object and name

static const struct { uint32_t obj, key; int32_t value; } k_params[] = {
    {0xa35b001cu, 0x3c786c90u, 5},
    {0x70d63d87u, 0x29130600u, 65},
};
enum { NPARAMS = sizeof k_params / sizeof *k_params, T_INT = 2 };

typedef struct { size_t entry, at; int type; } Param;

// Every parameter of the root list's objects in turn (*i counts them); false: no more, or the file isn't as expected
static bool param_next(const uint8_t *d, size_t n, uint32_t *i, uint32_t *obj, uint32_t *key, Param *out) {
    if (n < 0x3C || memcmp(d, "AAMP", 4) || u32(d + 4) != 2) return false;
    size_t root = 0x30 + (size_t)u32(d + 20);
    if (root + 12 > n) return false;
    uint32_t objs = u32(d + root + 8), left = *i;
    for (uint32_t o = 0; o < objs >> 16; o++) {
        size_t at = root + (size_t)(objs & 0xffff) * 4 + (size_t)o * 8;
        if (at + 8 > n) return false;
        uint32_t params = u32(d + at + 4);
        if (left >= params >> 16) { left -= params >> 16; continue; }
        size_t p = at + (size_t)(params & 0xffff) * 4 + (size_t)left * 8;
        if (p + 8 > n) return false;
        uint32_t v = u32(d + p + 4);
        *out = (Param){p, p + (size_t)(v & 0xffffff) * 4, (int)(v >> 24)};
        if (out->at + 4 > n) return false;
        *obj = u32(d + at), *key = u32(d + p);
        ++*i;
        return true;
    }
    return false;
}

// The file keeps equal values once, so a value can be the data of several parameters: one of those is pointed at
// another int that has the new value instead of writing over it.
static bool param_set(uint8_t *d, size_t n, uint32_t want_obj, uint32_t want_key, int32_t value) {
    Param p, me = {0};
    uint32_t obj, key;
    for (uint32_t i = 0; param_next(d, n, &i, &obj, &key, &p);)
        if (obj == want_obj && key == want_key && p.type == T_INT) me = p;
    if (!me.entry) return false;
    if ((int32_t)u32(d + me.at) == value) return true;
    size_t other = 0;
    int users = 0;
    for (uint32_t i = 0; param_next(d, n, &i, &obj, &key, &p);) {
        users += p.at == me.at;
        if (p.type == T_INT && (int32_t)u32(d + p.at) == value && p.at > me.entry) other = p.at;
    }
    if (users == 1) { put32(d + me.at, (uint32_t)value); return true; }
    if (!other || (other - me.entry) % 4 || (other - me.entry) / 4 > 0xffffff) return false;
    put32(d + me.entry + 4, (uint32_t)T_INT << 24 | (uint32_t)((other - me.entry) / 4));
    return true;
}

bool actor_params_patch(uint8_t *pack, size_t n) {
    static const char ext[] = ".bgparamlist";
    for (int i = 0, k = sarc_count(pack, n); i < k; i++) {
        const char *name;
        const uint8_t *f;
        size_t fn;
        if (!sarc_node(pack, n, i, &name, &f, &fn) || !name) continue;
        size_t l = strlen(name);
        if (l < sizeof ext || strcmp(name + l - (sizeof ext - 1), ext)) continue;
        uint8_t *was = malloc(fn), *d = pack + (f - pack);
        if (!was) return false;
        memcpy(was, d, fn);
        bool ok = true;
        for (int p = 0; ok && p < NPARAMS; p++) ok = param_set(d, fn, k_params[p].obj, k_params[p].key, k_params[p].value);
        if (!ok) memcpy(d, was, fn);  // (all of them or none)
        free(was);
        return ok;
    }
    return false;
}

// ---- the map unit (BYML, little-endian): its nodes stay where they are, and the two name tables, the list of objects
// and the root are written again after them with the new entries in. A name's index is its place in its sorted table,
// so the indices in the old nodes move up by the names added before them.

enum { B_STR = 0xa0, B_ARR = 0xc0, B_DICT = 0xc1, B_BOOL = 0xd0, B_INT = 0xd1, B_FLT = 0xd2, B_UINT = 0xd3 };

typedef struct { uint8_t *d; size_t n, cap; bool bad; } Out;

static uint32_t out_add(Out *o, const void *p, size_t n) {  // (where it went, 4-aligned after)
    size_t pad = (4 - n % 4) % 4, at = o->n;
    if (o->n + n + pad > o->cap) {
        size_t cap = (o->n + n + pad) * 2;
        uint8_t *d = o->bad ? NULL : realloc(o->d, cap);
        if (!d) { o->bad = true; return 0; }
        o->d = d, o->cap = cap;
    }
    memcpy(o->d + at, p, n);
    memset(o->d + at + n, 0, pad);
    o->n += n + pad;
    return (uint32_t)at;
}

typedef struct { const char **s; uint32_t n, old; uint32_t *map; } Names;  // map: old index -> new

static int by_name(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static bool names_read(const uint8_t *d, size_t n, uint32_t at, Names *t, const char *const *more, uint32_t nmore) {
    if (at < 0x10 || (size_t)at + 8 > n || d[at] != 0xc2) return false;
    uint32_t cnt = u32(d + at) >> 8;
    if ((uint64_t)at + 8 + (uint64_t)cnt * 4 > n) return false;
    t->s = malloc(sizeof *t->s * (cnt + nmore)), t->map = malloc(sizeof *t->map * (cnt + 1));
    if (!t->s || !t->map) return false;
    const char **was = malloc(sizeof *was * (cnt + 1));
    if (!was) return false;
    t->n = t->old = cnt;
    bool ok = true;
    for (uint32_t i = 0; ok && i < cnt; i++) {
        uint64_t s = (uint64_t)at + u32(d + at + 4 + i * 4);
        ok = s < n && memchr(d + s, 0, n - (size_t)s);
        if (ok) t->s[i] = was[i] = (const char *)d + s;
        if (ok && i) ok = strcmp(was[i - 1], was[i]) < 0;
    }
    for (uint32_t m = 0; ok && m < nmore; m++)
        if (!bsearch(&more[m], was, cnt, sizeof *was, by_name)) t->s[t->n++] = more[m];
    if (ok) qsort(t->s, t->n, sizeof *t->s, by_name);
    for (uint32_t i = 0, k = 0; ok && i < cnt; i++, k++) {
        while (strcmp(t->s[k], was[i])) k++;
        t->map[i] = k;
    }
    free(was);
    return ok;
}

// A table of names' bytes (names_read has checked it): its last offset is its end, the last name's where that is wrong
static size_t table_size(const uint8_t *d, uint32_t at) {
    uint32_t cnt = u32(d + at) >> 8, last = cnt ? u32(d + at + 4 + (cnt - 1) * 4) : 8, end = u32(d + at + 4 + cnt * 4);
    size_t least = cnt ? last + strlen((const char *)d + at + last) + 1 : 8;
    return end >= least && end <= least + 3 ? end : least;
}

static uint32_t name_at(const Names *t, const char *s) {
    const char **p = bsearch(&s, t->s, t->n, sizeof *t->s, by_name);
    return p ? (uint32_t)(p - t->s) : 0;
}

static uint32_t names_write(Out *o, const Names *t) {
    size_t head = 4 + 4 * ((size_t)t->n + 1), size = head;
    for (uint32_t i = 0; i < t->n; i++) size += strlen(t->s[i]) + 1;
    uint8_t *b = malloc(size);
    if (!b) { o->bad = true; return 0; }
    put32(b, 0xc2u | t->n << 8);
    size_t at = head;
    for (uint32_t i = 0; i <= t->n; i++) {
        put32(b + 4 + i * 4, (uint32_t)at);
        if (i == t->n) break;
        size_t l = strlen(t->s[i]) + 1;
        memcpy(b + at, t->s[i], l);
        at += l;
    }
    uint32_t r = out_add(o, b, size);
    free(b);
    return r;
}

// The indices in the node at `at` and those under it, once each (a node can be used in several places)
static bool renumber(uint8_t *d, size_t n, uint32_t at, const Names *keys, const Names *strs, uint8_t *seen, int depth) {
    if (at < 0x10 || at % 4 || (size_t)at + 4 > n || depth > 32) return false;
    if (seen[at / 32] >> (at / 4 % 8) & 1) return true;
    seen[at / 32] |= (uint8_t)(1 << (at / 4 % 8));
    uint32_t cnt = u32(d + at) >> 8;
    bool dict = d[at] == B_DICT;
    if (!dict && d[at] != B_ARR) return false;
    uint64_t vals = (uint64_t)at + 4 + (dict ? 4 : ((uint64_t)cnt + 3) & ~3ull);
    if (vals + (uint64_t)cnt * (dict ? 8 : 4) > n + (dict ? 4 : 0)) return false;
    for (uint32_t i = 0; i < cnt; i++) {
        uint8_t *v = d + vals + (size_t)i * (dict ? 8 : 4), type = dict ? v[-1] : d[at + 4 + i];
        if (dict) {
            uint32_t k = u32(v - 4) & 0xffffff;
            if (k >= keys->old) return false;
            put32(v - 4, keys->map[k] | (uint32_t)type << 24);
        }
        if (type == B_STR) {
            uint32_t s = u32(v);
            if (s >= strs->old) return false;
            put32(v, strs->map[s]);
        } else if ((type == B_ARR || type == B_DICT) && !renumber(d, n, u32(v), keys, strs, seen, depth + 1)) {
            return false;
        }
    }
    return true;
}

typedef struct { const char *key; uint8_t type; uint32_t v; } Field;

static const Names *g_sort;
static int by_key(const void *a, const void *b) {
    return (int)name_at(g_sort, ((const Field *)a)->key) - (int)name_at(g_sort, ((const Field *)b)->key);
}

static uint32_t dict_write(Out *o, const Names *keys, Field *f, uint32_t n) {
    uint8_t b[4 + 8 * 16];
    g_sort = keys;  // (the image is laid out by one thread)
    qsort(f, n, sizeof *f, by_key);
    put32(b, B_DICT | n << 8);
    for (uint32_t i = 0; i < n; i++) {
        put32(b + 4 + i * 8, name_at(keys, f[i].key) | (uint32_t)f[i].type << 24);
        put32(b + 8 + i * 8, f[i].v);
    }
    return out_add(o, b, 4 + 8 * (size_t)n);
}

static uint32_t array3_write(Out *o, const uint32_t v[3]) {
    uint8_t b[20] = {B_ARR, 3, 0, 0, B_FLT, B_FLT, B_FLT};
    memcpy(b + 8, v, 12);
    return out_add(o, b, sizeof b);
}
static uint32_t array1_write(Out *o, uint32_t node) {
    uint8_t b[12] = {B_ARR, 1, 0, 0, B_DICT};
    put32(b + 8, node);
    return out_add(o, b, sizeof b);
}

// Where it goes and how far it wanders from there (floats), the two entries' ids (of no other in the maps), and the
// game's own unused, never saved flag that says whether it is there (actor_patch_tick)
static const uint32_t k_at[3] = {0xc2840000u, 0x43030000u, 0x433a0000u}, k_reach = 0x41f00000u;
static const uint32_t k_id[2] = {0x2f61c5d3u, 0x6b0e94a7u};
#define USE_FLAG "EventV2TestFlg_0"

static const char *const k_keys[] = {
    "!Parameters", "AppearFade", "DefinitionName", "DestUnitHashId", "HashId", "IncrementSave", "LinksToObj",
    "MakeSaveFlag", "NoChangeSignal", "OnlyOne", "SRTHash", "SaveFlag", "SaveFlagOnOffType", "Translate", "TraversePos",
    "TraverseRadiusXZ", "UnitConfigName", "X", "Y", "Z"};

uint8_t *map_unit_patch(const uint8_t *d, size_t n, const char *actor, size_t *out_n) {
    if (n < 0x10 || n > 0x4000000 || memcmp(d, "YB", 2) || !actor[0]) return NULL;
    uint32_t root = u32(d + 12);
    if (root < 0x10 || root % 4 || (size_t)root + 4 > n || d[root] != B_DICT) return NULL;
    const char *const strings[] = {"Create", "LinkTagAnd", USE_FLAG, actor};
    Names keys = {0}, strs = {0};
    Out o = {0};
    uint8_t *seen = calloc(1, n / 32 + 1);
    uint32_t nroot = u32(d + root) >> 8, objs = 0, *list = NULL;
    bool ok = seen && names_read(d, n, u32(d + 4), &keys, k_keys, sizeof k_keys / sizeof *k_keys) &&
              names_read(d, n, u32(d + 8), &strs, strings, sizeof strings / sizeof *strings) &&
              (size_t)root + 4 + (size_t)nroot * 8 <= n;
    out_add(&o, d, n);
    ok = ok && !o.bad && renumber(o.d, n, root, &keys, &strs, seen, 0);
    size_t objs_at = 0;  // (the root's entry for the objects)
    for (uint32_t i = 0; ok && i < nroot; i++) {
        size_t e = root + 4 + (size_t)i * 8;
        if ((u32(o.d + e) & 0xffffff) == name_at(&keys, "Objs") && o.d[e + 3] == B_ARR) objs_at = e + 4, objs = u32(o.d + e + 4);
    }
    ok = ok && objs_at;
    uint32_t cnt = ok ? u32(o.d + objs) >> 8 : 0, hash_key = ok ? name_at(&keys, "HashId") : 0;
    if (ok) ok = (list = malloc(sizeof *list * (cnt + 2))) != NULL;
    if (ok) {
        uint32_t node[2];
        const uint32_t text[2] = {name_at(&strs, "LinkTagAnd"), name_at(&strs, actor)};
        Field fade[] = {{"AppearFade", B_BOOL, 0}};
        Field link[] = {{"!Parameters", B_DICT, dict_write(&o, &keys, fade, 1)},
                        {"DefinitionName", B_STR, name_at(&strs, "Create")},
                        {"DestUnitHashId", B_UINT, k_id[1]}};
        uint32_t links = array1_write(&o, dict_write(&o, &keys, link, 3));
        Field tag[] = {{"IncrementSave", B_BOOL, 0}, {"MakeSaveFlag", B_INT, 0}, {"NoChangeSignal", B_BOOL, 0},
                       {"SaveFlag", B_STR, name_at(&strs, USE_FLAG)}, {"SaveFlagOnOffType", B_INT, 0}};
        uint32_t tag_params = dict_write(&o, &keys, tag, 5), at = array3_write(&o, k_at);
        Field first[] = {{"!Parameters", B_DICT, tag_params}, {"HashId", B_UINT, k_id[0]}, {"LinksToObj", B_ARR, links},
                         {"SRTHash", B_INT, 0}, {"Translate", B_ARR, at}, {"UnitConfigName", B_STR, text[0]}};
        node[0] = dict_write(&o, &keys, first, 6);
        Field centre[] = {{"X", B_FLT, k_at[0]}, {"Y", B_FLT, k_at[1]}, {"Z", B_FLT, k_at[2]}};
        Field wander[] = {{"TraversePos", B_DICT, dict_write(&o, &keys, centre, 3)}, {"TraverseRadiusXZ", B_FLT, k_reach}};
        Field second[] = {{"!Parameters", B_DICT, dict_write(&o, &keys, wander, 2)}, {"HashId", B_UINT, k_id[1]},
                          {"OnlyOne", B_BOOL, 1}, {"SRTHash", B_INT, 0}, {"Translate", B_ARR, at},
                          {"UnitConfigName", B_STR, text[1]}};
        node[1] = dict_write(&o, &keys, second, 6);
        // the objects in the order of their ids, as they were
        uint32_t w = 0, added = 0;
        for (uint32_t i = 0; ok && !o.bad && i < cnt; i++) {
            uint32_t v = u32(d + objs + 4 + ((cnt + 3) & ~3u) + (size_t)i * 4), id = 0;
            if (d[objs + 4 + i] != B_DICT) { ok = false; break; }
            for (uint32_t k = 0, m = u32(o.d + v) >> 8; k < m; k++)
                if ((u32(o.d + v + 4 + k * 8) & 0xffffff) == hash_key) id = u32(o.d + v + 8 + k * 8);
            if (id == k_id[0] || id == k_id[1]) { ok = false; break; }
            while (added < 2 && k_id[added] < id) list[w++] = node[added++];
            list[w++] = v;
        }
        while (ok && added < 2) list[w++] = node[added++];
        size_t head = 4 + (((size_t)w + 3) & ~(size_t)3);
        uint8_t *types = ok ? calloc(1, head + (size_t)w * 4) : NULL;
        ok = types && !o.bad;
        if (ok) {
            put32(types, B_ARR | w << 8);
            memset(types + 4, B_DICT, w);
            memcpy(types + head, list, (size_t)w * 4);
            uint32_t arr = out_add(&o, types, head + (size_t)w * 4);
            uint32_t kt = keys.n == keys.old ? u32(d + 4) : names_write(&o, &keys), st = names_write(&o, &strs);
            ok = !o.bad;
            if (ok) {  // (what these replace is of no use any more: zeros, so the file packs small)
                put32(o.d + objs_at, arr), put32(o.d + 4, kt), put32(o.d + 8, st);
                memset(o.d + objs, 0, 4 + ((cnt + 3) & ~3u) + (size_t)cnt * 4);
                memset(o.d + u32(d + 8), 0, table_size(d, u32(d + 8)));
                if (kt != u32(d + 4)) memset(o.d + u32(d + 4), 0, table_size(d, u32(d + 4)));
            }
        }
        free(types);
    }
    ok = ok && !o.bad && o.n - n < ACTOR_PATCH_MAP_GROW;
    free(seen), free(list), free(keys.s), free(keys.map), free(strs.s), free(strs.map);
    if (!ok) { free(o.d); return NULL; }
    *out_n = o.n;
    return o.d;
}

uint8_t *map_pack_patch(const uint8_t *pack, size_t n, const char *actor, size_t *out_n) {
    for (int i = 0, cnt = sarc_count(pack, n); i < cnt; i++) {
        const char *name;
        const uint8_t *f;
        size_t fn, un = 0, mn = 0, zn = 0;
        if (!sarc_node(pack, n, i, &name, &f, &fn) || !name || crc32(0, (const Bytef *)name, (uInt)strlen(name)) != ACTOR_PATCH_MAP)
            continue;
        uint8_t *u = yaz0_unpack(f, fn, &un), *m = u ? map_unit_patch(u, un, actor, &mn) : NULL;
        uint8_t *z = m ? yaz0_pack_smallest(m, mn, f + 8, &zn) : NULL, *out = NULL;
        uint32_t base = u32(pack + 12);
        size_t at = base + ((n - base + 0xF) & ~(size_t)0xF);
        if (z && at + zn < 0x7fffffff && (out = calloc(1, at + zn))) {
            memcpy(out, pack, n), memcpy(out + at, z, zn);
            put32(out + 8, (uint32_t)(at + zn));
            put32(out + 0x20 + (size_t)i * 16 + 8, (uint32_t)(at - base));
            put32(out + 0x20 + (size_t)i * 16 + 12, (uint32_t)(at + zn - base));
            *out_n = at + zn;
        }
        free(u), free(m), free(z);
        return out;
    }
    return NULL;
}

static char g_actor[64];  // actor_patch_name's

// ---- the table of all actors: a dictionary for each in the list "Actors", with some of its parameters

// The place of a key's value in a dictionary, 0 if it hasn't got it as this type
static size_t dict_value(const uint8_t *d, size_t n, uint32_t at, uint32_t key, uint8_t type) {
    uint32_t keys = u32(d + 4);
    if ((size_t)at + 4 > n || d[at] != B_DICT || (size_t)keys + 4 > n || d[keys] != 0xc2) return 0;
    uint32_t cnt = u32(d + at) >> 8, nkeys = u32(d + keys) >> 8;
    if ((uint64_t)at + 4 + (uint64_t)cnt * 8 > n || (uint64_t)keys + 8 + (uint64_t)nkeys * 4 > n) return 0;
    for (uint32_t i = 0; i < cnt; i++) {
        size_t e = (size_t)at + 4 + (size_t)i * 8;
        uint32_t k = u32(d + e) & 0xffffff;
        if (d[e + 3] != type || k >= nkeys) continue;
        uint64_t s = (uint64_t)keys + u32(d + keys + 4 + (size_t)k * 4);
        const uint8_t *end = s < n ? memchr(d + s, 0, n - (size_t)s) : NULL;
        if (end && crc32(0, d + s, (uInt)(end - (d + s))) == key) return e + 4;
    }
    return 0;
}

bool actor_info_patch(uint8_t *d, size_t n) {
    enum { K_ACTORS = 0xd887f5d3u, K_NAME = 0x5e237e06u, K_VALUE = 0x2c585642u };
    if (!g_actor[0] || n < 16 || memcmp(d, "YB", 2)) return false;
    size_t v = dict_value(d, n, u32(d + 12), K_ACTORS, B_ARR);
    uint32_t list = v ? u32(d + v) : 0, strs = u32(d + 8);
    if (!list || (size_t)list + 4 > n || d[list] != B_ARR || (size_t)strs + 4 > n || d[strs] != 0xc2) return false;
    uint32_t cnt = u32(d + list) >> 8, nstrs = u32(d + strs) >> 8;
    uint64_t vals = (uint64_t)list + 4 + (((uint64_t)cnt + 3) & ~3ull);
    if (vals + (uint64_t)cnt * 4 > n || (uint64_t)strs + 8 + (uint64_t)nstrs * 4 > n) return false;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t at = u32(d + vals + (size_t)i * 4);
        size_t name = dict_value(d, n, at, K_NAME, B_STR), len = strlen(g_actor) + 1;
        if (!name || u32(d + name) >= nstrs) continue;
        uint64_t s = (uint64_t)strs + u32(d + strs + 4 + (size_t)u32(d + name) * 4);
        if (s + len > n || memcmp(d + s, g_actor, len)) continue;
        size_t val = dict_value(d, n, at, K_VALUE, B_INT);
        if (val) put32(d + val, (uint32_t)k_params[0].value);
        return val != 0;
    }
    return false;
}

// ---- whether it is there: not while the save's own lists have the actor. The flag is the game's, on while the lists
// are found in its memory and none has it; without them (or without the flag) it stays off, as the game starts it.

// The save's entries of a list. The first list has one more after them, for an object the game makes again itself, where
// it was, after a load. That counts too, or there would be a second one beside it, but not when it has been the map's own
// object since the last load: the game doesn't make that one again, the map does.
enum { LIST_SLOTS = 5 };
static _Atomic bool g_maps_own;
void actor_patch_save_read(void) { g_maps_own = false; }

void actor_patch_name(const char *pack_path) {
    const char *b = strrchr(pack_path, '/');
    snprintf(g_actor, sizeof g_actor, "%.*s", (int)strcspn(b ? b + 1 : pack_path, "."), b ? b + 1 : pack_path);
}

// The second parameter only counts in an object with this state bit, which the game sets from a third one as it makes the
// object. That one is for much more than this, so it stays as it is, and the bit is set in the object itself: from when
// the player has it linked until the game takes its "first time" bit away. The game changes these bits atomically too.
enum { INFO_PLAYER = 0x60, LINKED = 0x80, NAME = 0x10, PHASE = 0x64, STATE = 0xb10, STATE_OWNER = 0x10, STATE_BITS = 8 };
enum { BIT_FIRST = 0x400, BIT_COUNTS = 0x800 };

static uint64_t g_linked;  // (the last object of the actor that the player was linked to)

static bool is_actor(uint64_t obj) {
    uint64_t text;
    char name[sizeof g_actor] = "";
    return obj && control_mem_peek(obj + NAME, &text, 8) && control_mem_peek(text, name, strlen(g_actor) + 1) &&
           !strcmp(name, g_actor);
}

// That object is still in the world (its phase is 1 while it is; one that is gone keeps its name for a while)
static bool linked_lives(void) {
    uint8_t phase;
    if (g_linked && !(is_actor(g_linked) && control_mem_peek(g_linked + PHASE, &phase, 1) && phase == 1)) g_linked = 0;
    return g_linked != 0;
}

static void state_tick(void) {
    static uint64_t mine;  // (the state whose bit was set here)
    uint64_t info, player, obj, state, owner;
    if (!g_site.player_info || !control_mem_peek(g_site.player_info, &info, 8) || !info ||
        !control_mem_peek(info + INFO_PLAYER, &player, 8) || !player ||
        !control_mem_peek(player + LINKED, &obj, 8) || !is_actor(obj) || !control_mem_peek(obj + STATE, &state, 8) ||
        !state || !control_mem_peek(state + STATE_OWNER, &owner, 8) || owner != obj)
        return;
    g_linked = obj;
    uint32_t *bits = (uint32_t *)(uintptr_t)(state + STATE_BITS), was = __atomic_load_n(bits, __ATOMIC_RELAXED);
    if (was & BIT_FIRST) {
        if (!(was & BIT_COUNTS)) __atomic_fetch_or(bits, BIT_COUNTS, __ATOMIC_RELAXED), mine = state;
    } else if (mine == state) {
        __atomic_fetch_and(bits, ~(uint32_t)BIT_COUNTS, __ATOMIC_RELAXED), mine = 0;
    }
}

void actor_patch_tick(void) {
    static uint32_t flag;
    uint64_t obj, copy;
    bool s32;
    if (!g_actor[0]) return;
    state_tick();
    if (!flag) flag = ach_crc32(USE_FLAG);
    if (!ach_live_flag(flag, &obj, &s32) || s32 || !ach_live_copy(obj, &copy)) return;
    // It stays as it is while the object that was linked is in the world: off, the game takes the map's object away,
    // linked or not; on, there would be a second one beside an object that isn't the map's.
    if (linked_lives()) {
        if (*(volatile uint8_t *)(uintptr_t)(obj + 0xb) & 1) g_maps_own = true;
        return;
    }
    bool use = true;
    for (int t = 0; use && t < ACH_TEXTS; t++) {
        char name[ACH_TEXT_MAX][64];
        int n = ach_live_texts(t, name);
        use = n >= LIST_SLOTS;
        for (int i = 0; use && i < n; i++)
            if (i < LIST_SLOTS || !g_maps_own) use = strcmp(name[i], g_actor) != 0;
    }
    for (int i = 0; i < 2; i++) {  // (the flag and the game's second value for it)
        volatile uint8_t *b = (volatile uint8_t *)(uintptr_t)(i ? copy + 0x10 : obj + 0xb);
        uint8_t want = (uint8_t)((*b & ~1u) | use);
        if (*b != want) *b = want;
    }
}
