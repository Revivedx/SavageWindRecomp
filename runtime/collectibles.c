// Cheats > Collectible hints on the map (collectibles.h): the Korok seeds and shrines found in each tower region, and
// which towers are activated. No patch in the game code: as in runtime/rupees.c, a thread of ours finds the game data
// flags among the game's heap objects and reads them, only while the map or the `collectibles` command asks for them
// (collectibles_poll), every COLLECT_POLL_MS.
//
// The flags, by region: runtime/collectibles_table.c, from the player's own game files, the first time they are asked
// for (or, when the option is on, as soon as the game has opened its files: the regions' names are then there before
// the map's font is made). A Korok sets its own bool flag when found; a shrine has Location_DungeonNNN (an s32, not 0
// once found) and Clear_DungeonNNN (a bool); a tower sets MapTower_NN (a bool) once activated. Each flag is an object on
// the game's heap that starts with its class (vtable, in main) and keeps the crc32 of its name (layout below, as seen in
// the game's memory). One pass over the heap finds the objects by their hash; the class most of a kind's hits share is
// that kind's, so a stray match is dropped. The reading is checked against the game's own count of the Koroks found
// (HiddenKorok_Number, an s32): nothing is shown when they disagree by more than a save's own count can (#1478).
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "collectibles.h"
#include "collectibles_table.h"
#include "control.h"
#include "game_sites.h"
#include "hle.h"
#include "kernel.h"
#include "language.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

bool fs_game_files_open(void);  // runtime/services/fs.c

// The table, built once (it outlives a reboot: nothing of the guest's in it). table_state: 0 not yet, 1 built, -1 the
// game files lack it; the thread sets it, once, before anything else reads the table.
static CollectTable tab;
static int table_state;

#define COUNT(a) ((int)(sizeof(a) / sizeof *(a)))
#define COLLECT_POLL_MS 1000      // a read while asked
#define COLLECT_ASK_MS 2000       // how long one collectibles_poll keeps it asked
#define COLLECT_RESCAN_MS 10000   // after a failed pass over the heap, the next no sooner; twice as long after each
#define COLLECT_RESCAN_MAX_MS 320000  // failure, up to this (a lasting one, such as an edited save, costs little)
#define COPIES 2                  // the objects kept per flag (one is expected; a second one is read too)
#define CANDIDATES 6              // the hits kept per flag before the vote
#define KOROK_COUNT_SLACK 10      // how far the game's Korok count may run ahead of the flags read (build_index)

// The two kinds of flag object: a bool is 0x18 bytes, its value bit 0 of the byte at +0xb (the rest of that byte and
// +8..+0xa are the flag's properties) and its hash at +0xc; an s32 is 0x28 bytes, its value at +0x18 and its hash at
// +0x1c (runtime/rupees.c)
enum { K_BOOL, K_S32 };
static const struct { uint8_t size, value, hash; } layout[2] = {{0x18, 0x0b, 0x0c}, {0x28, 0x18, 0x1c}};

