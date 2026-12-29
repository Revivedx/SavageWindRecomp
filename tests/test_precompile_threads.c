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
static int attempts, started, joined, detached, live, released, mutexes, conds, saves, rewarms, fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL mask %02x line %d: %s\n", reject, __LINE__, #c); fails++; } } while (0)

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
static char dir[96];
VkG g_vk = {.dev = (VkDevice)(uintptr_t)1};
uint64_t rt_log_bytes, g_heap_max;
void (*rt_setup_crash_note)(void);
void rt_log_capped(void) {}
void plat_thread_background(void) {}
const char *rt_data_root(void) { return dir; }
bool rt_resource(const char *name, const char *dev, char *out, size_t n) { return false; }
void vk_cache_path(char *out, size_t n, const char *name) { snprintf(out, n, "%s/%s", dir, name); }
const char *vk_shader_version_full(void) { return "test"; }
bool vk_precompiled_cache_ok(void) { return true; }
bool vk_precompiled_cache_save(void) { return true; }
bool vk_precompiled_shared(void) { return false; }
void vk_pipeline_cache_save(void) { saves++; }
int vk_cache_save_every_ms(void) { return 0; }
int vk_keylog_read(VkKeyLogEntry **out) { *out = NULL; return 0; }
void vk_keylog_flush(void) {}
uint32_t vk_sph_inputs(const uint8_t *code, int stage) { return 0; }
void vk_key_normalize(const uint8_t *code, int stage, ShaderKey *key) {}
int vk_precompile_one(const uint8_t *code, size_t size, int stage, const ShaderKey *key, char *why, size_t n) {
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
    atomic_fetch_add(&built[local[0] - 1], 1);
    return true;
}
bool vk_pso_warm_stage(const ShaderInfo *si, int stage) { return false; }
bool vk_pso_warm(const ShaderInfo *vi, const ShaderInfo *fi, const uint8_t a[32]) { return false; }
uint64_t vk_translate_id_for(const uint8_t *code, size_t size, int stage, const ShaderKey *key) { return 0; }
size_t vk_pso_state_size(void) { return 0; }
int vk_pso_records(int (*fn)(void *, int, const uint64_t [2], const void *, size_t), void *ctx) { return 0; }
bool vk_pso_add(int kind, uint64_t id0, uint64_t id1, const void *state, size_t n) { return false; }
bool vk_pso_fragment_key(const void *state, size_t n, ShaderKey *key) { return false; }
void vk_pso_flush(void) {}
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
    static ShaderPrecompile p;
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
    CHECK(rmdir(dir) == 0);
    printf("precompile threads: %d failures\n", fails);
    return fails != 0;
}
