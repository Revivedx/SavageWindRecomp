// Achievements from the game's flags in its memory, while it runs (ach_live_update): no waiting for the next save.
//
// The game keeps each game data flag as an object on its heap (ksys::gdt, made once as it starts): a bool flag is 0x18
// bytes - +0 its class (vtable, in main), +0xb its value (bit 0), +0xc the crc32 of its name (the save's hash) - and an
// s32 flag 0x28 bytes - +0 its class, +0xc its initial value, +0x18 its value, +0x1c the hash. The classes are found
// from two flags every version has, IsGet_PlayerStole2 (bool) and MaxHartValue (s32); then every object of those
// classes on the heap is a flag. They are found once (again if one stops looking like a flag) and read every
// LIVE_POLL_MS into a save image (hash, value), which the achievements read like a save.
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "achievements.h"
#include "achievements_report.h"
#include "game_sites.h"
#include "kernel.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

#define LIVE_POLL_MS 500
#define BOOL_HASH 0xfe4d1501u  // crc32("IsGet_PlayerStole2")
#define S32_HASH 0x2906f327u   // crc32("MaxHartValue")

typedef struct { uint64_t obj; uint32_t hash; bool s32; } LiveFlag;

static pthread_t thread;
static pthread_mutex_t llock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lcond = PTHREAD_COND_INITIALIZER;
static bool running, stop_req;
static LiveFlag *flags;
static int n_flags;
static pthread_mutex_t flock_ = PTHREAD_MUTEX_INITIALIZER;  // (flags[] swapped by find_flags; read by ach_live_flag)
static uint64_t vt_bool, vt_s32;
// The text flags watched (ach_live_texts), each an array: one object of 0x178 bytes per entry - its class at +0, its
// text (a sead::FixedSafeString<64>: the text's address at +8, inside the object) at +0x118, the hash at +0x170
static const uint32_t k_texts[ACH_TEXTS] = {0xc247b696u, 0x71fe692eu};
static uint64_t texts[ACH_TEXTS][ACH_TEXT_MAX];
static int n_texts[ACH_TEXTS];
// The game keeps a second value for each flag, which some of its code reads (the map's entries as they are set up read
// the flag, and from then on this one): an object with its class at +0, the flag's object at +8 and for a bool the value
// at +0x10 (bit 0). The game copies a value there when its own code sets the flag. Only this flag's is looked for.
#define COPIED_HASH 0xb1b7d4a0u
static uint64_t copied;

static uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }

static bool in_main(uint64_t v) { return v >= 0x7000000000ull && g_site.main_end && v < g_site.main_end && !(v & 7); }

// The class of the flag named by `hash`: its object has the hash at hash_at and its class at 0. Only the heap's
// committed ranges are read: a read of the rest would commit it (platform/windows.c lazy_commit), the whole heap's worth.
static uint64_t class_of(uint64_t lo, uint64_t hi, uint32_t hash, uint64_t hash_at) {
    uint64_t a, e;
    for (uint64_t at = lo; plat_committed_range(at, hi, &a, &e); at = e)
        for (uint64_t p = ((a + 7) & ~7ull) + hash_at; p + 4 <= e; p += 8) {
            if (rd32(p) != hash) continue;
            uint64_t vt = rd64(p - hash_at);
            if (in_main(vt)) return vt;
        }
    return 0;
}

// Hash order; two objects with one hash (none known) in heap order, so the first is the one a scan of the heap finds
static int by_hash(const void *a, const void *b) {
    const LiveFlag *x = a, *y = b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    return (x->obj > y->obj) - (x->obj < y->obj);
}

// The text of a watched text flag's object, NULL if it isn't one (any more)
static const char *text_of(uint64_t obj, uint32_t hash) {
    uint64_t s = rd64(obj + 0x120);
    if (!in_main(rd64(obj)) || rd32(obj + 0x170) != hash || s < obj + 0x118 || s >= obj + 0x170) return NULL;
    return (const char *)(uintptr_t)s;
}

// The second value's object of the flag at `obj`, 0: not found
static uint64_t copy_of(uint64_t lo, uint64_t hi, uint64_t obj) {
    uint64_t a, e;
    for (uint64_t at = lo; plat_committed_range(at, hi, &a, &e); at = e)
        for (uint64_t p = (a + 7) & ~7ull; p + 0x18 <= e; p += 8)
            if (rd64(p + 8) == obj && in_main(rd64(p))) return p;
    return 0;
}

