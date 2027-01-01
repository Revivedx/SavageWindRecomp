// The thread that watches the save folder for game_data.sav changes and feeds them to ach_update (runtime/achievements.h).
//
// The game writes a save in pieces, so a file is only read once its size and time stayed the same for two looks (2 s
// apart). Every game_data.sav under the save folder is read; each keeps its own achievements (runtime/achievements.h).
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "achievements.h"

#ifdef ACH_STANDALONE  // (tools/test_achievements.sh)
#define LOG(...) fprintf(stderr, __VA_ARGS__)
static bool watch_enabled(void) { return ach_enabled(); }
bool ach_cheats_active(void) { return false; }
bool ach_paused_by_cheats(void) { return false; }
void ach_cheat_used(void) {}
bool ach_cheats_were_used(void) { return false; }
void ach_sync_blocked(void) {}
#else
#include <stdatomic.h>
#include "hle.h"
#include "rt.h"
#include "achievements_report.h"
#include "settings.h"
static atomic_bool g_cheats_latched;
RT_ON_RESET(ach_cheats_reset) { atomic_store(&g_cheats_latched, false); }
bool ach_cheats_active(void) {
    return g_settings.god_mode || g_settings.game_speed < 100 || g_settings.no_enemy_regen || g_settings.show_all_places ||
           g_settings.one_hit_kill || g_settings.infinite_stamina ||
           g_settings.infinite_arrows || g_settings.infinite_rupees || g_settings.no_weapon_wear ||
           g_settings.weapon_wear < 100 || g_settings.no_fall_damage || g_settings.health_regen ||
           g_settings.free_sprint || g_settings.cook_great_success || g_settings.rune_no_cd ||
           g_settings.champion_no_cd ||
           g_settings.resist_heat || g_settings.resist_cold || g_settings.resist_fire || g_settings.resist_ice ||
           g_settings.resist_shock ||
           g_settings.run_speed > 100 || g_settings.sprint_speed > 100 || g_settings.swim_speed > 100 || g_settings.climb_speed > 100 ||
           g_settings.cryonis_blocks > 3 ||
           g_settings.horse_call_anywhere || g_settings.cycle_on_water || g_settings.enemies_chase_far ||
           g_settings.no_rain_slip ||
           g_settings.item_multiplier > 1 || g_settings.hero_soul_wind || g_settings.hero_soul_electric ||
           g_settings.hero_soul_fire || g_settings.hero_soul_water || g_settings.damage_taken < 100 ||
           g_settings.damage_dealt > 100 || g_settings.stamina_drain < 100 || g_settings.silent_link;
}
void ach_cheat_used(void) { atomic_store(&g_cheats_latched, true); }
bool ach_paused_by_cheats(void) { return g_settings.ach_pause_on_cheats && atomic_load(&g_cheats_latched); }
extern bool test_warp_active(void);
bool ach_cheats_were_used(void) { return atomic_load(&g_cheats_latched) || test_warp_active(); }
void ach_sync_blocked(void) {
    if (ach_cheats_active()) atomic_store(&g_cheats_latched, true);
    ach_set_blocked(test_warp_active() || ach_paused_by_cheats());
}
static bool watch_enabled(void) {
    ach_set_enabled(g_settings.achievements);
    ach_sync_blocked();
    return g_settings.achievements;
}
#endif

extern const char *g_save_dir;  // runtime/services/fs.c
bool test_warp_active(void);    // runtime/services/test_warp.c

#define POLL_MS 2000
#define MAX_FILES 32
#define MAX_SAVE (64u << 20)

typedef struct {
    char path[1024];
    time_t proc_mtime, pend_mtime;
    off_t proc_size, pend_size;
    bool seen, present, was_present;
} Watched;

static Watched files[MAX_FILES];
static int n_files;
static pthread_t thread;
static pthread_mutex_t wlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wcond = PTHREAD_COND_INITIALIZER;
static bool running, stop_req;

static Watched *slot_for(const char *path) {
    for (int i = 0; i < n_files; i++)
        if (!strcmp(files[i].path, path)) return &files[i];
    if (n_files >= MAX_FILES) return NULL;
    Watched *w = &files[n_files++];
    memset(w, 0, sizeof *w);
    snprintf(w->path, sizeof w->path, "%s", path);
    return w;
}

static void scan(const char *dir, int depth, void (*found)(const char *path, const struct stat *st)) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
        struct stat st;
        if (stat(p, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) scan(p, depth - 1, found);
        } else if (!strcmp(e->d_name, "game_data.sav")) {
            found(p, &st);
        }
    }
    closedir(d);
}

static bool read_all(const char *path, uint8_t **out, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || (unsigned long)sz > MAX_SAVE) { fclose(f); return false; }
    uint8_t *b = malloc((size_t)sz);
    bool ok = b && fread(b, 1, (size_t)sz, f) == (size_t)sz;
    fclose(f);
    if (!ok) { free(b); return false; }
    *out = b, *n = (size_t)sz;
    return true;
}

