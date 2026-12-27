// Where the player is (game_place.h). game_place_on_read keeps the last stage the game loaded; game_place_text turns it
// and Link's position into text.
//
// The places and their names are the game's own, read from the player's game files the first time they are needed (as
// Cheats > Collectible hints does: runtime/collectibles_table.c), so nothing of them is in the build. Until 0.7.0 they
// were a table make wrote from extracted/ when it was there: the release builds have no game files, so they had no
// names and only English (#1328). From Pack/Bootup.pack: the map's labels (Map/MainField/Location.smubin), the places
// with an icon and the small landmarks (LocationMarker, LocationPointer in Map/MainField/Static.smubin) and the tower
// areas (Ecosystem/MapTower.sbeco); from the text language's Pack/Bootup_<language>.pack: their names
// (StaticMsg/LocationMarker.msbt). tools/gen_place_table.py reads the same, to compare.
#include "game_place.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "rt.h"
#include "services/archive.h"
#include "services/formats.h"

uint8_t *fs_game_file(const char *path, size_t *out_n);  // runtime/services/fs.c

#define COUNT(a) (sizeof(a) / sizeof *(a))

// Each language's text the game has no message for: main menu, exploring, inside a shrine, Divine Beast, inside, and a
// shrine with no name of its own (Discord refuses a line of one character: 試練の祠, not 祠)
static const struct { const char *folder, *text[6]; } k_lang[] = {
    {"USen", {"In the main menu", "Exploring", "Inside a shrine", "Divine Beast", "Interior", "Shrine"}},
    {"EUen", {"In the main menu", "Exploring", "Inside a shrine", "Divine Beast", "Interior", "Shrine"}},
    {"USes", {"En el menú principal", "Explorando", "Interior de santuario", "Bestia Divina", "Interior", "Santuario"}},
    {"EUes", {"En el menú principal", "Explorando", "Interior de santuario", "Bestia Divina", "Interior", "Santuario"}},
    {"USfr", {"Au menu principal", "Exploration", "Dans un sanctuaire", "Créature divine", "Intérieur", "Sanctuaire"}},
    {"EUfr", {"Au menu principal", "Exploration", "Dans un sanctuaire", "Créature divine", "Intérieur", "Sanctuaire"}},
    {"EUde", {"Im Hauptmenü", "Auf Erkundung", "In einem Schrein", "Titan", "Innenraum", "Schrein"}},
    {"EUit", {"Nel menu principale", "In esplorazione", "In un sacrario", "Colosso sacro", "Interno", "Sacrario"}},
    {"EUnl", {"In het hoofdmenu", "Op verkenning", "In een tempel", "Goddelijk beest", "Interieur", "Tempel"}},
    {"EUru", {"В главном меню", "Исследует мир", "В святилище", "Чудище", "Внутри", "Святилище"}},
    {"USpt", {"No menu principal", "Explorando", "Em um santuário", "Fera Divina", "Interior", "Santuário"}},
    {"JPja", {"メインメニュー", "探索中", "祠の中", "神獣", "屋内", "試練の祠"}},
    {"KRko", {"메인 메뉴", "탐험 중", "사당 내부", "신수", "실내", "사당"}},
    {"CNzh", {"主菜单", "探索中", "神庙内", "神兽", "室内", "神庙"}},
    {"TWzh", {"主選單", "探索中", "神廟內", "神獸", "室內", "神廟"}},
    {"THth", {"เมนูหลัก", "กำลังสำรวจ", "ภายในเทวสถาน", "อสูรเทพ", "ภายใน", "เทวสถาน"}},
};
enum { T_MENU, T_EXPLORING, T_SHRINE, T_BEAST, T_INTERIOR, T_A_SHRINE };

// How far from its point a name holds, by kind. The closest name relative to its radius wins, so a village's wide
// radius beats a hill's next to it, and a stable's short one only holds at the stable.
static const struct { const char *icon; float radius; bool town; } k_marker[] = {
    {"Village", 320, true}, {"Castle", 420, true}, {"Hatago", 130, false},
    {"CheckPoint", 170, false}, {"Labo", 90, false}, {"StartPoint", 120, false},
};
#define POINTER_RADIUS 90
#define LABEL_REGION_TYPE 6  // (Eldin, Hebra...: the region line already says it)
#define REGIONS 15
#define WORLD_X 10000  // x -5000..5000, z -4000..4000
#define WORLD_Z 8000

