// The Korok seeds, shrines and towers of Cheats > Collectible hints on the map, from the player's own game files: see
// collectibles_table.h.
//
// - Korok seeds: the hidden Koroks (Npc_HiddenKorokGround, Npc_HiddenKorokFly) of the main field's map units; each
//   sets its own bool flag MainField_<actor>_<HashId> when found.
// - Shrines: the shrine markers (Icon Dungeon, MessageID DungeonNNN) of Map/MainField/Static.smubin;
//   Location_DungeonNNN (s32, not 0 once found) and Clear_DungeonNNN (bool).
// - Towers: the tower markers (Icon Tower, MessageID TowerNN); MapTower_NN (bool) is set when the tower is activated
//   (the marker's own Location_TowerNN only says it was seen). Each stands in its own area of MapTower.sbeco: a
//   region, and the regions are numbered in the order of their areas.
// - Overworld mini-bosses: Hinox/Stalnox (Enemy_Giant_*), Stone/Igneo/Frost Talus (Enemy_Golem_*) and Molduga
//   (Enemy_Sandworm) of the main field's map units; each sets its own bool flag MainField_IsDefeat_<actor>_<HashId>.
// - Treasure chests: the overworld TBox_* actors (without Lurelin's repeatable TBox_Field_Gamble) of the main field's
//   map units; each sets its own bool flag MainField_<actor>_<HashId> when opened.
// - Stables: the stable markers (Icon Hatago); the marker's SaveFlag (s32, not 0 once found).
// - Great fairies: GreatFairyBeforeRevival of the main field's map units; the LinkTagAnd that is linked to it has the
//   flag of its opening, RevivalGreatFairyN (bool).
// - Memories of the pictures: the RememberTag of the map units; the LinkTagAnd linked to it has the flag of its scene
//   played, IsPlayed_DemoNNN_0 (bool).
// - Every flag is checked in GameData/gamedata.ssarc: there, of its kind (bool_data, s32_data), with the crc32 of its
//   name as its hash (HashValue), which is how runtime/collectibles.c finds it in the game's memory.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "collectibles_table.h"
#include "rt.h"
#include "services/archive.h"
#include "services/formats.h"

uint8_t *fs_game_file(const char *path, size_t *out_n);  // runtime/services/fs.c

#define WORLD_X 10000  // the main field: x -5000..5000, z -4000..4000
#define WORLD_Z 8000

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static uint32_t crc32_str(const char *s) {
    uint32_t c = 0xffffffff;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320 & -(c & 1));
    }
    return ~c;
}

// A Yaz0 file of an archive (SARC), unpacked and malloc'd; NULL: not there
static uint8_t *pack_file(const uint8_t *pack, size_t pn, const char *name, size_t *out_n) {
    uint32_t doff, s, e;
    if (!pack || sarc_find(pack, pn, name, &doff, &s, &e) < 0 || e < s || doff + (size_t)e > pn) return NULL;
    return yaz0_unpack(pack + doff + s, e - s, out_n);
}

static uint8_t *game_file_unpacked(const char *path, size_t *out_n) {
    size_t zn = 0;
    uint8_t *z = fs_game_file(path, &zn), *d = z ? yaz0_unpack(z, zn, out_n) : NULL;
    free(z);
    return d;
}

// ---- the tower areas
static int area_at(const CollectTable *t, float x, float z) {
    if (t->eco_n < 0x10 + 4 * (size_t)t->rows || !t->rows || !t->row_h) return -1;
    int row = (int)(((double)z + WORLD_Z / 2) / t->row_h);
    row = row < 0 ? 0 : row >= (int)t->rows ? (int)t->rows - 1 : row;
    int left = (int)((double)x + WORLD_X / 2);
    left = left < 0 ? 0 : left >= WORLD_X ? WORLD_X - 1 : left;
    size_t o = 0x10 + 4 * (size_t)t->rows + 2 * (size_t)rd32(t->eco + 0x10 + 4 * row);
    for (; o + 4 <= t->eco_n; o += 4) {
        uint16_t a = rd16(t->eco + o), n = rd16(t->eco + o + 2);
        if (left < n) return a;
        left -= n;
    }
    return -1;
}