// Entries: the Koroks, the shrines' cleared flags, the towers', the mini-bosses', the chests', the great fairies' and
// the memories' (bool), the shrines' and the stables' found flags (s32), and the Korok count (s32)
#define N_KOROK COLLECT_KOROKS
#define N_SHRINE COLLECT_SHRINES
#define N_TOWER COLLECT_REGIONS
#define N_BOSS COLLECT_BOSSES
#define N_CHEST COLLECT_CHESTS
#define N_FAIRY COLLECT_FAIRIES
#define N_MEMORY COLLECT_MEMORIES
#define N_STABLE COLLECT_STABLES
#define E_CLEARED N_KOROK
#define E_TOWER (E_CLEARED + N_SHRINE)
#define E_BOSS (E_TOWER + N_TOWER)
#define E_CHEST (E_BOSS + N_BOSS)
#define E_FAIRY (E_CHEST + N_CHEST)
#define E_MEMORY (E_FAIRY + N_FAIRY)
#define E_FOUND (E_MEMORY + N_MEMORY)
#define E_STABLE (E_FOUND + N_SHRINE)
#define E_TOTAL (E_STABLE + N_STABLE)
#define N_ENTRY (E_TOTAL + 1)
static int entry_kind(int e) { return e < E_FOUND ? K_BOOL : K_S32; }
// What an entry is of: its CollectKind, or COLLECT_KINDS for a tower's. The entries of a kind the table hasn't are unused.
static int entry_of(int e) {
    return e < E_CLEARED || e == E_TOTAL ? COLLECT_KOROK : e < E_TOWER ? COLLECT_SHRINE
         : e < E_BOSS ? COLLECT_KINDS : e < E_CHEST ? COLLECT_BOSS : e < E_FAIRY ? COLLECT_CHEST
         : e < E_MEMORY ? COLLECT_FAIRY : e < E_FOUND ? COLLECT_MEMORY : e < E_STABLE ? COLLECT_SHRINE : COLLECT_STABLE;
}
static bool entry_used(int e) { int k = entry_of(e); return k == COLLECT_KINDS || tab.have[k]; }
static uint32_t entry_hash(int e) {
    return e < E_CLEARED ? tab.korok[e].flag : e < E_TOWER ? tab.shrine[e - E_CLEARED].cleared
         : e < E_BOSS ? tab.tower[e - E_TOWER] : e < E_CHEST ? tab.boss[e - E_BOSS].flag
         : e < E_FAIRY ? tab.chest[e - E_CHEST].flag
         : e < E_MEMORY ? tab.fairy[e - E_FAIRY].flag : e < E_FOUND ? tab.memory[e - E_MEMORY].flag
         : e < E_STABLE ? tab.shrine[e - E_FOUND].found : e < E_TOTAL ? tab.stable[e - E_STABLE].found : tab.koroks_found;
}

typedef struct { uint32_t hash; uint16_t entry; } Key;
static Key keys[N_ENTRY];  // by hash (the used entries)
static int nkeys;
typedef struct { uint64_t obj, vt; } Hit;
static Hit hits[N_ENTRY][CANDIDATES];
static uint8_t nhits[N_ENTRY];
static uint64_t objs[N_ENTRY][COPIES];  // the objects read (0: none)
static uint64_t vt_kind[2];
static bool indexed;
static bool in_index[COLLECT_KINDS];  // indexed: the kinds whose flags were all found and read as expected

static pthread_t thread;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static bool running, stop_req, poked;
static uint64_t asked_until;                  // plat_now_ns; under lock
static CollectState state = COLLECT_READING;  // under lock
typedef struct {
    CollectCounts counts[COLLECT_REGIONS + 1];  // [COLLECT_REGIONS]: all of them
    bool korok_got[N_KOROK], shrine_found[N_SHRINE], shrine_cleared[N_SHRINE], boss_got[N_BOSS], chest_got[N_CHEST],
        fairy_got[N_FAIRY], memory_got[N_MEMORY], stable_got[N_STABLE];  // (found, cleared, defeated, opened)
} CollectRead;
static CollectRead last;  // the last read; under lock

static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static bool stopping(void) { return __atomic_load_n(&stop_req, __ATOMIC_RELAXED); }
static bool in_main(uint64_t v) { return v >= 0x7000000000ull && g_site.main_end && v < g_site.main_end && !(v & 7); }

static int key_cmp(const void *a, const void *b) {
    uint32_t x = ((const Key *)a)->hash, y = ((const Key *)b)->hash;
    return x < y ? -1 : x > y;
}