// The interiors, by pack: Dungeon000..136 (the add-on content's 120.. have no name in the game's message files), the
// four Divine Beasts, the Final Trial
enum { SHRINES = 137, BEAST0 = SHRINES, TRIAL = BEAST0 + 4, INTERIORS };
static const char *const k_beast[4] = {"RemainsWater", "RemainsFire", "RemainsWind", "RemainsElectric"};

typedef struct { float x, z, radius; bool town; char msg[24]; const char *name; } Place;

static Place *places;
static int nplaces;
static uint8_t *eco;  // (MapTower.sbeco, unpacked)
static size_t eco_n;
static uint16_t region_area[REGIONS];
static char region_msg[REGIONS][16];
static const char *region_name[REGIONS], *interior_name[INTERIORS];
static int built;  // build()'s
static int lang, names_lang = -1;  // an index of k_lang; the one the names are in

enum { STAGE_TITLE = -2, STAGE_FIELD = -1 };  // or an interior's index
static atomic_int stage = STAGE_TITLE;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

// A Yaz0 file of an archive (SARC), unpacked and malloc'd; NULL: not there
static uint8_t *pack_file(const uint8_t *pack, size_t pn, const char *name, size_t *out_n) {
    uint32_t doff, s, e;
    if (!pack || sarc_find(pack, pn, name, &doff, &s, &e) < 0 || e < s || doff + (size_t)e > pn) return NULL;
    return yaz0_unpack(pack + doff + s, e - s, out_n);
}

// The tower area at (x, z): a row of runs (u16 area, u16 length) per row_h units of z, offsets to them in u16s
static int area_at(float x, float z) {
    if (!eco || eco_n < 0x10) return -1;
    uint32_t rows = rd32(eco + 4), row_h = rd32(eco + 8);
    if (!rows || !row_h || eco_n < 0x10 + 4 * (size_t)rows) return -1;
    int row = (int)((z + WORLD_Z / 2) / (float)row_h);
    row = row < 0 ? 0 : row >= (int)rows ? (int)rows - 1 : row;
    size_t o = 0x10 + 4 * (size_t)rows + 2 * (size_t)rd32(eco + 0x10 + 4 * row);
    int left = (int)(x + WORLD_X / 2);
    left = left < 0 ? 0 : left >= WORLD_X ? WORLD_X - 1 : left;
    for (; o + 4 <= eco_n; o += 4) {
        int n = rd16(eco + o + 2);
        if (left < n) return rd16(eco + o);
        left -= n;
    }
    return -1;
}

static bool add_place(float x, float z, float radius, bool town, const char *msg) {
    if (!msg || strlen(msg) >= sizeof places->msg) return true;
    Place *p = realloc(places, sizeof *places * (nplaces + 1));
    if (!p) return false;
    places = p;
    p += nplaces++;
    p->x = x, p->z = z, p->radius = radius, p->town = town, p->name = NULL;
    snprintf(p->msg, sizeof p->msg, "%s", msg);
    return true;
}

static bool xz(const Byml *b, uint32_t m, float *x, float *z) {
    uint8_t ty;
    uint32_t pos;
    return byml_get(b, m, "Translate", &ty, &pos) && ty == BYML_DICT && byml_get_float(b, pos, "X", x) &&
           byml_get_float(b, pos, "Z", z);
}

