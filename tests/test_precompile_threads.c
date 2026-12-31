// Exercise the setup queues and watchdog with real pthreads, a synthetic compute archive and no Vulkan device.
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <SDL3/SDL_cpuinfo.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include "../runtime/platform.h"
#include "../runtime/nvn/vulkan/shaders.h"

static unsigned reject;
static const char *phase = "threads";
static int attempts, started, joined, detached, live, released, mutexes, conds, saves, rewarms, fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s, mask %02x line %d: %s\n", phase, reject, __LINE__, #c); fails++; } } while (0)

// The low four bits reject translation threads, the next four pipeline threads. Poison a failed
// slot so that even a broken implementation can't join or detach an arbitrary pthread.
static int launch(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    if (reject & (1u << attempts++)) {
        *t = 0;
        return EAGAIN;
    }
    int rc = pthread_create(t, attr, fn, arg);
    CHECK(rc == 0);
    if (!rc) started++;
    return rc;
}
static int join(pthread_t t, void **result) {
    CHECK(t != 0);
    if (!t) return ESRCH;
    int rc = pthread_join(t, result);
    CHECK(rc == 0);
    if (!rc) joined++;
    return rc;
}
static void release(void *p) { if (p) live--; free(p); }
static void *resize(void *p, size_t n) { if (!p) live++; return realloc(p, n); }
// Each dummy translator has its own guest-memory settings.
_Thread_local uint64_t test_base, test_size;
#define maxwell_gmem_base test_base
#define maxwell_gmem_size test_size
#define SDL_GetNumLogicalCPUCores() 4
#define pthread_create launch
#define pthread_join join
#define pthread_detach(t) ((void)detached++)
#define pthread_mutex_destroy(m) (mutexes += pthread_mutex_destroy(m) == 0)
#define pthread_cond_destroy(c) (conds += pthread_cond_destroy(c) == 0)
#define malloc(n) (live++, malloc(n))
#define calloc(n, s) (live++, calloc(n, s))
#define realloc resize
#define free release
#include "../runtime/nvn/vulkan/precompile.c"

