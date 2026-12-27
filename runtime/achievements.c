// Achievements: checking a save image against the table, and keeping what has been earned (runtime/achievements.h).
#include "achievements.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ACH 256
#define MAX_EXTRA 16  // lines of achievements.txt for ids this build doesn't know: kept as they are
#define MAX_SLOTS 32  // playthroughs whose achievements are kept
#define MAX_TOAST 32

// ------------------------------------------------------------------ the save image
uint32_t ach_crc32(const char *s) {
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

bool ach_save_ok(const AchSave *s) { return s && s->data && s->size >= 0xC + 8; }

bool ach_save_get(const AchSave *s, uint32_t hash, uint32_t *value) {
    if (!ach_save_ok(s)) return false;
    if (s->sorted) {  // (the first entry with that hash, as the scan below finds it: the live image has ~47k)
        size_t lo = 0, hi = (s->size - 0xC) / 8;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (rd32(s->data + 0xC + 8 * mid) < hash) lo = mid + 1;
            else hi = mid;
        }
        size_t o = 0xC + 8 * lo;
        if (o + 8 > s->size || rd32(s->data + o) != hash) return false;
        if (value) *value = rd32(s->data + o + 4);
        return true;
    }
    for (size_t o = 0xC; o + 8 <= s->size; o += 8)
        if (rd32(s->data + o) == hash) {
            if (value) *value = rd32(s->data + o + 4);
            return true;
        }
    return false;
}

typedef struct { uint32_t hash, value, at; } SortEntry;
static int by_hash_at(const void *a, const void *b) {
    const SortEntry *x = a, *y = b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    return (x->at > y->at) - (x->at < y->at);
}

// A save has ~130k entries and the table looks up thousands of flags (each Korok seed is one): a scan for each took tens
// of milliseconds, on the thread of the game that saved (services/fs.c save_written). In hash order they are bisected.
// The entries of one hash stay in file order: ach_save_strings reads a name's characters in it.
uint8_t *ach_save_sort(const AchSave *s, AchSave *out) {
    *out = *s;
    if (!ach_save_ok(s) || s->sorted) return NULL;
    size_t n = (s->size - 0xC) / 8;
    SortEntry *e = malloc(sizeof *e * n);
    uint8_t *d = malloc(0xC + 8 * n);
    if (!e || !d) { free(e); free(d); return NULL; }
    for (size_t i = 0; i < n; i++) e[i] = (SortEntry){rd32(s->data + 0xC + 8 * i), rd32(s->data + 0xC + 8 * i + 4), (uint32_t)i};
    qsort(e, n, sizeof *e, by_hash_at);
    memcpy(d, s->data, 0xC);
    for (size_t i = 0; i < n; i++) memcpy(d + 0xC + 8 * i, &e[i].hash, 4), memcpy(d + 0xC + 8 * i + 4, &e[i].value, 4);
    free(e);
    *out = (AchSave){d, 0xC + 8 * n, true};
    return d;
}

// A flag is its name, or "#<hex>" for its crc32 itself (a flag found with tools/ach_tool diff whose name isn't known).
static uint32_t flag_hash(const char *name) { return name[0] == '#' ? (uint32_t)strtoul(name + 1, NULL, 16) : ach_crc32(name); }

bool ach_save_get_named(const AchSave *s, const char *name, uint32_t *value) { return ach_save_get(s, flag_hash(name), value); }


// ---- string arrays (horse names) ----
// The text of one slot: raw bytes up to the first NUL (anything after it is left-over from a longer name). ASCII stored as UTF-16LE
// ("S\0a\0...") is understood too. Blanks at both ends are cut.
static void slot_decode(const uint8_t *raw, int n, char *out) {
    int w = 0;
    bool u16 = n >= 4 && raw[0] && !raw[1] && raw[2] && !raw[3];
    if (u16) {
        for (int i = 0; i + 1 < n && w < ACH_STR_MAX - 1; i += 2) {
            unsigned u = (unsigned)raw[i] | (unsigned)raw[i + 1] << 8;
            if (!u) break;
            out[w++] = u < 0x80 ? (char)u : '?';
        }
    } else {
        for (int i = 0; i < n && raw[i] && w < ACH_STR_MAX - 1; i++) out[w++] = (char)raw[i];
    }
    out[w] = 0;
    while (w && (out[w - 1] == ' ' || out[w - 1] == '\t' || out[w - 1] == '\r' || out[w - 1] == '\n')) out[--w] = 0;
    int lead = 0;
    while (out[lead] == ' ' || out[lead] == '\t') lead++;
    if (lead) memmove(out, out + lead, (size_t)(w - lead + 1));
}

int ach_save_strings(const AchSave *s, uint32_t hash, int per, char (*out)[ACH_STR_MAX], int max) {
    if (!ach_save_ok(s) || per < 1 || per > 64 || max < 1) return 0;
    uint8_t raw[4 * 64];
    int n = 0, got = 0;
    for (size_t o = 0xC; o + 8 <= s->size && n < max; o += 8) {
        if (rd32(s->data + o) != hash) continue;
        memcpy(raw + 4 * got, s->data + o + 4, 4);  // (the characters are in file order)
        if (++got < per) continue;
        slot_decode(raw, 4 * per, out[n++]);
        got = 0;
    }
    return n;
}