static void on_file(const char *path, const struct stat *st) {
    Watched *w = slot_for(path);
    if (!w) return;
    w->present = w->was_present = true;
    if (ach_wants_reread(path)) w->seen = false, w->pend_mtime = st->st_mtime, w->pend_size = st->st_size;  // (read it now)
    if (w->seen && st->st_mtime == w->proc_mtime && st->st_size == w->proc_size) return;  // nothing new
    if (st->st_mtime != w->pend_mtime || st->st_size != w->pend_size) {  // changed since the last look: wait one more
        w->pend_mtime = st->st_mtime, w->pend_size = st->st_size;
        return;
    }
    uint8_t *data;
    size_t n;
    w->proc_mtime = st->st_mtime, w->proc_size = st->st_size, w->seen = true;  // (tried: a bad file isn't retried until it changes)
    if (!read_all(path, &data, &n)) return;
    AchSave raw = {data, n}, s;
    uint8_t *sorted = ach_save_sort(&raw, &s);
    if (ach_save_ok(&s)) {
        int fresh = ach_update_at(path, &s, time(NULL), st->st_mtime);
        if (fresh) LOG("[achievements] %d new from %s\n", fresh, path);
    }
    free(sorted), free(data);
}

// What the game just wrote, read at once (before the game may load the save back: after Ganon's end it does at once)
// and judged on a thread of its own: the sort and the evaluation (about 10 ms for a 1 MB save) kept the game's saving
// thread waiting (#1022). One thread, in order, so an older save is never judged after a newer one.
typedef struct WroteJob { struct WroteJob *next; char *path; uint8_t *data; size_t n; time_t written; } WroteJob;
static WroteJob *wrote_head, *wrote_tail;
static pthread_mutex_t wrote_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wrote_cv = PTHREAD_COND_INITIALIZER;
static bool wrote_thread;

static void wrote_judge(WroteJob *j) {
    AchSave raw = {j->data, j->n}, s;
    uint8_t *sorted = ach_save_sort(&raw, &s);
    if (ach_save_ok(&s)) {
        int fresh = ach_update_played(j->path, &s, time(NULL), j->written);
        if (fresh) LOG("[achievements] %d new from %s (written by the game)\n", fresh, j->path);
    }
    free(sorted), free(j->data), free(j->path), free(j);
}

static void *wrote_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&wrote_lock);
        while (!wrote_head) pthread_cond_wait(&wrote_cv, &wrote_lock);
        WroteJob *j = wrote_head;
        wrote_head = j->next;
        if (!wrote_head) wrote_tail = NULL;
        pthread_mutex_unlock(&wrote_lock);
        wrote_judge(j);
    }
    return NULL;
}

void ach_game_wrote(const char *path) {
    if (!watch_enabled()) return;
    WroteJob *j = calloc(1, sizeof *j);
    if (!j) return;
    struct stat st;
    j->path = strdup(path);
    j->written = stat(path, &st) ? 0 : st.st_mtime;
    if (!j->path || !read_all(path, &j->data, &j->n)) { free(j->path), free(j); return; }
    pthread_mutex_lock(&wrote_lock);
    if (!wrote_thread) {
        pthread_t t;
        wrote_thread = pthread_create(&t, NULL, wrote_worker, NULL) == 0;
        if (wrote_thread) pthread_detach(t);
    }
    bool queued = wrote_thread;
    if (queued) {
        if (wrote_tail) wrote_tail->next = j;
        else wrote_head = j;
        wrote_tail = j;
        pthread_cond_signal(&wrote_cv);
    }
    pthread_mutex_unlock(&wrote_lock);
    if (!queued) wrote_judge(j);  // (no thread: judged here, as before)
}

// A save file that has vanished was deleted: its achievements go with it.
static void after_scan(void) {
    for (int i = 0; i < n_files; i++) {
        Watched *w = &files[i];
        if (w->present || !w->was_present) continue;
        w->was_present = false;
        w->seen = false, w->pend_mtime = 0, w->pend_size = 0;  // (a file that comes back is read again)
        ach_game_gone(w->path);
    }
    for (int i = 0; i < n_files; i++) files[i].present = false;  // (set again by the next look)
}

static void *watch_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&wlock);
    while (!stop_req) {
        pthread_mutex_unlock(&wlock);
        if (watch_enabled()) {
            scan(g_save_dir && *g_save_dir ? g_save_dir : "save", 4, on_file);
            after_scan();
        }
        pthread_mutex_lock(&wlock);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += POLL_MS / 1000;
        while (!stop_req && pthread_cond_timedwait(&wcond, &wlock, &until) != ETIMEDOUT) {}
    }
    pthread_mutex_unlock(&wlock);
    return NULL;
}

void ach_start(void) {
    if (running) return;
    watch_enabled();
    ach_state_load("achievements.txt");  // (the data root is the working directory)
    ach_sync_blocked();  // test warps / flag edits or active cheats pause unlocks
#ifndef ACH_STANDALONE
    ach_report_init();
#endif
    stop_req = false;
    if (pthread_create(&thread, NULL, watch_thread, NULL) == 0) running = true;
    ach_live_start();
}

void ach_stop(void) {
    if (!running) return;
    ach_live_stop();
    pthread_mutex_lock(&wlock);
    stop_req = true;
    pthread_cond_signal(&wcond);
    pthread_mutex_unlock(&wlock);
    pthread_join(thread, NULL);
    running = false;
}