// Every bool and s32 flag object on the heap, and the watched text flags
static bool find_flags(void) {
    uint64_t lo = HEAP_BASE, hi = HEAP_BASE + kernel_heap_size();
    if (hi <= lo) return false;
    if (!vt_bool) vt_bool = class_of(lo, hi, BOOL_HASH, 0xc);
    if (!vt_s32) vt_s32 = class_of(lo, hi, S32_HASH, 0x1c);
    if (!vt_bool || !vt_s32) return false;
    int cap = 1 << 15, n = 0;
    LiveFlag *f = malloc(sizeof *f * cap);
    uint64_t a, e, text[ACH_TEXTS][ACH_TEXT_MAX];
    int nt[ACH_TEXTS] = {0};
    for (uint64_t at = lo; f && plat_committed_range(at, hi, &a, &e); at = e)
        for (uint64_t p = (a + 7) & ~7ull; p + 0x28 <= e && f; p += 8) {
            uint64_t v = rd64(p);
            if (v != vt_bool && v != vt_s32) {
                if (!in_main(v) || p + 0x178 > e) continue;
                uint32_t h = rd32(p + 0x170);
                for (int t = 0; t < ACH_TEXTS; t++)
                    if (h == k_texts[t] && text_of(p, h) && nt[t] < ACH_TEXT_MAX) text[t][nt[t]++] = p;
                continue;
            }
            if (n == cap) {
                LiveFlag *g = realloc(f, sizeof *f * (cap *= 2));
                if (!g) free(f);
                f = g;
                if (!f) break;
            }
            f[n++] = (LiveFlag){p, rd32(p + (v == vt_s32 ? 0x1c : 0xc)), v == vt_s32};
        }
    if (!f || n < 1000) { free(f); return false; }
    qsort(f, (size_t)n, sizeof *f, by_hash);  // (the image in hash order: ach_save_get bisects it, 47k flags)
    uint64_t copy = 0;
    for (int i = 0; i < n && !copy; i++)
        if (f[i].hash == COPIED_HASH && !f[i].s32) copy = copy_of(lo, hi, f[i].obj);
    pthread_mutex_lock(&flock_);
    free(flags);
    flags = f, n_flags = n, copied = copy;
    memcpy(texts, text, sizeof texts), memcpy(n_texts, nt, sizeof n_texts);
    pthread_mutex_unlock(&flock_);
    LOG("[achievements] %d game data flags in memory, read every %d ms\n", n, LIVE_POLL_MS);
    return true;
}

static bool still_flags(void) {  // (a sample: the heap may be laid out again, a new run of the game)
    for (int i = 0; i < n_flags; i += n_flags / 16 + 1) {
        const LiveFlag *f = &flags[i];
        if (rd64(f->obj) != (f->s32 ? vt_s32 : vt_bool) || rd32(f->obj + (f->s32 ? 0x1c : 0xc)) != f->hash) return false;
    }
    return n_flags > 0;
}