static bool same_text(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y + 32);
        if (x != y) return false;
    }
    return *a == *b;
}

static bool at_least(const AchSave *s, const char *name, uint32_t min) {
    uint32_t v;
    return ach_save_get_named(s, name, &v) && (int32_t)v >= (int32_t)min;  // (the flags are s32)
}

// ACH_FLAG_NONE's first flag alone, whatever the others say
static bool none_first(const AchDef *d, const AchSave *s) {
    char name[128];
    snprintf(name, sizeof name, "%.*s", (int)strcspn(d->flag, ","), d->flag);
    return at_least(s, name, d->min ? d->min : 1);
}

bool ach_eval(const AchDef *d, const AchSave *s, uint32_t *cur, uint32_t *target) {
    uint32_t c = 0, t = d->min ? d->min : 1;
    switch (d->kind) {
    case ACH_FLAG:
    case ACH_MASTER: {
        // `flag` may list alternative names ("A,B"): the game's counter has had more than one candidate name, so the
        // highest value among those present in the save counts.
        char list[256];
        snprintf(list, sizeof list, "%s", d->flag);
        int32_t sv = 0;
        for (char *save = NULL, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
            uint32_t v;
            if (ach_save_get_named(s, n, &v) && (int32_t)v > sv) sv = (int32_t)v;
        }
        c = sv < 0 ? 0 : (uint32_t)sv;
        if (d->last > 0) c /= (uint32_t)d->last;  // (in whole units: hearts, not quarters)
        if (c > t) c = t;  // (progress never shows past the goal)
        break;
    }
    case ACH_COUNT:
        for (int i = d->first; i <= d->last; i++) {
            char name[96];
            snprintf(name, sizeof name, d->flag, i);
            if (at_least(s, name, 1)) c++;
        }
        if (c > t) c = t;
        break;
    case ACH_ALL: {
        char list[512];
        snprintf(list, sizeof list, "%s", d->flag);
        t = 0;
        for (char *save = NULL, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
            t++;
            if (at_least(s, n, 1)) c++;
        }
        break;
    }
    case ACH_FLAG_NONE: {
        char list[512];
        snprintf(list, sizeof list, "%s", d->flag);
        char *save = NULL;
        bool ok = none_first(d, s);
        strtok_r(list, ",", &save);
        for (char *n; ok && (n = strtok_r(NULL, ",", &save));) ok = !at_least(s, n, 1);
        c = ok ? t : 0;
        break;
    }
    case ACH_STR: {
        char slots[16][ACH_STR_MAX];
        int n = ach_save_strings(s, flag_hash(d->flag), d->first > 0 ? d->first : 16, slots, 16);
        for (int i = 0; i < n; i++) {
            if (!slots[i][0]) continue;  // (empty slot)
            bool ok = d->n_list == 0;
            for (int k = 0; k < d->n_list && !ok; k++) ok = same_text(slots[i], d->list[k]);
            c += ok;
        }
        if (c > t) c = t;
        break;
    }
    case ACH_ANY:
        t = 0;
        for (int i = 0; i < d->n_list; i++) {
            char list[512];
            snprintf(list, sizeof list, "%s", d->list[i]);
            uint32_t got = 0, all = 0;
            for (char *save = NULL, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) {
                all++;
                got += at_least(s, n, 1);
            }
            if (got > c || (got == c && all < t) || !t) c = got, t = all;  // (the group closest to complete)
            if (got == all && all) { c = t = all; break; }
        }
        if (!t) t = 1;
        break;
    case ACH_META:  // (ach_update fills it in from what the playthrough has)
        t = (uint32_t)(ach_total() > 1 ? ach_total() - 1 : 1);
        break;
    case ACH_SET:
    case ACH_SUM:
        if (d->kind == ACH_SET && !d->min) t = (uint32_t)d->n_list;
        for (int i = 0; i < d->n_list; i++) {
            uint32_t v;
            if (!ach_save_get_named(s, d->list[i], &v) || (int32_t)v < 1) continue;
            c = d->kind == ACH_SET ? c + 1 : c + (uint32_t)(int32_t)v;
            if (c > t) { c = t; break; }
        }
        break;
    }
    if (cur) *cur = c;
    if (target) *target = t;
    return c >= t;
}

void ach_def_flags(const AchDef *d, void (*cb)(const char *name, void *user), void *user) {
    switch (d->kind) {
    case ACH_FLAG:
    case ACH_MASTER: {
        char list[256];
        snprintf(list, sizeof list, "%s", d->flag);
        for (char *save = NULL, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) cb(n, user);
        break;
    }
    case ACH_COUNT:
        for (int i = d->first; i <= d->last; i++) {
            char name[96];
            snprintf(name, sizeof name, d->flag, i);
            cb(name, user);
        }
        break;
    case ACH_ALL:
    case ACH_FLAG_NONE: {
        char list[512];
        snprintf(list, sizeof list, "%s", d->flag);
        for (char *save = NULL, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) cb(n, user);
        break;
    }
    case ACH_STR:
        cb(d->flag, user);
        break;
    case ACH_SET:
    case ACH_SUM:
        for (int i = 0; i < d->n_list; i++) cb(d->list[i], user);
        break;
    case ACH_ANY:
        for (int i = 0; i < d->n_list; i++) {
            char list[512];
            snprintf(list, sizeof list, "%s", d->list[i]);
            for (char *save = NULL, *n = strtok_r(list, ",", &save); n; n = strtok_r(NULL, ",", &save)) cb(n, user);
        }
        break;
    case ACH_META:
        break;
    }
}