enum { N = 8 };
static _Atomic int translated[N], built[N], noted;
// The part that is asked for again when only the memory the game has changed (record_part)
static const char *version = "test";
static bool kept, slow;
static int every_ms, build_ms, stop_after;  // (stop_after: setup stopped once that many were built)
static _Atomic int nbuilt, warming, held_translations, held_spirv, holds, let_go;
static ShaderPrecompile p;
static uint64_t third;  // (the third program's compile, as the crash handler names it)
#define READS_MEMORY(i) ((i) == 2 || (i) == 5)
static char dir[96];
VkG g_vk = {.dev = (VkDevice)(uintptr_t)1};
uint64_t rt_log_bytes, g_heap_max;
void (*rt_setup_crash_note)(void);
void rt_log_capped(void) {}
void plat_thread_background(void) {}
const char *rt_data_root(void) { return dir; }
bool rt_resource(const char *name, const char *dev, char *out, size_t n) { return false; }
void vk_cache_path(char *out, size_t n, const char *name) { snprintf(out, n, "%s/%s", dir, name); }
static const char *translator = "translator 1";
const char *vk_shader_version(void) { return translator; }
const char *vk_shader_version_full(void) { return version; }
bool vk_precompiled_cache_ok(void) { return true; }
bool vk_precompiled_cache_save(void) { return true; }
bool vk_precompiled_cache_kept(void) { return kept; }
int vk_precompiled_compiled(void) { return 0; }
int vk_compute_compiled(void) { return 0; }
bool vk_shader_cache_slow(void) { return slow; }
bool vk_pso_prewarm_running(void) { return atomic_load(&warming) > 0 && atomic_fetch_sub(&warming, 1) > 0; }
void vk_shader_cache_hold(const uint64_t *t, size_t nt, const uint64_t *s, size_t ns) {
    CHECK(!atomic_load(&warming));  // (the pre-warm lets go of what is held)
    for (size_t i = 0; i < nt; i++) CHECK(t[i] >= 100 && t[i] < 100 + N);
    for (size_t i = 0; i < ns; i++) CHECK(s[i] == t[i] + 100);
    held_translations = (int)nt, held_spirv = (int)ns, holds++;
}
void vk_shader_cache_let_go(void) { let_go++; }
bool vk_precompiled_shared(void) { return false; }
void vk_pipeline_cache_save(void) { saves++; }
int vk_cache_save_every_ms(void) { return every_ms; }
int vk_keylog_read(VkKeyLogEntry **out) { *out = NULL; return 0; }
void vk_keylog_flush(void) {}
uint32_t vk_sph_inputs(const uint8_t *code, int stage) { return 0; }
void vk_key_normalize(const uint8_t *code, int stage, ShaderKey *key) {}
int vk_precompile_one(const uint8_t *code, size_t size, int stage, const ShaderKey *key, VkPrecompiled *got, char *why, size_t n) {
    *got = (VkPrecompiled){100 + *code, 200 + *code, READS_MEMORY(*code)};
    atomic_fetch_add(&translated[*code], 1);
    return 1;
}
ShaderInfo *vk_xlate_read(const uint8_t *code, size_t size, int stage, const ShaderKey *key) {
    static ShaderInfo info;
    return &info;
}
void maxwell_free(ShaderInfo *s) {}
bool vk_pso_warm_compute(const ShaderInfo *si, const uint32_t local[3]) {
    if (rt_setup_crash_note == pipe_crash_note && pipe_self && atomic_load(&note_work) == pipe_self->w &&
        atomic_load(&pipe_self->shader) == local[0])
        atomic_fetch_add(&noted, 1);
    if (local[0] == 3 && pipe_self) third = pair_id(pipe_self->w, &pipe_self->w->pairs[atomic_load(&pipe_self->pair)]);
    if (build_ms) SDL_Delay((Uint32)build_ms);
    atomic_fetch_add(&built[local[0] - 1], 1);
    if (atomic_fetch_add(&nbuilt, 1) + 1 == stop_after) atomic_store(&p.cancel, true);
    return true;
}
bool vk_pso_warm_stage(const ShaderInfo *si, int stage) { return false; }
bool vk_pso_warm(const ShaderInfo *vi, const ShaderInfo *fi, const uint8_t a[32]) { return false; }
uint64_t vk_translate_id_for(const uint8_t *code, size_t size, int stage, const ShaderKey *key) { return 100 + *code; }
size_t vk_pso_state_size(void) { return 0; }
int vk_pso_records(int (*fn)(void *, int, const uint64_t [2], const void *, size_t), void *ctx) { return 0; }
bool vk_pso_add(int kind, uint64_t id0, uint64_t id1, const void *state, size_t n) { return false; }
bool vk_pso_fragment_key(const void *state, size_t n, ShaderKey *key) { return false; }
void vk_pso_flush(void) {}
static int left_out;
// The process that makes the pipelines (apart_run): how many times it crashes, telling where or not, and when
static int spawns, child_crashes, reads_again, kills;
static bool child_named, child_late, child_hangs;
bool vk_replace_file_nowait(const char *tmp, const char *path) { return rename(tmp, path) == 0 || (!remove(path) && !rename(tmp, path)); }
bool vk_caches_read_again(void) { reads_again++; return true; }
bool plat_exe_path(char *out, size_t n) { snprintf(out, n, "savagewind"); return true; }
PlatProc plat_spawn(const char *const argv[], const char *log, bool append, bool background) {
    CHECK(!strcmp(argv[1], "--precompile-shaders") && !strcmp(argv[2], "game") && !argv[3]);
    CHECK(getenv("SAVAGEWIND_HIDDEN") && getenv(CHILD_ENV));
    const bool crash = ++spawns <= child_crashes;
    child_says(crash && !child_late ? 5 : N, N, !crash || child_late, N);
    if (crash && child_named) {
        char path[512];
        vk_cache_path(path, sizeof path, child_late ? "vk_prewarm_left.bin" : "vk_precompile_crashed.bin");
        FILE *f = fopen(path, "ab");
        if (f) fputs("a crash ", f), fclose(f);
    } else {
        char path[512];
        vk_cache_path(path, sizeof path, "vk_precompile_crashed.bin");
        remove(path);
    }
    return 1;
}
int plat_proc_wait(PlatProc proc, bool block) {
    if (child_hangs) { atomic_store(&p.cancel, true); return -1; }
    return spawns <= child_crashes ? 3 : 0;
}
void plat_proc_kill(PlatProc proc) { kills++; }
void vk_pso_leave_out(uint64_t id, int stage) { left_out++; }
void vk_pso_rewarm(void) { rewarms++; }
int shader_archive_find(const SaSet *set, uint64_t hash) { return -1; }
bool shader_archive_scan(const char *romfs, SaSet *set, void (*progress)(float, void *), void *user, char *why, size_t n) {
    static SaShader shaders[N];
    static SaProgram programs[N];
    static uint8_t ids[N];
    for (int i = 0; i < N; i++) {
        ids[i] = (uint8_t)i;
        shaders[i] = (SaShader){.stage = STAGE_COMPUTE, .hash = i + 1, .local = {i + 1, 1, 1}, .code = &ids[i]};
        programs[i] = (SaProgram){.cs = i, .vs = -1, .fs = -1};
    }
    *set = (SaSet){.shaders = shaders, .programs = programs, .nshaders = N, .nprograms = N, .nsources = 1};
    return true;
}
void shader_archive_free(SaSet *set) { released++; }