int collect_table_region(const CollectTable *t, float x, float z) {
    if (!(x >= -WORLD_X / 2 && x < WORLD_X / 2 && z >= -WORLD_Z / 2 && z < WORLD_Z / 2)) return -1;
    int a = area_at(t, x, z);
    for (int r = 0; a >= 0 && r < COLLECT_REGIONS; r++)
        if (t->area[r] == a) return r;
    return -1;
}

// ---- the flags wanted, checked against gamedata
enum { KIND_BOOL, KIND_S32 };
typedef struct { uint32_t hash; uint8_t kind, of; bool ok; char name[64]; } Want;  // (of: its CollectKind, or TOWERS)
#define TOWERS COLLECT_KINDS
typedef struct { Want *w; int n, cap; bool short_of_memory; } Wants;

static uint32_t want(Wants *ws, const char *name, int kind, int of) {
    if (ws->n == ws->cap) {
        Want *w = realloc(ws->w, sizeof *ws->w * (ws->cap ? ws->cap * 2 : 1024));
        if (!w) { ws->short_of_memory = true; return 0; }
        ws->w = w, ws->cap = ws->cap ? ws->cap * 2 : 1024;
    }
    Want *w = &ws->w[ws->n++];
    snprintf(w->name, sizeof w->name, "%s", name);
    w->hash = crc32_str(name), w->kind = (uint8_t)kind, w->of = (uint8_t)of, w->ok = false;
    return w->hash;
}

static int want_cmp(const void *a, const void *b) {
    uint32_t x = ((const Want *)a)->hash, y = ((const Want *)b)->hash;
    return x < y ? -1 : x > y;
}

// Each wanted flag found in gamedata, of its kind and with its name's crc32 as its hash. One that isn't (logged) takes
// its CollectKind out of have; false: a tower's, or gamedata can't be read
static bool wants_check(Wants *ws, const uint8_t *boot, size_t bn, bool have[COLLECT_KINDS]) {
    if (ws->short_of_memory) { LOG("[collect] out of memory\n"); return false; }
    size_t gn = 0;
    uint8_t *g = pack_file(boot, bn, "GameData/gamedata.ssarc", &gn);
    int files = g ? sarc_count(g, gn) : -1;
    if (files <= 0) { LOG("[collect] no GameData/gamedata.ssarc in Pack/Bootup.pack\n"); free(g); return false; }
    qsort(ws->w, ws->n, sizeof *ws->w, want_cmp);
    for (int i = 0; i < files; i++) {
        const char *name; const uint8_t *data; size_t size;
        Byml b;
        if (!sarc_node(g, gn, i, &name, &data, &size) || !byml_open(&b, data, size)) continue;
        for (uint32_t k = 0; k < byml_count(&b, b.root); k++) {  // (bool_data: [...], s32_data: [...], ...)
            uint8_t ty; uint32_t list; const char *kind_name;
            if (!byml_at(&b, b.root, k, &ty, &list, &kind_name) || ty != BYML_ARRAY || !kind_name) continue;
            int kind = !strcmp(kind_name, "bool_data") ? KIND_BOOL : !strcmp(kind_name, "s32_data") ? KIND_S32 : -1;
            if (kind < 0) continue;
            for (uint32_t e = 0; e < byml_count(&b, list); e++) {
                uint32_t entry;
                if (!byml_at(&b, list, e, &ty, &entry, NULL) || ty != BYML_DICT) continue;
                uint8_t ht; uint32_t hash;
                const char *data_name = byml_get_str(&b, entry, "DataName");
                if (!data_name || !byml_get(&b, entry, "HashValue", &ht, &hash)) continue;
                Want key = {.hash = hash};
                Want *w = bsearch(&key, ws->w, ws->n, sizeof *ws->w, want_cmp);
                for (; w && w > ws->w && w[-1].hash == hash; w--) {}
                for (; w && w < ws->w + ws->n && w->hash == hash; w++)
                    if (w->kind == kind && !strcmp(w->name, data_name)) w->ok = true;
            }
        }
    }
    free(g);
    int bad[COLLECT_KINDS + 1] = {0};
    for (int i = 0; i < ws->n; i++) {
        const Want *w = &ws->w[i];
        if (w->ok || (w->of < COLLECT_KINDS && !have[w->of])) continue;
        if (!bad[w->of]++)
            LOG("[collect] %s: no %s flag with the crc32 of its name in gamedata\n", w->name, w->kind == KIND_BOOL ? "bool" : "s32");
    }
    for (int k = 0; k <= COLLECT_KINDS; k++) {
        if (bad[k] > 1) LOG("[collect] (%d flags like it)\n", bad[k]);
        if (k < COLLECT_KINDS && bad[k]) have[k] = false;
    }
    return !bad[TOWERS];
}