// ------------------------------------------------------------------ what has been earned
// Achievements belong to a save: each game_data.sav has its own, what its contents meet (in BOTW what a playthrough has
// done only adds up, so its save says it all). The ones shown are those of the save being played: the one the game
// loaded (opened to read) or saved (opened to write, or wrote over the one being played) last. A save the game writes
// is announced against the one that was being played: what it has that that one hadn't gets a notice (and the times of
// the rest carry over). So a new game starts from nothing - its first save meets nothing - while the old saves keep
// theirs, and loading one shows them again without notices. A save copied in from elsewhere counts as it is.
typedef struct {
    char key[512];  // normalized path of the game_data.sav
    bool used;
    bool unlocked[MAX_ACH];
    time_t at[MAX_ACH];
    uint32_t cur[MAX_ACH], target[MAX_ACH];
    char extra[MAX_EXTRA][300];  // lines of ids this build doesn't know, kept as they are
    int n_extra;
    time_t written;  // when the save was written (its file time; when it was read, without one)
    bool writing;    // the game opened it to write: its next contents are the play's (ach_set_active)
    uint32_t raw[MAX_ACH];  // ACH_MASTER: its flag's value in the save as read, in Master Mode (not kept: a save is
                            // read again at start)
} Slot;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char state_path[1024];
static _Atomic bool g_ach_enabled = true;
static bool blocked;
static Slot slots[MAX_SLOTS];
static int active_slot = -1;  // the save being played
static int toasts[MAX_TOAST], toast_head, toast_n;
static _Atomic int toast_count;  // toast_n for ach_toast_pending without the lock (the presenting thread asks each frame)
static bool g_announced[MAX_ACH];  // its notice was queued since the game last loaded a save (ach_announced)

void (*ach_announce_hook)(int index);
void (*ach_load_hook)(void);

static void toast_add(int code) {  // (lock held) a notice: an achievement's index, or an ACH_TOAST_* one
    if (toast_n < MAX_TOAST) toasts[(toast_head + toast_n++) % MAX_TOAST] = code;
    atomic_store_explicit(&toast_count, toast_n, memory_order_relaxed);
    if (code >= 0 && code < MAX_ACH) {
        g_announced[code] = true;
        if (ach_announce_hook) ach_announce_hook(code);
    }
}
static bool g_live[MAX_ACH];    // what the game's flags in memory met at the latest ach_live_update
static bool g_live_told[MAX_ACH];  // ... and was announced from them (not taken quietly) since it last became met
static time_t g_live_quiet;     // ... which takes them without notices until then (a load, a new game)
static bool g_live_first = true;  // (the first look takes them as they are too)
#define LIVE_SETTLE_S 10
static bool g_global[MAX_ACH];  // ACH_MASTER achievements met in any save, and when
static time_t g_global_at[MAX_ACH];
static bool g_master_play;        // the save the game opened last is a Master Mode one (master_mode_save)
static uint32_t g_live_raw[MAX_ACH];  // ACH_MASTER: its flag's value in the game's memory at the latest look
static bool g_live_hard, g_live_hard_known;  // the game's flags in memory have AoC_HardMode_Enabled set (Master Mode)
static time_t g_load_until;           // the game loaded a save: its flags are the save's until then, never news
// Flags going back with no load (Ganon's end sets his count while the game resets others at once; a death; a new
// game) are taken quietly too, but what then becomes met that wasn't before is news once they settle (back_flush)
static bool g_back_pending;
static bool g_back_base[MAX_ACH], g_back_master;
static uint32_t g_back_base_raw[MAX_ACH];
static bool master_mode_save(const char *key);

// An ACH_MASTER achievement met while playing in Master Mode: for every save from now on, announced this once (lock held)
static void master_unlock(int i, int except, time_t now, uint32_t target) {
    g_global[i] = true, g_global_at[i] = now;
    toast_add(i);
    for (int k = 0; k < MAX_SLOTS; k++) {  // (every save has it, and counts it for ACH_META)
        Slot *o = &slots[k];
        if (!o->used || k == except) continue;
        o->unlocked[i] = true, o->at[i] = now, o->cur[i] = o->target[i] = target;
        for (int m = 0; m < g_ach_count && m < MAX_ACH && !g_ach_defs[i].bonus; m++)
            if (g_ach_defs[m].kind == ACH_META) o->cur[m]++;
    }
}

static void norm_key(const char *path, char *out, size_t n) {  // "a//b/./c" -> "a/b/c"
    size_t k = 0;
    while (path[0] == '.' && path[1] == '/') path += 2;
    for (; *path && k + 1 < n; path++) {
        if (*path == '\\') continue;
        if (*path == '/' && k && out[k - 1] == '/') continue;
        out[k++] = *path;
    }
    out[k] = 0;
}