// 1 read, 0 no game files yet, -1 they lack the places
static int build(void) {
    size_t bn = 0, sn = 0, ln = 0;
    uint8_t *boot = fs_game_file("Pack/Bootup.pack", &bn);
    if (!boot) return 0;
    eco = pack_file(boot, bn, "Ecosystem/MapTower.sbeco", &eco_n);
    uint8_t *s = pack_file(boot, bn, "Map/MainField/Static.smubin", &sn), *l = pack_file(boot, bn, "Map/MainField/Location.smubin", &ln);
    free(boot);
    Byml b;
    uint8_t ty;
    uint32_t list, m;
    int towers = 0;
    bool ok = eco && eco_n >= 0x10 && rd32(eco) == 0x00112233 && byml_open(&b, s, sn);
    if (ok && byml_get(&b, b.root, "LocationMarker", &ty, &list) && ty == BYML_ARRAY)
        for (uint32_t i = 0; ok && i < byml_count(&b, list); i++) {
            float x, z;
            if (!byml_at(&b, list, i, &ty, &m, NULL) || ty != BYML_DICT || !xz(&b, m, &x, &z)) continue;
            const char *icon = byml_get_str(&b, m, "Icon"), *msg = byml_get_str(&b, m, "MessageID");
            if (!icon || !msg) continue;
            if (!strcmp(icon, "Tower")) {  // (each tower names its area: a region)
                int a = area_at(x, z), k = 0;
                while (k < towers && region_area[k] != a) k++;
                if (a >= 0 && k == towers && towers < REGIONS && strlen(msg) < 16) {
                    region_area[towers] = (uint16_t)a;
                    snprintf(region_msg[towers++], 16, "%s", msg);
                }
                continue;
            }
            for (size_t k = 0; k < COUNT(k_marker); k++)
                if (!strcmp(icon, k_marker[k].icon)) ok = add_place(x, z, k_marker[k].radius, k_marker[k].town, msg);
        }
    if (ok && byml_get(&b, b.root, "LocationPointer", &ty, &list) && ty == BYML_ARRAY)
        for (uint32_t i = 0; ok && i < byml_count(&b, list); i++) {
            float x, z;
            if (byml_at(&b, list, i, &ty, &m, NULL) && ty == BYML_DICT && xz(&b, m, &x, &z))
                ok = add_place(x, z, POINTER_RADIUS, false, byml_get_str(&b, m, "MessageID"));
        }
    Byml lb;
    if (ok && byml_open(&lb, l, ln))  // (the map's labels: an array)
        for (uint32_t i = 0; ok && i < byml_count(&lb, lb.root); i++) {
            float x, z;
            if (!byml_at(&lb, lb.root, i, &ty, &m, NULL) || ty != BYML_DICT || !xz(&lb, m, &x, &z)) continue;
            int level = byml_get_int(&lb, m, "ShowLevel", 0);
            float r = level == 2 ? 750 : level == 4 ? 380 : level == 8 ? 210 : 0;  // (the map's biggest labels are 2)
            if (r && byml_get_int(&lb, m, "Type", -1) != LABEL_REGION_TYPE)
                ok = add_place(x, z, r, false, byml_get_str(&lb, m, "MessageID"));
        }
    free(s);
    free(l);
    if (!ok || towers != REGIONS || !nplaces) {
        LOG("[place] the place names weren't found in Pack/Bootup.pack (%d places, %d of %d towers): Discord says "
            "\"Exploring\" only\n", nplaces, towers, REGIONS);
        return -1;
    }
    return 1;
}

// ---- the names, in the text language
// A message as one line: a long name is broken to fit the map, a space then, except after a CJK letter (U+2E80 on)
static char *one_line(const char *text) {
    size_t n = strlen(text);
    char *o = malloc(n + 1), *w = o;
    const char *last = NULL;
    if (!o) return NULL;
    for (const char *p = text; *p; p++) {
        if (*p == '\n') {
            if (w > o && !(last && (uint8_t)*last >= 0xe2 && !((uint8_t)*last == 0xe2 && (uint8_t)last[1] < 0xba))) *w++ = ' ';
            continue;
        }
        if (((uint8_t)*p & 0xc0) != 0x80) last = p;
        *w++ = *p;
    }
    *w = 0;
    return o;
}

typedef struct { char **label, **text; int n, cap; } Msgs;

static void msg_add(void *ctx, const char *label, size_t len, const char *text) {
    Msgs *m = ctx;
    if (m->n == m->cap) {
        int cap = m->cap ? m->cap * 2 : 1024;
        char **l = realloc(m->label, sizeof *l * cap), **t = l ? realloc(m->text, sizeof *t * cap) : NULL;
        if (l) m->label = l;
        if (!t) return;
        m->text = t, m->cap = cap;
    }
    char *lb = malloc(len + 1), *tx = one_line(text);
    if (!lb || !tx) { free(lb); free(tx); return; }
    memcpy(lb, label, len), lb[len] = 0;
    m->label[m->n] = lb, m->text[m->n++] = tx;
}

static const char *msg_find(const Msgs *m, const char *label) {
    for (int i = 0; i < m->n; i++)
        if (!strcmp(m->label[i], label)) return m->text[i];
    return NULL;
}

