// Window glass among the game's meshes: the thread that reads the keys from the player's own model files, once, and
// the answer the ray tracer asks for (see rt_glass.h, rt_glass_keys.c).
//
// Only started with ray-traced shadows (raytrace.c). The first time it reads and unpacks every model file of the game
// image (about 700 MB packed, seconds to a quarter of a minute, at low priority, while the game already runs: until it
// is done glass stops the sun as it always did). The keys then go to a small file in the cache folder, with a number
// made of the model files' names and sizes, and later starts read that file instead; when the number no longer
// matches (an update, other game files) the files are read again.
//
// A model that a mod replaces is matched only if its glass shapes kept their index counts, vertex counts and first
// vertices; else its glass stops the sun, as before.
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../rt.h"
#include "../../services/archive.h"
#include "rt_glass.h"
#include "shaders.h"
#ifdef _WIN32
#include <windows.h>
#endif

bool fs_game_files_open(void);  // runtime/services/fs.c
uint8_t *fs_game_file(const char *path, size_t *out_n);
int fs_game_file_next(int k, const char *prefix, char *out, size_t cap, uint64_t *size);

static _Atomic(GlassKey *) ready;  // the sorted table, once it is read; never freed
static _Atomic uint32_t ready_n;

int rt_glass_is(uint32_t count, uint32_t used, uint32_t vcrc) {
    GlassKey *t = atomic_load_explicit(&ready, memory_order_acquire);
    if (!t) return 0;
    return rt_glass_has(t, atomic_load(&ready_n), count, used, vcrc) ? 2 : 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// (the models' own files: not their textures' files, and not the Mii parts, which have no windows and are many)
static bool model_file(const char *path) {
    size_t pl = strlen(path);
    return pl >= 7 && !strcmp(path + pl - 7, ".sbfres") && !strstr(path, ".Tex") && strncmp(path, "Model/UMii", 10);
}

static void publish(GlassKeys *t) {
    static GlassKey none;
    rt_glass_sort(t);
    atomic_store(&ready_n, t->n);
    atomic_store_explicit(&ready, t->k ? t->k : &none, memory_order_release);
}

static void *scan(void *arg) {
    (void)arg;
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
    while (!fs_game_files_open()) {
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
    }
    uint64_t t0 = now_ms(), mark = RT_GLASS_MARK0, size = 0, packed = 0;
    char path[512], cache[1024];
    for (int k = 0; (k = fs_game_file_next(k, "Model/", path, sizeof path, &size)) >= 0; k++)
        if (model_file(path)) mark = rt_glass_mark(mark, path, size);
    vk_cache_path(cache, sizeof cache, "rt_glass.bin");
    GlassKeys t = {0};
    int got = rt_glass_cache_load(cache, mark, &t);
    if (got == 1) {
        LOG("[rt] window glass: %u shapes known from %s\n", t.n, cache);
        publish(&t);
        return NULL;
    }
    int files = 0;
    bool whole = true;
    for (int k = 0; (k = fs_game_file_next(k, "Model/", path, sizeof path, &size)) >= 0; k++) {
        size_t zn = 0, n = 0;
        if (!model_file(path)) continue;
        uint8_t *z = fs_game_file(path, &zn), *d = z ? yaz0_unpack(z, zn, &n) : NULL;
        free(z);
        if (d) whole &= rt_glass_file_keys(&t, d, n), files++, packed += zn;
        free(d);
    }
    publish(&t);
    LOG("[rt] window glass: %u shapes found in %d model files (%llu MB) in %llu ms%s\n", t.n, files, (unsigned long long)(packed >> 20),
        (unsigned long long)(now_ms() - t0), got == 2 ? " (the model files are not the ones the kept list was made from)" : "");
    // (not kept when the image closed under the scan or memory ran out: the next start reads again)
    if (whole && files && fs_game_files_open() && !rt_glass_cache_save(cache, mark, t.k, t.n)) LOG("[rt] window glass: could not write %s\n", cache);
    return NULL;
}

void rt_glass_start(void) {
    static bool started;
    if (started) return;
    started = true;
    pthread_t th;
    if (!pthread_create(&th, NULL, scan, NULL)) pthread_detach(th);
}