// "save/save_1/0/game_data.sav" -> "save/save_1": the profile folder a save file belongs to (the watcher's groups)
void ach_game_key(const char *save_path, char *out, size_t n) {
    norm_key(save_path, out, n);
    char *sl = strrchr(out, '/');  // the file name off: what's left is the slot folder
    if (!sl) return;
    *sl = 0;
    sl = strrchr(out, '/');  // the slot off: the profile folder
    if (sl && sl != out) *sl = 0;
}

static int find_key(const char *key, bool create) {  // (lock held) key: a normalized save path
    for (int i = 0; i < MAX_SLOTS; i++)
        if (slots[i].used && !strcmp(slots[i].key, key)) return i;
    if (!create) return -1;
    int pick = -1;
    for (int i = 0; i < MAX_SLOTS && pick < 0; i++)
        if (!slots[i].used) pick = i;
    for (int i = 0; i < MAX_SLOTS && pick < 0; i++)  // full: forget the one written longest ago
        if (i != active_slot && (pick < 0 || slots[i].written < slots[pick].written)) pick = i;
    if (pick < 0) return -1;
    memset(&slots[pick], 0, sizeof slots[pick]);
    slots[pick].used = true;
    snprintf(slots[pick].key, sizeof slots[pick].key, "%s", key);
    return pick;
}

static int find_slot(const char *save_path, bool create) {  // (lock held)
    char key[512];
    norm_key(save_path, key, sizeof key);
    return find_key(key, create);
}

// (lock held) What is shown: the save being played, or before the game opens one, the one written last
static int view_slot(void) {
    if (active_slot >= 0) return active_slot;
    int k = -1;
    for (int i = 0; i < MAX_SLOTS; i++)
        if (slots[i].used && (k < 0 || slots[i].written > slots[k].written)) k = i;
    return k;
}

static int find_id(const char *id) {
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++)
        if (!strcmp(g_ach_defs[i].id, id)) return i;
    return -1;
}

#define GLOBAL (-2)  // (ach_state_load: the record kept for every save)

static bool is_save_path(const char *p) {
    size_t n = strlen(p);
    return n >= 13 && !strcmp(p + n - 13, "game_data.sav");
}

void ach_state_load(const char *path) {
    pthread_mutex_lock(&lock);
    snprintf(state_path, sizeof state_path, "%s", path);
    memset(slots, 0, sizeof slots);
    memset(g_global, 0, sizeof g_global);
    memset(g_live, 0, sizeof g_live), memset(g_live_told, 0, sizeof g_live_told);
    g_live_quiet = 0, g_live_first = true;
    memset(g_live_raw, 0, sizeof g_live_raw);
    g_load_until = 0, g_back_pending = false;
    active_slot = -1;
    toast_head = toast_n = 0;
    atomic_store_explicit(&toast_count, 0, memory_order_relaxed);
    FILE *f = fopen(path, "r");
    char line[600];
    int cur = -1;
    // Format: "@<tab>path of a game_data.sav<tab>file time", then its lines "id<tab>unix time"; "@<tab>*" the ones kept
    // for every save (ACH_MASTER). (Records of whole profile folders, from builds that kept one per playthrough, are
    // dropped: the saves are read again anyway.)
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        if (line[0] == '@' && line[1] == '\t') {
            char *tab = strchr(line + 2, '\t');
            long long written = tab ? atoll(tab + 1) : 0;
            if (tab) *tab = 0;
            cur = !strcmp(line + 2, "*") ? GLOBAL : is_save_path(line + 2) ? find_key(line + 2, true) : -1;
            if (cur >= 0) slots[cur].written = (time_t)written;
            continue;
        }
        if (cur == -1 || line[0] == '!') continue;  // (no record / an older build's notes)
        char *tab = strchr(line, '\t');
        long long at = tab ? atoll(tab + 1) : 0;
        if (tab) *tab = 0;
        int i = find_id(line);
        if (cur == GLOBAL) {
            if (i >= 0 && g_ach_defs[i].kind == ACH_MASTER) g_global[i] = true, g_global_at[i] = (time_t)at;
            continue;
        }
        if (i >= 0) slots[cur].unlocked[i] = true, slots[cur].at[i] = (time_t)at;
        else if (slots[cur].n_extra < MAX_EXTRA) snprintf(slots[cur].extra[slots[cur].n_extra++], sizeof slots[cur].extra[0], "%.200s\t%lld", line, at);
    }
    if (f) fclose(f);
    pthread_mutex_unlock(&lock);
}

static void state_save_locked(void) {  // (lock held)
    if (!state_path[0]) return;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", state_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# Savage Wind achievements, per save: \"@<tab>save file<tab>file time\", then id <tab> unlock time (unix) for each.\n");
    for (int k = 0; k < MAX_SLOTS; k++) {
        const Slot *sl = &slots[k];
        if (!sl->used) continue;
        fprintf(f, "@\t%s\t%lld\n", sl->key, (long long)sl->written);
        for (int i = 0; i < g_ach_count && i < MAX_ACH; i++)
            if (sl->unlocked[i]) fprintf(f, "%s\t%lld\n", g_ach_defs[i].id, (long long)sl->at[i]);
        for (int i = 0; i < sl->n_extra; i++) fprintf(f, "%s\n", sl->extra[i]);
    }
    bool any = false;
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) any |= g_global[i];
    if (any) fprintf(f, "@\t*\t0\n");
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++)
        if (g_global[i]) fprintf(f, "%s\t%lld\n", g_ach_defs[i].id, (long long)g_global_at[i]);
    bool ok = fflush(f) == 0 && !ferror(f);
    fclose(f);
    if (!ok) { remove(tmp); return; }