// ---- the table
static int actor_cmp(const void *a, const void *b) {
    const CollectActor *x = a, *y = b;
    if (x->region != y->region) return x->region - y->region;
    if (x->x != y->x) return x->x < y->x ? -1 : 1;
    if (x->z != y->z) return x->z < y->z ? -1 : 1;
    return x->flag < y->flag ? -1 : x->flag > y->flag;
}
static int shrine_cmp(const void *a, const void *b) {
    const CollectShrine *x = a, *y = b;
    if (x->region != y->region) return x->region - y->region;
    if (x->x != y->x) return x->x < y->x ? -1 : 1;
    if (x->z != y->z) return x->z < y->z ? -1 : 1;
    return x->found < y->found ? -1 : x->found > y->found;
}

static bool is_korok(const char *actor) {
    return !strcmp(actor, "Npc_HiddenKorokGround") || !strcmp(actor, "Npc_HiddenKorokFly");
}
static bool is_miniboss(const char *actor) {
    static const char *const actors[] = {
        "Enemy_Giant_Junior", "Enemy_Giant_Middle", "Enemy_Giant_Senior",
        "Enemy_Giant_Bone", "Enemy_Giant_Bone_AllDay",
        "Enemy_Golem_Junior", "Enemy_Golem_Middle", "Enemy_Golem_Senior",
        "Enemy_Golem_Fire", "Enemy_Golem_Ice", "Enemy_Sandworm",
    };
    for (int i = 0; i < (int)(sizeof actors / sizeof *actors); i++)
        if (!strcmp(actor, actors[i])) return true;
    return false;
}

static int stable_cmp(const void *a, const void *b) {
    const CollectStable *x = a, *y = b;
    if (x->region != y->region) return x->region - y->region;
    if (x->x != y->x) return x->x < y->x ? -1 : 1;
    return x->z < y->z ? -1 : x->z > y->z;
}

static bool is_chest(const char *actor) {
    return !strncmp(actor, "TBox_", 5) && strcmp(actor, "TBox_Field_Gamble") != 0;
}

// The region of a Korok, shrine, mini-boss, chest or tower at x, z; -1 (logged): none
static int region_of(const CollectTable *t, const char *what, float x, float z) {
    int r = collect_table_region(t, x, z);
    if (r < 0) LOG("[collect] %s at %.0f %.0f: in no tower region\n", what, x, z);
    return r;
}

// The kinds placed in the main field's map units: which actors, their flags' names, and how many there are
typedef struct {
    CollectKind kind;
    bool (*is)(const char *actor);
    const char *flag, *what;  // flag: of the actor's name and HashId; or, with target, the start of the link tag's
    const char *target;       // (not NULL: is() is the link tag, and the place is this actor's, linked to it)
    int total, n;
    CollectActor *found;      // room for total + SPARE
} UnitKind;
#define SPARE 64

// A link tag of a flag of u's (another: true, nothing done): the place of the target linked to it, in the same file
static bool unit_link(const CollectTable *t, Wants *ws, UnitKind *u, const Byml *b, uint32_t objs, uint32_t o) {
    uint8_t ty;
    uint32_t params, links;
    if (!byml_get(b, o, "!Parameters", &ty, &params) || ty != BYML_DICT) return true;
    const char *flag = byml_get_str(b, params, "SaveFlag");
    if (!flag || strncmp(flag, u->flag, strlen(u->flag))) return true;
    if (!byml_get(b, o, "LinksToObj", &ty, &links) || ty != BYML_ARRAY) return true;
    for (uint32_t i = 0; i < byml_count(b, links); i++) {
        uint32_t l, dest, id, pos, q;
        float x, z;
        if (!byml_at(b, links, i, &ty, &l, NULL) || ty != BYML_DICT || !byml_get(b, l, "DestUnitHashId", &ty, &dest)) continue;
        for (uint32_t k = 0; k < byml_count(b, objs); k++) {
            if (!byml_at(b, objs, k, &ty, &q, NULL) || ty != BYML_DICT || !byml_get(b, q, "HashId", &ty, &id) || id != dest) continue;
            const char *actor = byml_get_str(b, q, "UnitConfigName");
            if (!actor || strcmp(actor, u->target)) break;
            if (!byml_get(b, q, "Translate", &ty, &pos) || ty != BYML_ARRAY || !byml_at_float(b, pos, 0, &x) || !byml_at_float(b, pos, 2, &z))
                return false;
            int r = region_of(t, flag, x, z);
            if (r < 0) return false;
            if (u->n == u->total + SPARE) return false;
            u->found[u->n++] = (CollectActor){(uint8_t)r, want(ws, flag, KIND_BOOL, u->kind), x, z};
            break;
        }
    }
    return true;
}