static void run(unsigned mask) {
    reject = mask;
    rt_setup_crash_note = NULL;
    attempts = started = joined = detached = live = released = mutexes = conds = saves = rewarms = 0;
    bool shaders = (mask & 0x0f) != 0x0f, ok = shaders && (mask & 0xf0) != 0xf0;
    CHECK(shader_precompile_run(&p, "synthetic") == ok);
    CHECK(atomic_load(&p.state) == (ok ? SP_DONE : SP_FAILED));
    if (!ok) CHECK(strstr(p.why, shaders ? "pipeline" : "shader") != NULL);
    CHECK(attempts == (shaders ? 8 : 4));
    CHECK(joined == started && !detached);
    CHECK(atomic_load(&note_work) == NULL);
    CHECK(atomic_exchange(&noted, 0) == (ok ? N : 0));
    CHECK(p.made == (shaders ? N : 0) && p.pipelines == (ok ? N : 0));
    CHECK(atomic_load(&p.done) == (ok ? N : 0) && atomic_load(&p.total) == N);
    CHECK(saves == ok && rewarms == ok);
    CHECK(!live && released == 1 && !inflight);
    CHECK(mutexes == shaders && conds == shaders);
    for (int i = 0; i < N; i++) {
        CHECK(atomic_exchange(&translated[i], 0) == shaders);
        CHECK(atomic_exchange(&built[i], 0) == ok);
    }
    CHECK(shader_precompile_status(NULL, NULL, 0) == ok);
    char path[512];
    status_path(path, sizeof path);
    remove(path);
}

// One setup with pipeline libraries: how many were asked for (all: every one once, else those that read the memory)
enum { ALL, PART };
static bool setup(const char *what, const char *v, int stop, int asked) {
    phase = what, version = v, stop_after = stop, reject = stop ? 0xe0 : 0;  // (stopped: one thread, so the count is exact)
    attempts = started = joined = detached = live = released = mutexes = conds = saves = rewarms = 0;
    holds = held_translations = held_spirv = let_go = 0, atomic_store(&nbuilt, 0), atomic_store(&p.cancel, false);
    bool ok = shader_precompile_run(&p, "synthetic");
    int n = 0;
    for (int i = 0; i < N; i++) {
        int b = atomic_exchange(&built[i], 0);
        CHECK(b <= (asked == ALL || READS_MEMORY(i)));
        n += b, atomic_exchange(&translated[i], 0);
    }
    const int want = !g_vk.dev ? 0 : asked == ALL ? N : 2;
    CHECK(ok == !stop && n == (stop ? stop : want));
    if (g_vk.dev) CHECK(atomic_load(&p.total) == want);
    CHECK(!live && !detached && joined == started);
    CHECK(slow ? let_go == 1 && holds == 2 && held_translations == want && held_spirv == want : !holds && !let_go);
    return ok;
}
static bool libraries_recorded(void) { Record r; return record_read(&r) && r.libraries; }
static void part(void) {
    #define V1 "t+Sn 7240000000+18d000000"
    #define V2 "t+-n 7240000000+d0000000"
    char path[512];
    status_path(path, sizeof path);
    g_vk.gpl = kept = true;
    setup("the first setup", V1, 0, ALL);
    CHECK(libraries_recorded() && shader_precompile_status(NULL, NULL, 0) == 1);
    setup("asked for by the player", V1, 0, ALL);
    version = V2;
    CHECK(shader_precompile_status(NULL, NULL, 0) == 2);
    setup("less memory", V2, 0, PART);
    CHECK(libraries_recorded() && shader_precompile_status(NULL, NULL, 0) == 1);
    // stopped half-way, once with the files saved along the way: the next one asks for the same, and ends it
    setup("more memory, stopped", V1, 1, PART);
    CHECK(shader_precompile_status(NULL, NULL, 0) == 2 && libraries_recorded());
    every_ms = 1, build_ms = 250;
    setup("more memory, stopped after a save", V1, 1, PART);
    CHECK(saves > 1 && shader_precompile_status(NULL, NULL, 0) == 2 && libraries_recorded());
    every_ms = build_ms = 0;
    setup("more memory, ended", V1, 0, PART);
    CHECK(shader_precompile_status(NULL, NULL, 0) == 1);
    // on a hard drive: read in file order, after the pre-warm
    slow = true, warming = 3;
    setup("a hard drive, less memory", V2, 0, PART);
    warming = 3;
    setup("a hard drive, all", V2, 0, ALL);
    slow = false;
    setup("by address", "t+-na 7240000000+18d000000", 0, PART);
    // everything: the switch of every shader, another translator, files this start couldn't read
    setup("the switch of every shader", "t+-np 7240000000+18d000000", 0, ALL);
    setup("and without it", "t+-w 7240000000+d0000000", 0, ALL);
    setup("another translator", "u+-w 7240000000+d0000000", 0, ALL);
    kept = false;
    setup("files not read", "u+Sw 7240000000+18d000000", 0, ALL);
    // a setup of everything stopped: what it didn't get to isn't taken for made
    setup("another driver, stopped", "u+Sw 7240000000+18d000000", 3, ALL);
    kept = true;
    CHECK(!libraries_recorded());
    setup("after that, less memory", "u+-w 7240000000+d0000000", 0, ALL);
    // translations only, without a device
    VkDevice dev = g_vk.dev;
    g_vk.dev = VK_NULL_HANDLE;
    setup("no device", "u+Sw 7240000000+18d000000", 0, ALL);
    g_vk.dev = dev;
    CHECK(!libraries_recorded());
    setup("the first with one", "u+-w 7240000000+d0000000", 0, ALL);
    // a record of an older version
    FILE *f = fopen(path, "w");
    if (f) fputs(V1 "\n13997 2026-12-01\n", f), fclose(f);
    setup("an older record", V2, 0, ALL);
    remove(path);
}