#ifdef _WIN32
    remove(state_path);  // (rename doesn't replace there)
#endif
    if (rename(tmp, state_path)) remove(tmp);
}

bool ach_enabled(void) { return atomic_load_explicit(&g_ach_enabled, memory_order_relaxed); }

void ach_set_enabled(bool on) {
    bool prev = atomic_exchange_explicit(&g_ach_enabled, on, memory_order_relaxed);
    if (!on && (prev || ach_toast_pending() > 0)) {
        pthread_mutex_lock(&lock);
        toast_head = toast_n = 0;
        atomic_store_explicit(&toast_count, 0, memory_order_relaxed);
        pthread_mutex_unlock(&lock);
    }
}

void ach_set_blocked(bool b) {
    pthread_mutex_lock(&lock);
    blocked = b;
    pthread_mutex_unlock(&lock);
}

void ach_game_gone(const char *save_path) {
    pthread_mutex_lock(&lock);
    int k = find_slot(save_path, false);
    if (k >= 0) {
        if (k == active_slot) active_slot = -1;
        memset(&slots[k], 0, sizeof slots[k]);
        state_save_locked();
    }
    pthread_mutex_unlock(&lock);
}

// Saves the game loaded: the watcher reads them again even unchanged (ach_wants_reread), quietly
enum { REREAD_FREE, REREAD_WANTED, REREAD_QUIET };
static struct { char path[512]; int state; } reread[4];

void ach_set_active(const char *save_path) {
    pthread_mutex_lock(&lock);
    int i = find_slot(save_path, true);
    if (i >= 0) slots[i].writing = true;
    pthread_mutex_unlock(&lock);
}

static bool back_flush(time_t now, int *fresh);

void ach_game_loaded(const char *save_path) {
    pthread_mutex_lock(&lock);
    int f = 0;
    if (back_flush(time(NULL), &f)) state_save_locked();  // (what the play before the load got: Ganon's end reloads)
    g_live_quiet = g_load_until = time(NULL) + LIVE_SETTLE_S;  // (the game's flags become the save's: not news)
    memset(g_announced, 0, sizeof g_announced);
    if (ach_load_hook) ach_load_hook();
    int i = find_slot(save_path, true);
    if (i >= 0) {
        active_slot = i;
        g_master_play = master_mode_save(slots[i].key);
        int r = 0;
        while (r < 4 && !(reread[r].state != REREAD_FREE && !strcmp(reread[r].path, slots[i].key))) r++;  // (asked already)
        if (r == 4)
            for (r = 0; r < 4 && reread[r].state != REREAD_FREE; r++) {}
        static int oldest;  // (all taken - by loads whose files were never read since: the oldest goes)
        if (r == 4) r = oldest, oldest = (oldest + 1) % 4;
        snprintf(reread[r].path, sizeof reread[r].path, "%s", slots[i].key), reread[r].state = REREAD_WANTED;
    }
    pthread_mutex_unlock(&lock);
}

bool ach_wants_reread(const char *save_path) {
    char path[512];
    norm_key(save_path, path, sizeof path);
    pthread_mutex_lock(&lock);
    bool want = false;
    for (int r = 0; r < 4; r++)
        if (reread[r].state == REREAD_WANTED && !strcmp(reread[r].path, path)) reread[r].state = REREAD_QUIET, want = true;
    pthread_mutex_unlock(&lock);
    return want;
}

int ach_update(const char *save_path, const AchSave *s, time_t now) { return ach_update_at(save_path, s, now, 0); }

// (lock held) Achievement i of the save sl, from whether its contents meet it; announced when `play` and the save that
// was being played (prev) hadn't it. Returns whether the record changed.
static bool settle(Slot *sl, const Slot *prev, int i, bool met, time_t now, bool play, int *fresh) {
    bool had = (prev && prev->unlocked[i]) || g_live_told[i];  // (announced already, as it happened)
    if (!met) {
        if (!sl->unlocked[i]) return false;
        sl->unlocked[i] = false, sl->at[i] = 0;  // (a save of another playthrough written over this one)
        return true;
    }
    if (blocked) return false;
    // what the save had before doesn't matter for the notice (the slot may hold another playthrough's old save): only
    // what the save being played had
    time_t at = play ? (had && prev && prev->at[i] ? prev->at[i] : now) : sl->unlocked[i] ? sl->at[i] : now;
    bool changed = !sl->unlocked[i] || sl->at[i] != at;
    sl->unlocked[i] = true, sl->at[i] = at;
    if (play && !had && toast_n < MAX_TOAST) {
        toast_add(i);
        (*fresh)++;
        if (g_live[i]) g_live_told[i] = true;  // (the game's flags have it too: not news from them again)
    }
    return changed;
}