static void *live_thread(void *arg) {
    (void)arg;
    uint8_t *img = NULL;
    size_t cap = 0;
    int img_n = 0;  // (the flags img holds: the previous look's, for SAVAGEWIND_LOG_FLAGS)
    pthread_mutex_lock(&llock);
    while (!stop_req) {
        pthread_mutex_unlock(&llock);
        bool enabled = g_settings.achievements;
        ach_set_enabled(enabled);
        ach_sync_blocked();
        bool ok = n_flags && still_flags();
        if (!ok) ok = find_flags();
        if (ok) {
            // SAVAGEWIND_LOG_FLAGS=1: each flag that changes from one look to the next (crc32 of its name: tools'
            // flag lists name it), to find what an action in the game sets
            static int log_flags = -1;
            if (log_flags < 0) log_flags = getenv("SAVAGEWIND_LOG_FLAGS") && strcmp(getenv("SAVAGEWIND_LOG_FLAGS"), "0");
            if (enabled || log_flags) {
                size_t n = 0xC + 8 * (size_t)n_flags;
                if (n > cap) img = realloc(img, cap = n);
                if (img) {
                    bool same = log_flags && n == cap && img_n == n_flags;
                    memset(img, 0, 0xC);
                    for (int i = 0; i < n_flags; i++) {
                        const LiveFlag *f = &flags[i];
                        uint32_t v = f->s32 ? rd32(f->obj + 0x18) : (*(volatile uint8_t *)(uintptr_t)(f->obj + 0xb) & 1), old;
                        memcpy(&old, img + 0xC + 8 * i + 4, 4);
                        if (same && old != v) LOG("[flags] %08x: %d -> %d\n", f->hash, (int)old, (int)v);
                        memcpy(img + 0xC + 8 * i, &f->hash, 4);
                        memcpy(img + 0xC + 8 * i + 4, &v, 4);
                    }
                    img_n = n_flags;
                    if (enabled) {
                        AchSave s = {img, n, true};  // (flags[] is in hash order: find_flags)
                        int fresh = ach_live_update(&s, time(NULL));
                        if (fresh > 0) ach_autosave_wanted();  // (#1275)
                        if (fresh) LOG("[achievements] %d new from the game's flags\n", fresh);
                    }
                }
            }
        }
        ach_rewards_tick();  // (achievements_rewards.c: what the save being played has earned, or clears pending state when off)
        ach_report_tick();  // (achievements_report.c)
        pthread_mutex_lock(&llock);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        long long ns = until.tv_nsec + (ok ? LIVE_POLL_MS : 3000) * 1000000LL;  // (not there yet: the game is starting)
        until.tv_sec += (time_t)(ns / 1000000000LL), until.tv_nsec = (long)(ns % 1000000000LL);
        while (!stop_req && pthread_cond_timedwait(&lcond, &llock, &until) != ETIMEDOUT) {}
    }
    pthread_mutex_unlock(&llock);
    free(img);
    return NULL;
}

// One game data flag in the game's memory, by the crc32 of its name (runtime/game_flags.c: the game's own options):
// its object and kind, checked to still be that flag. false: not found yet (the game is starting), or gone.
bool ach_live_flag(uint32_t hash, uint64_t *obj, bool *s32) {
    pthread_mutex_lock(&flock_);
    int lo = 0, hi = n_flags - 1, at = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (flags[mid].hash == hash) { at = mid; break; }
        if (flags[mid].hash < hash) lo = mid + 1;
        else hi = mid - 1;
    }
    LiveFlag f = at >= 0 ? flags[at] : (LiveFlag){0, 0, false};
    pthread_mutex_unlock(&flock_);
    if (at < 0 || rd64(f.obj) != (f.s32 ? vt_s32 : vt_bool) || rd32(f.obj + (f.s32 ? 0x1c : 0xc)) != hash) return false;
    *obj = f.obj, *s32 = f.s32;
    return true;
}

bool ach_live_copy(uint64_t obj, uint64_t *copy) {
    pthread_mutex_lock(&flock_);
    uint64_t c = copied;
    pthread_mutex_unlock(&flock_);
    if (!c || rd64(c + 8) != obj || !in_main(rd64(c))) return false;
    *copy = c;
    return true;
}

int ach_live_texts(int which, char out[ACH_TEXT_MAX][64]) {
    int n = 0;
    pthread_mutex_lock(&flock_);
    for (int i = 0; which >= 0 && which < ACH_TEXTS && i < n_texts[which]; i++) {
        const char *s = text_of(texts[which][i], k_texts[which]);
        if (!s) { n = 0; break; }
        snprintf(out[n++], 64, "%.63s", s);
    }
    pthread_mutex_unlock(&flock_);
    return n;
}

int64_t ach_live_play_seconds(void) {
    static uint32_t hash;
    if (!hash) hash = ach_crc32("PlayReport_PlayTime");
    uint64_t obj = 0;
    bool s32 = false;
    if (!ach_live_flag(hash, &obj, &s32) || !s32) return -1;
    int32_t sec = (int32_t)rd32(obj + 0x18);
    return sec >= 0 && sec < 100000 * 3600 ? (int64_t)sec : -1;
}

void ach_live_start(void) {
    if (running || getenv("SAVAGEWIND_NO_LIVE_ACH")) return;
    stop_req = false;
    if (pthread_create(&thread, NULL, live_thread, NULL) == 0) running = true;
}

void ach_live_stop(void) {
    if (!running) return;
    pthread_mutex_lock(&llock);
    stop_req = true;
    pthread_cond_signal(&lcond);
    pthread_mutex_unlock(&llock);
    pthread_join(thread, NULL);
    running = false;
}