// The compile the driver crashed in: left out of the next setup, and its shader of the pre-warm too (#1766)
static void crashed(void) {
    char path[512];
    phase = "a named crash", reject = 0, version = "t+-w 7240000000+18d000000", stop_after = 0, g_vk.gpl = true;
    const char *const names[] = {"vk_precompile_skip.bin", "vk_precompile_crashed.bin"};
    vk_cache_path(path, sizeof path, names[1]);
    FILE *f = fopen(path, "wb");
    CHECK(third && f && fwrite(&third, 8, 1, f) == 1);
    if (f) fclose(f);
    attempts = left_out = 0, atomic_store(&nbuilt, 0), atomic_store(&p.cancel, false);
    CHECK(shader_precompile_run(&p, "synthetic") && p.pipelines == N - 1 && left_out == 1);
    for (int i = 0; i < N; i++) {
        CHECK(atomic_exchange(&built[i], 0) == (i != 2));
        atomic_store(&translated[i], 0);
    }
    // it stays left out, and is tried again with another translator, once with another driver
    static const struct { const char *translator; uint32_t driver; int built; } again[] = {
        {"translator 1", 0, N - 1}, {"translator 2", 0, N}, {"translator 2", 7, N}};
    for (int k = 0; k < 3; k++) {
        if (k == 2) {
            vk_cache_path(path, sizeof path, names[0]);
            CHECK((f = fopen(path, "wb")) && fwrite(&third, 8, 1, f) == 1);
            if (f) fclose(f);
        }
        translator = again[k].translator, g_vk.props.driverVersion = again[k].driver, attempts = 0;
        CHECK(shader_precompile_run(&p, "synthetic") && p.pipelines == again[k].built);
        for (int i = 0; i < N; i++) atomic_store(&translated[i], 0), atomic_store(&built[i], 0);
    }
    for (int i = 0; i < 2; i++) vk_cache_path(path, sizeof path, names[i]), remove(path);
    status_path(path, sizeof path);
    remove(path);
}