// A Master Mode save: the caption next to it (caption.sav, the load list's: the same format as the save) has
// AoC_HardMode_Enabled set (seen on real Master Mode saves, in slots 1, 6 and 7). Either mode can be in any slot.
static bool master_mode_save(const char *key) {
    char path[600];
    const char *e = strrchr(key, '/');
    if (!e) return false;
    snprintf(path, sizeof path, "%.*s/caption.sav", (int)(e - key), key);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[4096];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    AchSave c = {buf, n};
    uint32_t v = 0;
    return n >= 0x14 && ach_save_get(&c, ach_crc32("AoC_HardMode_Enabled"), &v) && v;
}

static int update(const char *save_path, const AchSave *s, time_t now, time_t written, bool played);
int ach_update_at(const char *save_path, const AchSave *s, time_t now, time_t written) {
    if (!ach_enabled()) return 0;
    return update(save_path, s, now, written, false);
}
int ach_update_played(const char *save_path, const AchSave *s, time_t now, time_t written) {
    if (!ach_enabled()) return 0;
    return update(save_path, s, now, written, true);
}

static int update(const char *save_path, const AchSave *s, time_t now, time_t written, bool played) {
    if (!ach_save_ok(s)) return 0;
    int fresh = 0;
    bool dirty = false;
    pthread_mutex_lock(&lock);
    int k = find_slot(save_path, true);
    if (k < 0) { pthread_mutex_unlock(&lock); return 0; }
    Slot *sl = &slots[k];
    bool quiet = false;  // (a save the game loaded: shown as it is, nothing announced)
    for (int r = 0; !played && r < 4; r++)
        if (reread[r].state == REREAD_QUIET && !strcmp(reread[r].path, sl->key)) reread[r].state = REREAD_FREE, quiet = true;
    // the play's save: written by the game (opened to write, or the one being played saved over); announced against
    // the one being played until now
    bool play = played || (!quiet && (sl->writing || k == active_slot));
    static Slot prev_copy;  // (lock held: one at a time)
    const Slot *prev = NULL;
    if (play && active_slot >= 0) prev_copy = slots[active_slot], prev = &prev_copy;
    time_t when = written ? written : now;
    if (sl->written != when) sl->written = when, dirty = true;
    sl->writing = false;
    // (Master Mode: the save's caption; the game may write it after the save, so also the save loaded to play, or
    // the game's own flag in memory)
    bool master = master_mode_save(sl->key) || (played && (g_live_hard_known ? g_live_hard : g_master_play));
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) {
        if (g_ach_defs[i].kind == ACH_META) continue;
        uint32_t cur, target;
        bool met = ach_eval(&g_ach_defs[i], s, &cur, &target);
        if (g_ach_defs[i].kind == ACH_MASTER) {
            // met while playing in Master Mode - a save the game writes has it, its value higher than in the one being
            // played (Ganon beaten once more; a save loaded with it already doesn't count) - it is for every save from
            // now on, announced this once
            uint32_t raw = 0;
            if (master) ach_save_get_named(s, g_ach_defs[i].flag, &raw);
            // (no save loaded before it: a new game, which can only have it by beating him)
            if (!master && played) ach_save_get_named(s, g_ach_defs[i].flag, &raw);  // (for the log)
            bool more = prev ? raw > prev->raw[i] : raw > 0;
            if (played && met)
                fprintf(stderr, "[achievements] %s: save written, Master Mode %d, count %u (before %d), %s\n", g_ach_defs[i].id,
                        master, raw, prev ? (int)prev->raw[i] : -1, g_global[i] ? "had it" : blocked ? "blocked" : "");
            if (!master) raw = 0;
            sl->raw[i] = raw;
            if (met && master && play && more && !g_global[i] && !blocked)
                master_unlock(i, k, now, target), dirty = true, fresh++;
            sl->cur[i] = g_global[i] ? target : 0, sl->target[i] = target;
            if (g_global[i] && !sl->unlocked[i]) sl->unlocked[i] = true, sl->at[i] = g_global_at[i], dirty = true;
            continue;
        }
        sl->cur[i] = cur, sl->target[i] = target;
        if (g_ach_defs[i].kind == ACH_FLAG_NONE && !met) {
            // done without the others, and it stays: what the playthrough does later (a Divine Beast freed after Ganon)
            // takes nothing away. From the save being played, or this one's own record when it is only read again
            const Slot *from = play ? prev : sl;
            if (from && from->unlocked[i] && none_first(&g_ach_defs[i], s)) {
                dirty |= !sl->unlocked[i] || sl->at[i] != from->at[i];
                sl->unlocked[i] = true, sl->at[i] = from->at[i];
                continue;
            }
        }
        dirty |= settle(sl, prev, i, met, now, play, &fresh);
    }
    // ACH_META: every other achievement of the save unlocked, bonus ones aside (after them: its notice comes last)
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) {
        if (g_ach_defs[i].kind != ACH_META) continue;
        uint32_t have = 0, all = 0;
        for (int j = 0; j < g_ach_count && j < MAX_ACH; j++)
            if (g_ach_defs[j].kind != ACH_META && !g_ach_defs[j].bonus) all++, have += sl->unlocked[j];
        sl->cur[i] = have, sl->target[i] = all;
        dirty |= settle(sl, prev, i, have == all && all, now, play, &fresh);
    }
    if (play || quiet) active_slot = k;
    if (dirty) state_save_locked();
    pthread_mutex_unlock(&lock);
    return fresh;
}