static bool is_link_tag(const char *actor) { return !strcmp(actor, "LinkTagAnd"); }

static bool unit_actor(const CollectTable *t, Wants *ws, UnitKind *u, const Byml *b, uint32_t o, const char *actor) {
    uint32_t id, pos;
    uint8_t it, pt;
    float x, z;
    if (!byml_get(b, o, "HashId", &it, &id) || (it != BYML_UINT && it != BYML_INT) ||
        !byml_get(b, o, "Translate", &pt, &pos) || pt != BYML_ARRAY || !byml_at_float(b, pos, 0, &x) ||
        !byml_at_float(b, pos, 2, &z)) {
        LOG("[collect] %s without its HashId or place\n", actor);
        return false;
    }
    char name[64];
    snprintf(name, sizeof name, u->flag, actor, id);
    int r = region_of(t, name, x, z);
    if (r < 0) return false;
    if (u->n == u->total + SPARE) { LOG("[collect] more than %d %s in the map units\n", u->n, u->what); return false; }
    u->found[u->n++] = (CollectActor){(uint8_t)r, want(ws, name, KIND_BOOL, u->kind), x, z};
    return true;
}

// The actors of the kinds in a map unit file (none when it isn't there), their flags wanted. One that doesn't read as
// expected (logged) takes its kind out of t->have. The main field's Static units, which hold nearly all of them, aren't
// loose files of the RomFS: they are in Pack/TitleBG.pack (title_bg), where the game reads them. Read loose only, 7 of
// the 900 Koroks were found and the hints were off for everyone (#1248, #1292).
static void unit_actors(CollectTable *t, Wants *ws, const uint8_t *title_bg, size_t tn, const char *path, UnitKind *kinds,
                        int nkinds) {
    size_t dn = 0;
    uint8_t *d = game_file_unpacked(path, &dn);
    if (!d && title_bg) d = pack_file(title_bg, tn, path, &dn);
    Byml b;
    uint8_t ty; uint32_t objs;
    if (byml_open(&b, d, dn) && byml_get(&b, b.root, "Objs", &ty, &objs) && ty == BYML_ARRAY)
        for (uint32_t i = 0; i < byml_count(&b, objs); i++) {
            uint32_t o;
            if (!byml_at(&b, objs, i, &ty, &o, NULL) || ty != BYML_DICT) continue;
            const char *actor = byml_get_str(&b, o, "UnitConfigName");
            for (int k = 0; actor && k < nkinds; k++)
                if (t->have[kinds[k].kind] && kinds[k].is(actor) &&
                    !(kinds[k].target ? unit_link(t, ws, &kinds[k], &b, objs, o) : unit_actor(t, ws, &kinds[k], &b, o, actor)))
                    t->have[kinds[k].kind] = false;
        }
    free(d);
}