static char *names_pool;  // every name of the language, one after the other
static size_t pool_n, pool_cap;

static const char *pool_add(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    if (n < 3) return NULL;  // (Discord refuses a line of one character)
    if (pool_n + n > pool_cap) return NULL;
    memcpy(names_pool + pool_n, s, n);
    pool_n += n;
    return names_pool + pool_n - n;
}

static void load_names(void) {
    names_lang = lang;
    const char *folder = k_lang[lang].folder;
    char path[64], inner[64];
    snprintf(path, sizeof path, "Pack/Bootup_%s.pack", folder);
    snprintf(inner, sizeof inner, "Message/Msg_%s.product.ssarc", folder);
    size_t pn = 0, mn = 0;
    uint8_t *pack = fs_game_file(path, &pn), *msg = pack_file(pack, pn, inner, &mn);
    free(pack);
    uint32_t doff, s, e;
    Msgs m = {0};
    if (msg && sarc_find(msg, mn, "StaticMsg/LocationMarker.msbt", &doff, &s, &e) >= 0 && e >= s && doff + (size_t)e <= mn)
        msbt_each(msg + doff + s, e - s, msg_add, &m);
    free(msg);

    // (the pool can't grow while names point into it: sized for every message once, with room)
    size_t need = 64;
    for (int i = 0; i < m.n; i++) need += strlen(m.text[i]) + 1;
    free(names_pool);
    pool_cap = need * 2, pool_n = 0;
    names_pool = malloc(pool_cap);
    if (!names_pool) pool_cap = 0;
    for (int i = 0; i < nplaces; i++) places[i].name = pool_add(msg_find(&m, places[i].msg));
    for (int r = 0; r < REGIONS; r++) {
        // "Lake Tower" -> "Lake"; "Torre del lago" -> "Lago" (other languages build the name in too many ways:
        // Hebra-Turm, Turm der Ebene; there it stays the tower's)
        const char *t = msg_find(&m, region_msg[r]);
        char n[96] = "";
        if (t) snprintf(n, sizeof n, "%s", t);
        size_t l = strlen(n);
        static const char *const pre[] = {"Torre de las ", "Torre de la ", "Torre del ", "Torre de "};
        if (l > 6 && !strcmp(n + l - 6, " Tower")) n[l - 6] = 0;
        else
            for (size_t k = 0; k < COUNT(pre); k++)
                if (!strncmp(n, pre[k], strlen(pre[k]))) {
                    memmove(n, n + strlen(pre[k]), l - strlen(pre[k]) + 1);
                    if (n[0] >= 'a' && n[0] <= 'z') n[0] -= 'a' - 'A';
                    break;
                }
        region_name[r] = pool_add(t ? n : NULL);
    }
    for (int k = 0; k < INTERIORS; k++) {
        char label[24];
        const char *t = NULL;
        if (k < 120) snprintf(label, sizeof label, "Dungeon%03d", k), t = msg_find(&m, label);
        else if (k < SHRINES) t = k_lang[lang].text[T_A_SHRINE];
        else if (k < TRIAL) {
            t = msg_find(&m, k_beast[k - BEAST0]);
            // "Bestia divina Vah Ruta" -> "Vah Ruta": the second line already says what it is
            const char *word = k_lang[lang].text[T_BEAST];
            size_t wl = strlen(word);
            if (t && !strncasecmp(t, word, wl) && t[wl] == ' ') t += wl + 1;
        } else t = msg_find(&m, "FinalTrial");
        interior_name[k] = pool_add(t);
    }
    int named = 0;
    for (int i = 0; i < nplaces; i++) named += places[i].name != NULL;
    LOG("[place] %d of %d place names in %s\n", named, nplaces, path);
    for (int i = 0; i < m.n; i++) free(m.label[i]), free(m.text[i]);
    free(m.label);
    free(m.text);
}

// Built and named in the language; false: no game files yet (or they lack the places)
static bool ready(void) {
    if (!built && (built = build()) != 1) {  // (0: no game files open yet, looked for again next time)
        free(places), places = NULL, nplaces = 0;
        free(eco), eco = NULL, eco_n = 0;
    }
    if (built != 1) return false;
    if (names_lang != lang) load_names();
    return true;
}