// (ACH_FLAG_NONE too: Ganon's end resets flags in memory while his count goes up, so there "none freed" may not be true;
// the save the game writes then says it)
static bool live_kind(AchKind k) { return k != ACH_STR && k != ACH_META && k != ACH_MASTER && k != ACH_FLAG_NONE; }

// The quiet after flags went back with no load is over (or a load comes): what is met now and wasn't before it is
// news (lock held). Returns whether something was unlocked.
static bool back_flush(time_t now, int *fresh) {
    if (!g_back_pending) return false;
    g_back_pending = false;
    if (blocked) return false;
    bool dirty = false;
    Slot *sl = active_slot >= 0 ? &slots[active_slot] : NULL;
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) {
        const AchDef *d = &g_ach_defs[i];
        if (d->kind == ACH_MASTER) {
            uint32_t t = d->min ? d->min : 1;
            if (!g_back_master || g_global[i] || g_live_raw[i] <= g_back_base_raw[i] || g_live_raw[i] < t) continue;
            master_unlock(i, -1, now, t), dirty = true, (*fresh)++;
            fprintf(stderr, "[achievements] %s: met while playing in Master Mode\n", d->id);
            continue;
        }
        if (!live_kind(d->kind) || !g_live[i] || g_back_base[i] || g_live_told[i]) continue;
        g_live_told[i] = true;
        if (sl && !sl->unlocked[i]) sl->unlocked[i] = true, sl->at[i] = now, dirty = true;
        if (toast_n < MAX_TOAST) toast_add(i), (*fresh)++, dirty = true;
    }
    return dirty;
}

int ach_live_update(const AchSave *s, time_t now) {
    if (!ach_enabled() || !ach_save_ok(s)) return 0;
    static bool met[MAX_ACH];
    static uint32_t cur[MAX_ACH], target[MAX_ACH];
    static uint32_t raw_now[MAX_ACH], master_t[MAX_ACH];
    static bool master_met[MAX_ACH];
    int fresh = 0;
    bool dirty = false, back = false;
    // Everything read from the image first, without the lock: the presenting thread takes it every frame
    // (ach_toast_pending, ach_info) and the evaluation reads thousands of flags
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) {
        cur[i] = target[i] = 0;
        met[i] = live_kind(g_ach_defs[i].kind) && ach_eval(&g_ach_defs[i], s, &cur[i], &target[i]);
        if (g_ach_defs[i].kind != ACH_MASTER) continue;
        uint32_t c;
        raw_now[i] = 0, ach_save_get_named(s, g_ach_defs[i].flag, &raw_now[i]);
        master_met[i] = ach_eval(&g_ach_defs[i], s, &c, &master_t[i]);
    }
    uint32_t hard = 0;
    bool hard_known = ach_save_get_named(s, "AoC_HardMode_Enabled", &hard);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) back |= g_live[i] && !met[i];
    g_live_hard_known = hard_known;
    g_live_hard = g_live_hard_known && hard;
    bool master = g_live_hard_known ? g_live_hard : g_master_play;  // (the game's own flag when it has one)
    if (back && !g_back_pending && !g_live_first && now >= g_load_until) {  // (what was met before: back_flush)
        memcpy(g_back_base, g_live, sizeof g_back_base), memcpy(g_back_base_raw, g_live_raw, sizeof g_back_base_raw);
        g_back_master = master, g_back_pending = true;
    }
    g_back_master |= g_back_pending && master;
    if (back || g_live_first) g_live_quiet = now + LIVE_SETTLE_S;  // (a load or a new game: the flags go back)
    g_live_first = false;
    bool quiet = now < g_live_quiet;
    static bool was_quiet;
    if (was_quiet && !quiet) {  // (settled: what the game's flags meet now, for the log)
        int n = 0;
        for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) n += met[i];
        fprintf(stderr, "[achievements] the game's flags settled: %d achievements met\n", n);
    }
    was_quiet = quiet;
    // ACH_MASTER as it happens: its flag going up in the game's memory while playing in Master Mode (the save the game
    // opened last is one, or the game's flags say so). Not while quiet: a load brings the value of the save it loads.
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) {
        if (g_ach_defs[i].kind != ACH_MASTER) continue;
        uint32_t raw = raw_now[i];
        bool up = raw > g_live_raw[i];
        g_live_raw[i] = raw;
        if (!up || quiet || blocked || !master || g_global[i] || !master_met[i]) continue;
        master_unlock(i, -1, now, master_t[i]), dirty = true, fresh++;
        fprintf(stderr, "[achievements] %s: met while playing in Master Mode\n", g_ach_defs[i].id);
    }
    Slot *sl = active_slot >= 0 ? &slots[active_slot] : NULL;
    for (int i = 0; sl && !quiet && i < g_ach_count && i < MAX_ACH; i++)  // (the progress shown: as it is now)
        if (live_kind(g_ach_defs[i].kind) && target[i]) sl->cur[i] = cur[i], sl->target[i] = target[i];
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) {
        bool news = met[i] && !g_live[i];
        g_live[i] = met[i];
        if (!met[i]) g_live_told[i] = false;
        if (!news || quiet || blocked) continue;
        g_live_told[i] = true;
        if (sl && !sl->unlocked[i]) sl->unlocked[i] = true, sl->at[i] = now, dirty = true;
        if (toast_n < MAX_TOAST) toast_add(i), fresh++;
    }
    if (!quiet) dirty |= back_flush(now, &fresh);  // (flags went back and have settled: what is new since)
    // ACH_META: the save being played with every other one (after them: its notice comes last)
    for (int i = 0; sl && !quiet && !blocked && i < g_ach_count && i < MAX_ACH; i++) {
        if (g_ach_defs[i].kind != ACH_META || sl->unlocked[i]) continue;
        uint32_t have = 0, all = 0;
        for (int j = 0; j < g_ach_count && j < MAX_ACH; j++)
            if (g_ach_defs[j].kind != ACH_META && !g_ach_defs[j].bonus) all++, have += sl->unlocked[j];
        sl->cur[i] = have, sl->target[i] = all;
        if (have != all || !all) continue;
        sl->unlocked[i] = true, sl->at[i] = now, dirty = true;
        if (toast_n < MAX_TOAST) toast_add(i), fresh++;
    }
    if (dirty) state_save_locked();
    pthread_mutex_unlock(&lock);
    return fresh;
}