// The towers' markers (pass 0: their areas and labels), the shrines' or the stables' (passes 1, 2: their flags wanted)
static bool markers(CollectTable *t, Wants *ws, const Byml *b, uint32_t list, int pass, char tower_msg[][16], int *count) {
    for (uint32_t i = 0; i < byml_count(b, list); i++) {
        uint8_t ty; uint32_t m, pos;
        float x, z;
        if (!byml_at(b, list, i, &ty, &m, NULL) || ty != BYML_DICT) continue;
        const char *icon = byml_get_str(b, m, "Icon"), *msg = byml_get_str(b, m, "MessageID");
        if (!icon || !msg || strcmp(icon, pass == 2 ? "Hatago" : pass ? "Dungeon" : "Tower")) continue;
        if (!byml_get(b, m, "Translate", &ty, &pos) || ty != BYML_DICT || !byml_get_float(b, pos, "X", &x) ||
            !byml_get_float(b, pos, "Z", &z)) {
            LOG("[collect] %s: a marker without its place\n", msg);
            return false;
        }
        char name[64];
        if (!pass) {  // (TowerNN, alone in its area)
            int a = area_at(t, x, z), k = 0;
            while (k < *count && t->area[k] != a) k++;
            if (a < 0 || k < *count || *count == COLLECT_REGIONS || strncmp(msg, "Tower", 5) || strlen(msg) >= 16 ||
                !msg[5] || strspn(msg + 5, "0123456789") != strlen(msg + 5)) {
                LOG("[collect] tower marker %s: towers named TowerNN, each in an area of its own, expected\n", msg);
                return false;
            }
            t->area[*count] = (uint16_t)a, t->tower_x[*count] = x, t->tower_z[*count] = z;
            snprintf(tower_msg[(*count)++], 16, "%s", msg);
            continue;
        }
        int r = region_of(t, msg, x, z);
        if (r < 0) return false;
        if (pass == 2) {
            if (*count == COLLECT_STABLES) { LOG("[collect] more than %d stable markers\n", COLLECT_STABLES); return false; }
            const char *flag = byml_get_str(b, m, "SaveFlag");  // (one's isn't Location_<MessageID>)
            if (!flag) { LOG("[collect] %s: a marker without its flag\n", msg); return false; }
            CollectStable *st = &t->stable[(*count)++];
            st->region = (uint8_t)r, st->x = x, st->z = z, st->found = want(ws, flag, KIND_S32, COLLECT_STABLE);
            snprintf(st->msg, sizeof st->msg, "%s", msg);
            continue;
        }
        if (*count == COLLECT_SHRINES) { LOG("[collect] more than %d shrine markers\n", COLLECT_SHRINES); return false; }
        CollectShrine *sh = &t->shrine[(*count)++];
        sh->region = (uint8_t)r, sh->x = x, sh->z = z;
        snprintf(sh->msg, sizeof sh->msg, "%s", msg);
        if (!byml_get_float(b, pos, "Y", &sh->y)) sh->y = 0;
        snprintf(name, sizeof name, "Location_%s", msg);
        sh->found = want(ws, name, KIND_S32, COLLECT_SHRINE);
        snprintf(name, sizeof name, "Clear_%s", msg);
        sh->cleared = want(ws, name, KIND_BOOL, COLLECT_SHRINE);
    }
    return true;
}