void game_place_set_language(const char *language) {
    if (!strcmp(language, "en")) language = "USen";
    if (!strcmp(language, "es")) language = "USes";
    for (size_t i = 0; i < COUNT(k_lang); i++)
        if (!strcmp(language, k_lang[i].folder)) lang = (int)i;
}

void game_place_on_read(const char *path) {
    if (!path) return;
    // The main field is coming back. Its map files stay cached over a shrine, these are read again; none of them is read
    // inside one (unlike UI/MapTex/MainField/, the map screen's)
    static const char *const field[] = {"Map/MainField/", "Physics/StaticCompound/MainField/",
                                        "Physics/TeraMeshRigidBody/MainField/", "NavMesh/MainField/"};
    for (size_t i = 0; i < COUNT(field); i++)
        if (!strncmp(path, field[i], strlen(field[i]))) { atomic_store(&stage, STAGE_FIELD); return; }
    if (strncmp(path, "Pack/", 5)) return;
    const char *name = path + 5;
    if (!strcmp(name, "Title.pack")) { atomic_store(&stage, STAGE_TITLE); return; }
    size_t len = strcspn(name, ".");
    if (strcmp(name + len, ".pack")) return;
    if (len == 10 && !strncmp(name, "Dungeon", 7) && strspn(name + 7, "0123456789") >= 3) {
        int k = atoi(name + 7);
        if (k < SHRINES) atomic_store(&stage, k);
        return;
    }
    for (int k = 0; k < 4; k++)
        if (strlen(k_beast[k]) == len && !strncmp(name, k_beast[k], len)) { atomic_store(&stage, BEAST0 + k); return; }
    if (len == 10 && !strncmp(name, "FinalTrial", 10)) atomic_store(&stage, TRIAL);
}

bool game_place_interior(void) { return atomic_load(&stage) >= 0; }

const char *game_place_name(float x, float z) {
    if (!ready()) return NULL;
    const char *best = NULL;
    float best_score = 1;  // (a town scores below 0: inside one, its name wins)
    for (int i = 0; i < nplaces; i++) {
        const Place *p = &places[i];
        if (!p->name) continue;
        float dx = x - p->x, dz = z - p->z, score = (dx * dx + dz * dz) / (p->radius * p->radius);
        if (score >= 1) continue;
        if (p->town) score -= 1;
        if (score < best_score) { best_score = score; best = p->name; }
    }
    return best;
}

const char *game_place_region(float x, float z) {
    if (x < -WORLD_X / 2 || z < -WORLD_Z / 2 || x >= WORLD_X / 2 || z >= WORLD_Z / 2 || !ready()) return NULL;
    // (as the generated table did: the area at the middle of its 100 x 100 cell)
    float cx = ((int)((x + WORLD_X / 2) / 100) + 0.5f) * 100 - WORLD_X / 2, cz = ((int)((z + WORLD_Z / 2) / 100) + 0.5f) * 100 - WORLD_Z / 2;
    int a = area_at(cx, cz);
    for (int r = 0; r < REGIONS; r++)
        if (region_area[r] == a) return region_name[r];
    return NULL;
}

bool game_place_text(float x, float z, bool has_link, char *details, size_t details_size, char *state, size_t state_size) {
    int s = atomic_load(&stage);
    if (s == STAGE_TITLE && has_link) {  // (Continue: the map files may come before the title leaves)
        int title = STAGE_TITLE;
        atomic_compare_exchange_strong(&stage, &title, STAGE_FIELD);
        s = STAGE_FIELD;
    }
    const char *const *t = k_lang[lang].text;
    if (s == STAGE_TITLE) {
        snprintf(details, details_size, "%s", t[T_MENU]);
        snprintf(state, state_size, "%s", "");
        return true;
    }
    if (!has_link) return false;
    if (s >= 0) {
        const char *n = ready() ? interior_name[s] : NULL;
        int kind = s < SHRINES ? T_SHRINE : s < TRIAL ? T_BEAST : T_INTERIOR;
        snprintf(details, details_size, "%s", n ? n : s < SHRINES ? t[T_A_SHRINE] : t[T_INTERIOR]);
        snprintf(state, state_size, "%s", t[kind]);
        return true;
    }
    const char *name = game_place_name(x, z), *region = game_place_region(x, z);
    snprintf(details, details_size, "%s", name ? name : t[T_EXPLORING]);
    snprintf(state, state_size, "%s", region ? region : "Hyrule");
    return true;
}