void ach_info(int i, AchInfo *out) {
    memset(out, 0, sizeof *out);
    if (i < 0 || i >= g_ach_count || i >= MAX_ACH) return;
    pthread_mutex_lock(&lock);
    out->def = &g_ach_defs[i];
    int k = view_slot();
    if (k >= 0) {
        const Slot *sl = &slots[k];
        out->unlocked = sl->unlocked[i];
        out->at = sl->at[i];
        out->cur = sl->unlocked[i] && sl->target[i] ? sl->target[i] : sl->cur[i];
        out->target = sl->target[i];
    }
    if (g_ach_defs[i].kind == ACH_MASTER && g_global[i]) {
        out->unlocked = true, out->at = g_global_at[i];
        if (!out->target) out->target = 1;
        out->cur = out->target;
    }
    pthread_mutex_unlock(&lock);
}

int ach_total(void) {
    int n = 0;
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++) n += !g_ach_defs[i].bonus;
    return n;
}

int ach_unlocked_total(void) {
    int n = 0;
    pthread_mutex_lock(&lock);
    int k = view_slot();
    for (int i = 0; i < g_ach_count && i < MAX_ACH; i++)
        if (!g_ach_defs[i].bonus) n += g_ach_defs[i].kind == ACH_MASTER && g_global[i] ? 1 : k >= 0 && slots[k].unlocked[i];
    pthread_mutex_unlock(&lock);
    return n;
}

void ach_save_run(const char *slot_key, char *out, size_t n) {
    const char *e = strrchr(slot_key, '/');  // (".../save_0/<slot>/game_data.sav")
    const char *d = e;
    while (d && d > slot_key && d[-1] != '/') d--;
    int len = d && d > slot_key ? (int)(d - 1 - slot_key) : (int)strlen(slot_key);
    snprintf(out, n, "%.*s%s", len, slot_key, master_mode_save(slot_key) ? " (Master Mode)" : "");
}

bool ach_play_save(char *key, size_t n) {
    pthread_mutex_lock(&lock);
    bool ok = active_slot >= 0 && slots[active_slot].used && time(NULL) >= g_load_until;
    if (ok) snprintf(key, n, "%s", slots[active_slot].key);
    pthread_mutex_unlock(&lock);
    return ok;
}

// The game's flags are still settling after a load or a new game (LIVE_SETTLE_S): what they say may be the last save's
bool ach_live_settling(void) {
    pthread_mutex_lock(&lock);
    bool q = time(NULL) < g_live_quiet;  // (not g_live_first: without the live flags it would hold the rewards forever)
    pthread_mutex_unlock(&lock);
    return q;
}

bool ach_met_in_play(int i) {
    pthread_mutex_lock(&lock);
    bool met = i >= 0 && i < g_ach_count && i < MAX_ACH && active_slot >= 0 && time(NULL) >= g_load_until &&
               (slots[active_slot].unlocked[i] || (live_kind(g_ach_defs[i].kind) && g_live[i]) ||
                (g_ach_defs[i].kind == ACH_MASTER && g_global[i]));  // (Master Mode's: every save has it)
    pthread_mutex_unlock(&lock);
    return met;
}

bool ach_announced(int i) {
    pthread_mutex_lock(&lock);
    bool a = i >= 0 && i < MAX_ACH && g_announced[i];
    pthread_mutex_unlock(&lock);
    return a;
}

bool ach_toast_push(int code) {
    if (!ach_enabled()) return false;
    pthread_mutex_lock(&lock);
    bool room = toast_n < MAX_TOAST;
    toast_add(code);
    pthread_mutex_unlock(&lock);
    return room;
}

int ach_toast_pending(void) { return atomic_load_explicit(&toast_count, memory_order_relaxed); }

bool ach_toast_take(int *index) {
    bool ok = false;
    pthread_mutex_lock(&lock);
    if (toast_n) {
        *index = toasts[toast_head];
        toast_head = (toast_head + 1) % MAX_TOAST, toast_n--;
        atomic_store_explicit(&toast_count, toast_n, memory_order_relaxed);
        ok = true;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}