static bool build(CollectTable *t, Wants *ws, const uint8_t *boot, size_t bn) {
    // The tower areas, and the markers: the towers first (their areas number the regions), then the shrines
    t->eco = pack_file(boot, bn, "Ecosystem/MapTower.sbeco", &t->eco_n);
    if (!t->eco || t->eco_n < 0x10 || rd32(t->eco) != 0x00112233) {
        LOG("[collect] no tower areas (Ecosystem/MapTower.sbeco) in Pack/Bootup.pack\n");
        return false;
    }
    t->rows = rd32(t->eco + 4), t->row_h = rd32(t->eco + 8);
    size_t sn = 0;
    uint8_t *s = pack_file(boot, bn, "Map/MainField/Static.smubin", &sn);
    Byml b;
    uint8_t ty; uint32_t list;
    if (!byml_open(&b, s, sn) || !byml_get(&b, b.root, "LocationMarker", &ty, &list) || ty != BYML_ARRAY) {
        LOG("[collect] no map markers (Map/MainField/Static.smubin) in Pack/Bootup.pack\n");
        free(s);
        return false;
    }
    char tower_msg[COLLECT_REGIONS][16];
    int towers = 0, shrines = 0, stables = 0;
    bool ok = markers(t, ws, &b, list, 0, tower_msg, &towers);
    if (ok && towers != COLLECT_REGIONS)
        LOG("[collect] %d tower markers, %d expected\n", towers, COLLECT_REGIONS), ok = false;
    if (ok)  // (the regions in the order of their areas, the towers' labels with them)
        for (int i = 1; i < COLLECT_REGIONS; i++)
            for (int k = i; k > 0 && t->area[k - 1] > t->area[k]; k--) {
                uint16_t a = t->area[k];
                char m[16];
                float x = t->tower_x[k], z = t->tower_z[k];
                t->area[k] = t->area[k - 1], t->area[k - 1] = a;
                t->tower_x[k] = t->tower_x[k - 1], t->tower_x[k - 1] = x, t->tower_z[k] = t->tower_z[k - 1], t->tower_z[k - 1] = z;
                memcpy(m, tower_msg[k], 16), memcpy(tower_msg[k], tower_msg[k - 1], 16), memcpy(tower_msg[k - 1], m, 16);
            }
    t->have[COLLECT_SHRINE] = ok && markers(t, ws, &b, list, 1, NULL, &shrines);
    t->have[COLLECT_STABLE] = ok && markers(t, ws, &b, list, 2, NULL, &stables);
    free(s);
    if (!ok) return false;
    if (t->have[COLLECT_SHRINE] && shrines != COLLECT_SHRINES)
        LOG("[collect] %d shrine markers, %d expected\n", shrines, COLLECT_SHRINES), t->have[COLLECT_SHRINE] = false;
    if (t->have[COLLECT_STABLE] && stables != COLLECT_STABLES)
        LOG("[collect] %d stable markers, %d expected\n", stables, COLLECT_STABLES), t->have[COLLECT_STABLE] = false;
    for (int r = 0; r < COLLECT_REGIONS; r++) {
        char name[64];
        memcpy(t->tower_msg[r], tower_msg[r], 16);
        snprintf(name, sizeof name, "MapTower_%s", tower_msg[r] + 5);
        t->tower[r] = want(ws, name, KIND_BOOL, TOWERS);
    }
    t->koroks_found = want(ws, "HiddenKorok_Number", KIND_S32, COLLECT_KOROK);

    // The actors of each map unit (A-1 .. J-8), each once
    UnitKind kinds[] = {
        {COLLECT_KOROK, is_korok, "MainField_%s_%u", "hidden Koroks", NULL, COLLECT_KOROKS, 0, NULL},
        {COLLECT_BOSS, is_miniboss, "MainField_IsDefeat_%s_%u", "mini-bosses", NULL, COLLECT_BOSSES, 0, NULL},
        {COLLECT_CHEST, is_chest, "MainField_%s_%u", "treasure chests", NULL, COLLECT_CHESTS, 0, NULL},
        {COLLECT_FAIRY, is_link_tag, "RevivalGreatFairy", "great fairies", "GreatFairyBeforeRevival", COLLECT_FAIRIES, 0, NULL},
        {COLLECT_MEMORY, is_link_tag, "IsPlayed_Demo", "memories", "RememberTag", COLLECT_MEMORIES, 0, NULL},
    };
    enum { NKINDS = sizeof kinds / sizeof *kinds };
    CollectActor *const out[NKINDS] = {t->korok, t->boss, t->chest, t->fairy, t->memory};
    for (int k = 0; k < NKINDS; k++)
        t->have[kinds[k].kind] = (kinds[k].found = malloc(sizeof(CollectActor) * (kinds[k].total + SPARE))) != NULL;
    size_t tn = 0;
    uint8_t *title_bg = fs_game_file("Pack/TitleBG.pack", &tn);
    for (char col = 'A'; col <= 'J'; col++)
        for (int row = 1; row <= 8; row++)
            for (int dynamic = 0; dynamic < 2; dynamic++) {
                char path[64];
                snprintf(path, sizeof path, "Map/MainField/%c-%d/%c-%d_%s.smubin", col, row, col, row,
                         dynamic ? "Dynamic" : "Static");
                unit_actors(t, ws, title_bg, tn, path, kinds, NKINDS);
            }
    free(title_bg);
    for (int k = 0; k < NKINDS; k++) {
        UnitKind *u = &kinds[k];
        bool *have = &t->have[u->kind];
        if (*have) {
            qsort(u->found, u->n, sizeof *u->found, actor_cmp);
            int w = 0;
            for (int i = 0; i < u->n; i++) {
                bool seen = false;
                for (int j = 0; j < w && !seen; j++) seen = u->found[j].flag == u->found[i].flag;
                if (!seen) u->found[w++] = u->found[i];
            }
            if (w == u->total) memcpy(out[k], u->found, sizeof *u->found * w);
            else LOG("[collect] %d %s in the map units, %d expected\n", w, u->what, u->total), *have = false;
        }
        free(u->found);
    }
    qsort(t->shrine, COLLECT_SHRINES, sizeof *t->shrine, shrine_cmp);
    qsort(t->stable, COLLECT_STABLES, sizeof *t->stable, stable_cmp);
    if (!wants_check(ws, boot, bn, t->have)) return false;
    for (int k = 0; k < COLLECT_KINDS; k++)
        if (t->have[k]) return true;
    return false;
}