static int key_find(uint32_t hash) {
    int lo = 0, hi = nkeys - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (keys[mid].hash == hash) return keys[mid].entry;
        if (keys[mid].hash < hash) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

// Still inside the game's heap: its pages stay committed while it keeps its size (runtime/kernel.c SetHeapSize; only a
// reboot resets them, with this thread stopped first). Not a VirtualQuery per object: on Windows' write-watched guest
// window each one took ~0.7 ms, ~1.5 s a read, and held up the renderer's GetWriteWatch (frames of up to 1.5 s).
static bool obj_there(uint64_t obj, int kind) {
    return obj >= HEAP_BASE && obj + layout[kind].size <= HEAP_BASE + kernel_heap_size();
}

// Every object read still the flag it was (a new game or a load can lay the heap out again)
static bool index_holds(void) {
    for (int i = 0; i < N_ENTRY; i++) {
        int k = entry_kind(i);
        for (int c = 0; c < COPIES && objs[i][c]; c++) {
            uint64_t o = objs[i][c];
            if (!obj_there(o, k) || rd64(o) != vt_kind[k] || rd32(o + layout[k].hash) != entry_hash(i)) return false;
        }
    }
    return true;
}

// A flag's value: set in any copy (a bool), the largest (an s32)
static uint32_t flag_value(int e) {
    int k = entry_kind(e);
    uint32_t v = 0;
    for (int c = 0; c < COPIES && objs[e][c]; c++) {
        uint32_t x = k == K_BOOL ? rd8(objs[e][c] + layout[k].value) & 1 : rd32(objs[e][c] + layout[k].value);
        if (x > v) v = x;
    }
    return v;
}

// The class most of a kind's hits share; keeps those hits as the objects. A flag not found takes what it is of out of
// ok (COLLECT_KINDS: the towers).
static void vote(int kind, bool ok[COLLECT_KINDS + 1]) {
    typedef struct { uint64_t vt; int n; } Tally;
    Tally t[16];
    int nt = 0, best = -1, flags = 0;
    for (int i = 0; i < N_ENTRY; i++) {
        if (entry_kind(i) != kind || !entry_used(i)) continue;
        flags++;
        for (int h = 0; h < nhits[i]; h++) {
            int j = 0;
            while (j < nt && t[j].vt != hits[i][h].vt) j++;
            if (j == nt && nt < COUNT(t)) t[nt++] = (Tally){hits[i][h].vt, 0};
            if (j < nt) t[j].n++;
        }
    }
    for (int j = 0; j < nt; j++)
        if (best < 0 || t[j].n > t[best].n) best = j;
    vt_kind[kind] = best < 0 ? 0 : t[best].vt;
    int missing = 0, extra = 0;
    for (int i = 0; i < N_ENTRY; i++) {
        if (entry_kind(i) != kind || !entry_used(i)) continue;
        int c = 0;
        for (int h = 0; h < nhits[i]; h++)
            if (hits[i][h].vt == vt_kind[kind]) {
                if (c < COPIES) objs[i][c++] = hits[i][h].obj;
                else extra++;
            }
        if (!c) missing++, ok[entry_of(i)] = false;
    }
    if (missing)
        LOG("[collect] %s flags: class %llx, %d hits for %d flags, %d not found, %d more copies\n",
            kind == K_BOOL ? "bool" : "s32", (unsigned long long)vt_kind[kind], best < 0 ? 0 : t[best].n, flags, missing, extra);
}

// One pass over the heap: every flag object of the table, by its class and hash. False: nothing to show yet (no tower's
// flags, or no kind's). A kind whose flags aren't all there, or don't read as expected, is left out of in_index.
static bool build_index(void) {
    uint64_t lo = HEAP_BASE, hi = HEAP_BASE + kernel_heap_size(), a, e;
    indexed = false;
    memset(nhits, 0, sizeof nhits);
    memset(objs, 0, sizeof objs);
    uint64_t t0 = plat_now_ns();
    for (uint64_t at = lo; !stopping() && plat_committed_range(at, hi, &a, &e); at = e)
        for (uint64_t p = (a + 7) & ~7ull; p + layout[K_BOOL].size <= e; p += 8) {
            uint64_t vt = rd64(p);
            if (!in_main(vt)) continue;
            for (int k = 0; k < 2; k++) {
                if (p + layout[k].size > e) continue;
                int i = key_find(rd32(p + layout[k].hash));
                if (i >= 0 && entry_kind(i) == k && nhits[i] < CANDIDATES) hits[i][nhits[i]++] = (Hit){p, vt};
            }
        }
    if (stopping()) return false;
    bool ok[COLLECT_KINDS + 1];
    for (int k = 0; k < COLLECT_KINDS; k++) ok[k] = tab.have[k];
    ok[COLLECT_KINDS] = true;
    vote(K_BOOL, ok);
    vote(K_S32, ok);
    if (!ok[COLLECT_KINDS]) return false;
    if (ok[COLLECT_KOROK]) {
        uint32_t total = flag_value(E_TOTAL), found = 0;
        for (int i = 0; i < N_KOROK; i++) found += flag_value(i) != 0;
        // The game's count can run a little ahead of its flags: a save of #1478 holds 50 Korok flags set and
        // HiddenKorok_Number 52, in the save file itself as in memory. So a few more counted than read is that save's
        // own state; fewer counted than read, or far more, is a reading gone wrong.
        if (found > total || total - found > KOROK_COUNT_SLACK) {
            LOG("[collect] %u Koroks read as found, the game counts %u: not shown\n", (unsigned)found, (unsigned)total);
            ok[COLLECT_KOROK] = false;
        } else if (found != total)
            LOG("[collect] %u Koroks read as found, the game counts %u (the save's own count runs ahead)\n",
                (unsigned)found, (unsigned)total);
    }
    int n = 0;
    for (int k = 0; k < COLLECT_KINDS; k++) n += in_index[k] = ok[k];
    // (a kind left out: its objects aren't read, and the index holds without them)
    for (int i = 0; i < N_ENTRY; i++)
        if (!ok[entry_of(i)]) memset(objs[i], 0, sizeof objs[i]);
    if (!n) return false;
    LOG("[collect] flags read (%.1f s)\n", (double)(plat_now_ns() - t0) / 1e9);
    return indexed = true;
}

// Every kind the table has is in the index (else it's tried again, as after a failed pass)
static bool index_whole(void) {
    for (int k = 0; k < COLLECT_KINDS; k++)
        if (tab.have[k] && !in_index[k]) return false;
    return true;
}

static void read_counts(CollectRead *out) {
    memset(out, 0, sizeof *out);
    CollectCounts *all = &out->counts[COLLECT_REGIONS];
    for (int i = 0; i <= COLLECT_REGIONS; i++) memcpy(out->counts[i].have, in_index, sizeof in_index);
    for (int i = 0; in_index[COLLECT_KOROK] && i < N_KOROK; i++) {
        CollectCounts *r = &out->counts[tab.korok[i].region];
        bool got = out->korok_got[i] = flag_value(i) != 0;
        r->koroks_total++, all->koroks_total++;
        r->koroks += got, all->koroks += got;
    }
    for (int i = 0; in_index[COLLECT_SHRINE] && i < N_SHRINE; i++) {
        CollectCounts *r = &out->counts[tab.shrine[i].region];
        bool cleared = flag_value(E_CLEARED + i) != 0, found = out->shrine_found[i] = cleared || flag_value(E_FOUND + i);
        out->shrine_cleared[i] = cleared;
        r->shrines_total++, all->shrines_total++;
        r->shrines_found += found, all->shrines_found += found;
        r->shrines_cleared += cleared, all->shrines_cleared += cleared;
    }
    for (int i = 0; in_index[COLLECT_BOSS] && i < N_BOSS; i++) {
        CollectCounts *r = &out->counts[tab.boss[i].region];
        bool got = out->boss_got[i] = flag_value(E_BOSS + i) != 0;
        r->bosses_total++, all->bosses_total++;
        r->bosses += got, all->bosses += got;
    }
    for (int i = 0; in_index[COLLECT_CHEST] && i < N_CHEST; i++) {
        CollectCounts *r = &out->counts[tab.chest[i].region];
        bool got = out->chest_got[i] = flag_value(E_CHEST + i) != 0;
        r->chests_total++, all->chests_total++;
        r->chests += got, all->chests += got;
    }
    for (int i = 0; in_index[COLLECT_FAIRY] && i < N_FAIRY; i++) out->fairy_got[i] = flag_value(E_FAIRY + i) != 0;
    for (int i = 0; in_index[COLLECT_MEMORY] && i < N_MEMORY; i++) out->memory_got[i] = flag_value(E_MEMORY + i) != 0;
    for (int i = 0; in_index[COLLECT_STABLE] && i < N_STABLE; i++) out->stable_got[i] = flag_value(E_STABLE + i) != 0;
    for (int i = 0; i < N_TOWER; i++) out->counts[i].tower = flag_value(E_TOWER + i) != 0;
}

static void set_state(CollectState s, const CollectRead *c) {
    pthread_mutex_lock(&lock);
    state = s;
    if (c) last = *c;
    pthread_mutex_unlock(&lock);
}

// ---- the regions' names, by text language (kept: a name given out stays valid)
typedef struct { char folder[8]; CollectNames of; } RegionNames;
static RegionNames *names[32];  // under lock
static int nnames;
static unsigned names_gen;      // under lock: one more for each language added

static RegionNames *names_find(const char *folder) {
    for (int i = 0; i < nnames; i++)
        if (!strcmp(names[i]->folder, folder)) return names[i];
    return NULL;
}

// The table, the first time; then the regions' names in the game's text language, the first time in that language
// (each once, also when the files lack them)
static void table_ready(void) {
    if (!__atomic_load_n(&table_state, __ATOMIC_ACQUIRE)) {
        uint64_t t0 = plat_now_ns();
        bool ok = collect_table_build(&tab);
        if (!ok && !fs_game_files_open()) return;  // (a reboot closed the files under it: again once they are open)
        if (ok) {
            for (int i = 0; i < N_ENTRY; i++)
                if (entry_used(i)) keys[nkeys++] = (Key){entry_hash(i), (uint16_t)i};
            qsort(keys, nkeys, sizeof *keys, key_cmp);
            static const char *const what[COLLECT_KINDS] = {"Korok seeds", "shrines", "mini-bosses", "treasure chests", "stables",
                                                            "great fairies", "memories"};
            static const int total[COLLECT_KINDS] = {N_KOROK, N_SHRINE, N_BOSS, N_CHEST, N_STABLE, N_FAIRY, N_MEMORY};
            for (int k = 0; k < COLLECT_KINDS; k++)
                if (tab.have[k]) LOG("[collect] %d %s from the game files\n", total[k], what[k]);
                else LOG("[collect] the game files don't have the %d %s as expected (a mod?): no hints for them\n", total[k], what[k]);
            LOG("[collect] the game files read (%.2f s)\n", (double)(plat_now_ns() - t0) / 1e9);
        } else
            LOG("[collect] the game files don't have the towers, or anything to find, as expected: no hints\n");
        __atomic_store_n(&table_state, ok ? 1 : -1, __ATOMIC_RELEASE);
    }
    const char *folder = language_text_folder();
    pthread_mutex_lock(&lock);
    bool have = table_state < 0 || names_find(folder) || nnames == COUNT(names);
    pthread_mutex_unlock(&lock);
    if (have) return;
    RegionNames *n = calloc(1, sizeof *n);
    if (!n) return;
    snprintf(n->folder, sizeof n->folder, "%s", folder);
    collect_table_names(&tab, folder, &n->of);
    pthread_mutex_lock(&lock);
    names[nnames++] = n, names_gen++;
    pthread_mutex_unlock(&lock);
}

static void *collect_thread(void *arg) {
    (void)arg;
    static CollectRead read;
    uint64_t failed_at = 0, retry_ms = COLLECT_RESCAN_MS;
    pthread_mutex_lock(&lock);
    while (!stop_req) {
        bool asked = plat_now_ns() < asked_until;
        pthread_mutex_unlock(&lock);
        bool early = settings_collectibles_map() && !table_state;  // (the option on: the table before the map asks)
        if ((asked || early) && fs_game_files_open()) table_ready();
        if (asked && table_state > 0 && kernel_heap_size()) {
            if (indexed && !index_holds()) indexed = false;  // (the flags moved: read the heap again)
            if ((!indexed || !index_whole()) && (!failed_at || plat_now_ns() - failed_at >= retry_ms * 1000000ull)) {
                if (!failed_at) set_state(COLLECT_READING, NULL);  // (a retry keeps saying it failed until it works)
                else if (retry_ms < COLLECT_RESCAN_MAX_MS) retry_ms *= 2;
                bool some = build_index();
                failed_at = some && index_whole() ? 0 : plat_now_ns();
                if (!some && !stopping()) set_state(COLLECT_NOT_FOUND, NULL);
                if (!failed_at) retry_ms = COLLECT_RESCAN_MS;
            }
            if (indexed) {
                read_counts(&read);
                set_state(COLLECT_READY, &read);
            }
        }
        // asked, or the table still to build early: again in COLLECT_POLL_MS; else asleep until collectibles_poll asks
        // (or a reboot)
        pthread_mutex_lock(&lock);
        if (plat_now_ns() < asked_until || (settings_collectibles_map() && !table_state)) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            long long ns = until.tv_nsec + COLLECT_POLL_MS * 1000000LL;
            until.tv_sec += (time_t)(ns / 1000000000LL), until.tv_nsec = (long)(ns % 1000000000LL);
            while (!stop_req && !poked && pthread_cond_timedwait(&wake, &lock, &until) != ETIMEDOUT) {}
        } else
            while (!stop_req && !poked) pthread_cond_wait(&wake, &lock);
        poked = false;
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

CollectState collectibles_poll(void) {
    if (!running || __atomic_load_n(&table_state, __ATOMIC_ACQUIRE) < 0) return COLLECT_NO_TABLE;
    pthread_mutex_lock(&lock);
    bool idle = plat_now_ns() >= asked_until;
    asked_until = plat_now_ns() + COLLECT_ASK_MS * 1000000ull;
    if (idle) poked = true, pthread_cond_signal(&wake);  // (shown again: read now, not at the next poll)
    CollectState s = state;
    pthread_mutex_unlock(&lock);
    return s;
}

int collectibles_region_at(float x, float z) {
    return __atomic_load_n(&table_state, __ATOMIC_ACQUIRE) > 0 ? collect_table_region(&tab, x, z) : -1;
}

const char *collectibles_region_name(int region) {
    if (region < 0 || region >= COLLECT_REGIONS) return NULL;
    const char *folder = language_text_folder();
    pthread_mutex_lock(&lock);
    RegionNames *n = names_find(folder);
    pthread_mutex_unlock(&lock);
    return n && n->of.region[region][0] ? n->of.region[region] : NULL;
}

const char *collectibles_place_name(const CollectPlace *p) {
    if (p->kind == ATLAS_TOWER) return collectibles_region_name(p->of);
    if (p->kind != COLLECT_SHRINE && p->kind != COLLECT_STABLE) return NULL;
    const char *folder = language_text_folder();
    pthread_mutex_lock(&lock);
    RegionNames *n = names_find(folder);
    pthread_mutex_unlock(&lock);
    const char *name = !n ? "" : p->kind == COLLECT_SHRINE ? n->of.shrine[p->of] : n->of.stable[p->of];
    return name[0] ? name : NULL;
}

unsigned collectibles_names_generation(void) {
    pthread_mutex_lock(&lock);
    unsigned g = names_gen;
    pthread_mutex_unlock(&lock);
    return g;
}

bool collectibles_counts(int region, CollectCounts *out) {
    if (region < -1 || region >= COLLECT_REGIONS) return false;
    pthread_mutex_lock(&lock);
    bool ok = state == COLLECT_READY;
    if (ok) *out = last.counts[region < 0 ? COLLECT_REGIONS : region];
    pthread_mutex_unlock(&lock);
    return ok;
}

int collectibles_missing(CollectPoint *out, int max) {
    int n = 0;
    pthread_mutex_lock(&lock);
    if (state == COLLECT_READY) {
        const bool *have = last.counts[COLLECT_REGIONS].have;
        for (int i = 0; have[COLLECT_KOROK] && i < N_KOROK && n < max; i++) {
            const CollectActor *k = &tab.korok[i];
            if (!last.korok_got[i] && last.counts[k->region].tower)
                out[n++] = (CollectPoint){k->x, k->z, COLLECT_KOROK, k->flag};
        }
        for (int i = 0; have[COLLECT_SHRINE] && i < N_SHRINE && n < max; i++) {
            const CollectShrine *sh = &tab.shrine[i];
            if (!last.shrine_found[i] && last.counts[sh->region].tower)
                out[n++] = (CollectPoint){sh->x, sh->z, COLLECT_SHRINE, sh->found};
        }
        for (int i = 0; have[COLLECT_BOSS] && i < N_BOSS && n < max; i++) {
            const CollectActor *b = &tab.boss[i];
            if (!last.boss_got[i] && last.counts[b->region].tower)
                out[n++] = (CollectPoint){b->x, b->z, COLLECT_BOSS, b->flag};
        }
        for (int i = 0; have[COLLECT_CHEST] && i < N_CHEST && n < max; i++) {
            const CollectActor *c = &tab.chest[i];
            if (!last.chest_got[i] && last.counts[c->region].tower)
                out[n++] = (CollectPoint){c->x, c->z, COLLECT_CHEST, c->flag};
        }
    }
    pthread_mutex_unlock(&lock);
    return n;
}

int collectibles_places(CollectPlace *out, int max) {
    int n = 0;
    pthread_mutex_lock(&lock);
    if (state == COLLECT_READY) {
        const bool *have = last.counts[COLLECT_REGIONS].have;
        const struct { CollectKind kind; const CollectActor *at; const bool *got; int n; } list[] = {
            {COLLECT_KOROK, tab.korok, last.korok_got, N_KOROK},
            {COLLECT_BOSS, tab.boss, last.boss_got, N_BOSS},
            {COLLECT_CHEST, tab.chest, last.chest_got, N_CHEST},
            {COLLECT_FAIRY, tab.fairy, last.fairy_got, N_FAIRY},
            {COLLECT_MEMORY, tab.memory, last.memory_got, N_MEMORY},
        };
        for (int k = 0; k < COUNT(list); k++)
            for (int i = 0; have[list[k].kind] && i < list[k].n && n < max; i++) {
                const CollectActor *a = &list[k].at[i];
                out[n++] = (CollectPlace){a->x, a->z, list[k].kind, list[k].got[i] ? PLACE_DONE : PLACE_LEFT, 0, last.counts[a->region].tower};
            }
        for (int i = 0; have[COLLECT_SHRINE] && i < N_SHRINE && n < max; i++) {
            const CollectShrine *sh = &tab.shrine[i];
            out[n++] = (CollectPlace){sh->x, sh->z, COLLECT_SHRINE,
                                      last.shrine_cleared[i] ? PLACE_DONE : last.shrine_found[i] ? PLACE_FOUND : PLACE_LEFT,
                                      (uint8_t)i, last.counts[sh->region].tower};
        }
        for (int i = 0; have[COLLECT_STABLE] && i < N_STABLE && n < max; i++) {
            const CollectStable *st = &tab.stable[i];
            out[n++] = (CollectPlace){st->x, st->z, COLLECT_STABLE, last.stable_got[i] ? PLACE_DONE : PLACE_LEFT, (uint8_t)i,
                                      last.counts[st->region].tower};
        }
        for (int i = 0; i < N_TOWER && n < max; i++) {
            bool on = last.counts[i].tower;
            out[n++] = (CollectPlace){tab.tower_x[i], tab.tower_z[i], ATLAS_TOWER, on ? PLACE_DONE : PLACE_LEFT, (uint8_t)i, on};
        }
    }
    pthread_mutex_unlock(&lock);
    return n;
}

bool collectibles_nearest_shrine(const float from[3], float to[3]) {
    float best = -1;
    pthread_mutex_lock(&lock);
    if (state == COLLECT_READY && last.counts[COLLECT_REGIONS].have[COLLECT_SHRINE])
        for (int i = 0; i < N_SHRINE; i++) {
            const CollectShrine *sh = &tab.shrine[i];
            float dx = sh->x - from[0], dy = sh->y - from[1], dz = sh->z - from[2], d = dx * dx + dy * dy + dz * dz;
            if (last.shrine_found[i] || (best >= 0 && d >= best)) continue;
            best = d, to[0] = sh->x, to[1] = sh->y, to[2] = sh->z;
        }
    pthread_mutex_unlock(&lock);
    return best >= 0;
}

// collectibles: the counts, all of Hyrule and by region, and the towers activated (the first time: a few seconds to read
// them)
static void cmd_collectibles(int argc, char **argv, ControlReply *r) {
    (void)argc; (void)argv;
    CollectState s = collectibles_poll();
    if (s == COLLECT_NO_TABLE) {
        control_fail(r, "collectibles: the game files don't have them as expected (the log says why)");
        return;
    }
    control_field_str(r, "state", s == COLLECT_READY ? "ready" : s == COLLECT_READING ? "reading" : "not_found");
    if (s == COLLECT_READING) { control_text(r, "Reading the game's records: ask again in a moment"); return; }
    if (s == COLLECT_NOT_FOUND) { control_text(r, "The game's records couldn't be read (the log says why)"); return; }
    char towers[512] = "";  // the regions whose tower is activated (named in the game's language)
    for (int i = -1; i < COLLECT_REGIONS; i++) {
        CollectCounts c;
        if (!collectibles_counts(i, &c)) break;
        char region[16];
        const char *name = collectibles_region_name(i);
        if (i >= 0 && !name) snprintf(region, sizeof region, "Region %d", i), name = region;
        if (i >= 0 && c.tower) {
            size_t at = strlen(towers);
            snprintf(towers + at, sizeof towers - at, "%s%s", at ? ", " : "", name);
        }
        if (i < 0) {
            if (c.have[COLLECT_KOROK]) control_field_int(r, "koroks", c.koroks);
            if (c.have[COLLECT_SHRINE]) control_field_int(r, "shrines_found", c.shrines_found);
            if (c.have[COLLECT_SHRINE]) control_field_int(r, "shrines_cleared", c.shrines_cleared);
            if (c.have[COLLECT_BOSS]) control_field_int(r, "bosses", c.bosses);
            if (c.have[COLLECT_CHEST]) control_field_int(r, "chests", c.chests);
        }
        control_text(r, "%s: %d/%d Koroks, %d/%d shrines found, %d cleared, %d/%d mini-bosses, %d/%d chests%s",
                     i < 0 ? "All of Hyrule" : name, c.koroks, c.koroks_total, c.shrines_found, c.shrines_total,
                     c.shrines_cleared, c.bosses, c.bosses_total, c.chests, c.chests_total,
                     i >= 0 && c.tower ? ", tower activated" : "");
    }
    control_field_str(r, "towers", towers);
}

// (runtime/control_game.c: developer mode only, as the other cheats' commands)
void collectibles_control_init(void) {
    static const ControlCmd cmds[] = {
        {"collectibles", "", "Cheat: the Korok seeds, shrines, mini-bosses and chests done, all of Hyrule and by region, and the towers activated",
         cmd_collectibles, 0},
    };
    control_register(cmds, 1);
}

void collectibles_start(void) {
    if (running) return;
    stop_req = poked = false;
    if (pthread_create(&thread, NULL, collect_thread, NULL) == 0) running = true;
}

// Reboot: the thread is gone before the guest memory is reset under it; the next boot starts it again
RT_ON_RESET(collectibles_reset) {
    if (running) {
        pthread_mutex_lock(&lock);
        __atomic_store_n(&stop_req, true, __ATOMIC_RELAXED);
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&lock);
        pthread_join(thread, NULL);
        running = false;
    }
    indexed = false;
    vt_kind[0] = vt_kind[1] = 0;
    pthread_mutex_lock(&lock);  // (the render thread may be in collectibles_poll)
    asked_until = 0;
    state = COLLECT_READING;  // (the table and the names stay)
    pthread_mutex_unlock(&lock);
}