// AMD's own compiler: the pipelines by a process that is started again after each crash
static void apart(const char *what, int crashes, bool named, bool late, int want_spawns, bool want_libraries) {
    phase = what, reject = 0, child_crashes = crashes, child_named = named, child_late = late;
    attempts = started = joined = detached = live = released = mutexes = conds = saves = rewarms = 0;
    spawns = reads_again = kills = 0, atomic_store(&nbuilt, 0), atomic_store(&p.cancel, false);
    CHECK(shader_precompile_run(&p, "game/romfs") == !child_hangs);
    CHECK(spawns == want_spawns && !atomic_load(&nbuilt) && reads_again == 1);  // (nothing compiled in this process)
    CHECK(rewarms == !child_hangs && kills == child_hangs && !live && !inflight);
    CHECK(!getenv(CHILD_ENV) && !getenv("SAVAGEWIND_HIDDEN"));
    if (!child_hangs) CHECK(libraries_recorded() == want_libraries && p.pipelines == (want_libraries ? N : 0));
    for (int i = 0; i < N; i++) atomic_store(&translated[i], 0), atomic_store(&built[i], 0);
    char path[512];
    static const char *const names[] = {"vk_prewarm_left.bin", "vk_precompile_crashed.bin"};
    for (int i = 0; i < 2; i++) vk_cache_path(path, sizeof path, names[i]), remove(path);
}
static void apart_all(void) {
    char path[512];
    g_vk.gpl = g_vk.amd_sc = true, version = "t+-w 7240000000+18d000000", stop_after = 0;
    unsetenv("SAVAGEWIND_HIDDEN");
    apart("no crash", 0, false, false, 1, true);
    apart("five crashes, each named", 5, true, false, 6, true);
    apart("crashes in the pre-warm", 2, true, true, 3, true);
    apart("crashes that say nothing", 9, false, false, APART_UNNAMED_MAX, false);
    apart("no end of them", 99, true, false, APART_CRASHES_MAX, false);
    child_hangs = true;
    apart("stopped by the player", 0, false, false, 1, false);
    child_hangs = false, atomic_store(&p.cancel, false);
    // --prepare's process is one of its own already: it makes them itself, and tries the pre-warm at its end
    phase = "--prepare's process", spawns = rewarms = 0, atomic_store(&nbuilt, 0), atomic_store(&p.cancel, false);
    setenv("SAVAGEWIND_PREPARE_PROGRESS", "prepare.txt", 1);
    CHECK(shader_precompile_run(&p, "game/romfs") && !spawns && atomic_load(&nbuilt) == N && rewarms == 1);
    unsetenv("SAVAGEWIND_PREPARE_PROGRESS");
    for (int i = 0; i < N; i++) atomic_store(&translated[i], 0), atomic_store(&built[i], 0);
    setenv("SAVAGEWIND_PRECOMPILE_APART", "0", 1);
    CHECK(!pipes_apart());
    unsetenv("SAVAGEWIND_PRECOMPILE_APART");
    g_vk.amd_sc = false;
    CHECK(!pipes_apart());
    // three setups in a row that the driver stopped: the pipelines are left to the game, also by --prepare's process on a
    // driver that isn't AMD's (#1554); on AMD's that one goes on
    for (int amd = 0; amd < 2; amd++) {
        phase = amd ? "--prepare after three crashes, AMD" : "--prepare after three crashes", atomic_store(&nbuilt, 0);
        FILE *f;
        vk_cache_path(path, sizeof path, "vk_precompile_crashes.txt");
        if ((f = fopen(path, "w"))) fprintf(f, "2\n"), fclose(f);
        vk_cache_path(path, sizeof path, "vk_precompile_inflight.bin");
        if ((f = fopen(path, "wb"))) fclose(f);
        g_vk.amd_sc = amd;
        setenv("SAVAGEWIND_PREPARE_PROGRESS", "prepare.txt", 1);
        CHECK(shader_precompile_run(&p, "game/romfs") && atomic_load(&nbuilt) == (amd ? N : 0));
        unsetenv("SAVAGEWIND_PREPARE_PROGRESS");
        for (int i = 0; i < N; i++) atomic_store(&translated[i], 0), atomic_store(&built[i], 0);
    }
    g_vk.amd_sc = false;
    static const char *const left[] = {"vk_precompile_crashes.txt", "vk_precompile_skip.bin", "vk_precompile_suspect.bin"};
    for (int i = 0; i < 3; i++) vk_cache_path(path, sizeof path, left[i]), remove(path);
    status_path(path, sizeof path);
    remove(path);
}

int main(void) {
    snprintf(dir, sizeof dir, "test_precompile_threads.%d", (int)getpid());
    if (mkdir(dir, 0700)) return 1;
    unsetenv("SAVAGEWIND_PRECOMPILE_NO_PIPELINES");
    setenv("SAVAGEWIND_PRECOMPILE_STALL_S", "1", 1);  // bound the wait on a regression
    run(0);
    run(0x05);
    run(0x0f);
    run(0x50);
    run(0xf0);
    run(0x77);
    run(0);  // retry
    part();
    crashed();
    apart_all();
    char stamp[512];
    vk_cache_path(stamp, sizeof stamp, "vk_precompile_skip_for.txt");
    remove(stamp);
    CHECK(rmdir(dir) == 0);
    printf("precompile threads: %d failures\n", fails);
    return fails != 0;
}