bool collect_table_build(CollectTable *t) {
    memset(t, 0, sizeof *t);
    size_t bn = 0;
    uint8_t *boot = fs_game_file("Pack/Bootup.pack", &bn);
    if (!boot) { LOG("[collect] no Pack/Bootup.pack in the game files\n"); return false; }
    Wants ws = {0};
    bool ok = build(t, &ws, boot, bn);
    free(boot);
    free(ws.w);
    if (!ok) free(t->eco), t->eco = NULL, t->eco_n = 0;
    return ok;
}

// ---- the regions' names
typedef struct { const CollectTable *t; CollectNames *names; int found; } Names;

// A name as the map breaks it to fit, on one line: a space for the break, except after a CJK letter (from U+2E80: 3
// bytes, the first from 0xe2 on)
static void one_line(char out[64], const char *text) {
    char *o = out, *end = out + 63;
    const char *last = NULL;
    for (const char *p = text; *p && o < end; p++) {
        if (*p == '\n') {
            if (o > out && !(last && (uint8_t)*last >= 0xe2 && !((uint8_t)*last == 0xe2 && (uint8_t)last[1] < 0xba))) *o++ = ' ';
            continue;
        }
        if (((uint8_t)*p & 0xc0) != 0x80) last = p;
        *o++ = *p;
    }
    *o = 0;
}

static bool label_is(const char *msg, const char *label, size_t len) { return strlen(msg) == len && !memcmp(msg, label, len); }

static void name_of(void *ctx, const char *label, size_t len, const char *text) {
    Names *n = ctx;
    for (int r = 0; r < COLLECT_REGIONS; r++) {
        if (!label_is(n->t->tower_msg[r], label, len)) continue;
        char *name = n->names->region[r];
        one_line(name, text);
        // "Lake Tower" -> "Lake"; "Torre del lago" -> "Lago" (other languages build the name in too many ways:
        // Hebra-Turm, Turm der Ebene; there it stays the tower's)
        size_t l = strlen(name);
        static const char *const pre[] = {"Torre de las ", "Torre de la ", "Torre del ", "Torre de "};
        if (l > 6 && !strcmp(name + l - 6, " Tower")) name[l - 6] = 0;
        else
            for (int k = 0; k < 4; k++)
                if (!strncmp(name, pre[k], strlen(pre[k]))) {
                    memmove(name, name + strlen(pre[k]), l - strlen(pre[k]) + 1);
                    if (name[0] >= 'a' && name[0] <= 'z') name[0] -= 'a' - 'A';
                    break;
                }
        n->found++;
    }
    for (int i = 0; i < COLLECT_SHRINES; i++)
        if (label_is(n->t->shrine[i].msg, label, len)) one_line(n->names->shrine[i], text);
    for (int i = 0; i < COLLECT_STABLES; i++)
        if (label_is(n->t->stable[i].msg, label, len)) one_line(n->names->stable[i], text);
}

bool collect_table_names(const CollectTable *t, const char *folder, CollectNames *names) {
    char path[64], inner[64];
    snprintf(path, sizeof path, "Pack/Bootup_%s.pack", folder);
    snprintf(inner, sizeof inner, "Message/Msg_%s.product.ssarc", folder);
    size_t pn = 0, mn = 0, ln = 0;
    uint8_t *pack = fs_game_file(path, &pn), *msg = pack_file(pack, pn, inner, &mn), *lm = NULL;
    free(pack);
    uint32_t doff, s, e;
    if (msg && sarc_find(msg, mn, "StaticMsg/LocationMarker.msbt", &doff, &s, &e) >= 0 && e >= s && doff + (size_t)e <= mn)
        lm = msg + doff + s, ln = e - s;
    memset(names, 0, sizeof *names);
    Names n = {t, names, 0};
    if (lm) msbt_each(lm, ln, name_of, &n);
    free(msg);
    if (n.found < COLLECT_REGIONS) LOG("[collect] %d of the towers' names in %s\n", n.found, path);
    return n.found >= COLLECT_REGIONS;
}
