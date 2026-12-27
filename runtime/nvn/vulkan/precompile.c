// Shader precompilation (runtime/nvn/precompile.h). Every shader binary of the game's RomFS (shader_archive.c) is
// translated and compiled to SPIR-V with the keys the game will give it, by worker threads, into the caches the game
// reads (cache/xlate, cache/spirv); then pipelines are built for them into the pipeline cache (exec.c).
//
// Keys (vk_key_normalize: only what a shader uses of them):
//  - compute: the shared memory size from its control section; nothing else varies.
//  - fragment: which of its inputs the vertex shader provides - all of them (in BOTW's archives each program's vertex
//    shader writes exactly what its fragment shader reads) - and the kind of each color target it writes: float (no
//    integer targets met).
//  - vertex: the window origin and depth mode (game-wide), and the kind of each attribute it reads: float, int or
//    uint. That depends on the models' vertex formats; in BOTW it is the same for an attribute across one archive:
//    learned from the shader key log of this player's sessions (vk_keylog_read), else what the scripted test walks
//    met (kinds[] below), else float.
// Keys of the shader key log for the same binary are added as they are: what this player's game used.
//
// Motion vector variants (Video > Anti-aliasing TAA, FSR 3: vulkan/mvec.c; exec.c draw_ picks them): with motion
// vectors on, a pass with the internal-resolution scene depth gets the motion target appended after its color targets
// (slot = the pass's color target count, exec.c begin_pass), and in it
//  - a depth-writing draw (not full-screen) uses its program's motion variant: vertex key + mvec 1 and fragment key +
//    mvec_rt (slot + 1), whether it moved or not (the push constants say); until that is built, the vertex key as
//    is and fragment mvec_rt 0x40 | (slot + 1) (still: zero motion);
//  - a blended draw that writes no depth: fragment mvec_rt 0x80 | (slot + 1) (the reactive mask), vertex key as is.
// The keys are otherwise those of the draw without motion vectors (in the key log of 2026-10-28 all 522 motion keys
// were a logged key plus these fields). Which shaders: BOTW's motion passes are the G-buffer (6 color targets: slot 6;
// its fragment shaders write targets 0, 1 and 3, and 5 for some, never 6 or 7) and the forward pass after the lighting
// (1 target: slot 1; effects and materials blended into it write target 0 only). So, for every fragment key
// (predicted or logged) of a G-buffer shader, mvec_rt 7 and 0x47, and mvec 1 for the vertex keys of the vertex
// shaders of its programs; for every fragment key of a target-0-only shader of the materials or of an effect, the
// reactive mask 0x82 (blended draws of other archives - post effects, lights, shadows - are full-screen or not in
// those passes). Logged motion keys are taken as they are. Their libraries are built like the others' (a motion
// vertex shader's pipeline layout has the push constants: stage_layouts, from the translation's ShaderInfo.mvec).
// SAVAGEWIND_PRECOMPILE_NO_MVEC=1: none of them.
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <zlib.h>

#include "../../platform.h"
#include "../../kernel.h"
#include "../../paths.h"
#include "../precompile.h"
#include "../shader_archive.h"
#include "../maxwell/loop_shadow.h"
#include "shaders.h"
#include "vk.h"

bool shader_precompile_available(void) { return true; }

// Vertex attributes that are integers, by archive (the rest are float): what the scripted test walks met.
static const struct { const char *archive; int attr, kind; } kinds[] = {
    {"/uking_mat.product.sbfsha", 6, 2},    // uint (the bone indices of skinned models)
    {"/uking_grass.product.sbfsha", 2, 4},  // uint read as float
};

typedef struct { int shader; ShaderKey key; bool mvec; } Job;  // (mvec: a motion vector variant made here)
typedef struct { int vs, fs, cs; } Pair;  // (jobs: the predicted key's; vs or fs alone: that shader's libraries)

// (pipe_watch) a pipelines thread: the pair it compiles (-1: none), that one's shader (the fragment shader's hash of a
// whole program), since when, and whether it has returned
typedef struct { struct Work *w; _Atomic int pair; _Atomic uint64_t shader, since; _Atomic bool out; } PipeTh;

typedef struct Work {
    ShaderPrecompile *p;
    SaSet *set;
    Job *jobs;
    int njobs;
    Pair *pairs;
    int npairs;
    _Atomic int next, made, cached, failed, built, mvec_failed;
    // the pipelines step: the driver's compiles share a memory budget (pipe_take)
    int *order;                   // pairs, largest shader first
    int64_t *need_mb;             // per pair: what its compile is estimated to take
    int next_big, next_small;     // still to take: order[next_big .. next_small]
    int64_t used_mb, budget_mb;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    PipeTh th[32];
} Work;

static void *worker(void *arg) {
    Work *w = arg;
    // Below the window's thread: with one of these on every core its frames waited for a turn (#1502; the longer waits
    // were the disk's: shaders.c xlate_store)
    plat_thread_background();
    maxwell_gmem_base = HEAP_BASE;  // (as the game translates: global memory relative to the guest heap)
    maxwell_gmem_size = HEAP_MAX;
    for (int i; !atomic_load(&w->p->cancel) && (i = atomic_fetch_add(&w->next, 1)) < w->njobs;) {
        const Job *j = &w->jobs[i];
        const SaShader *s = &w->set->shaders[j->shader];
        char why[300] = "";
        int r = vk_precompile_one(s->code, s->max_size, s->stage, &j->key, why, sizeof why);
        // (a motion variant the translator refuses - varyings 30 / 31 or the motion target's slot in use - is one the
        // game cannot draw either: not a failure)
        if (r < 0 && j->mvec) atomic_fetch_add(&w->mvec_failed, 1);
        else if (r < 0 && atomic_fetch_add(&w->failed, 1) < 40)
            LOG("[precompile] %s shader %016llx of %s: %s\n",
                s->stage == STAGE_VERTEX ? "vertex" : s->stage == STAGE_FRAGMENT ? "fragment" : "compute",
                (unsigned long long)s->hash, w->set->sources[s->source], why);
        else if (r >= 0) atomic_fetch_add(r > 0 ? &w->made : &w->cached, 1);
        atomic_fetch_add(&w->p->done, 1);
    }
    return NULL;
}

static uint64_t pair_shader(const Work *w, const Pair *pr) {
    return w->set->shaders[w->jobs[pr->cs >= 0 ? pr->cs : pr->fs >= 0 ? pr->fs : pr->vs].shader].hash;
}

// Memory: RADV takes up to ~1.3 GB to compile the largest fragment shaders (41 KB of Maxwell code), and a thread per
// core on the largest at once went past 9.5 GB on a 14 GB laptop (Radeon 660M, 12 threads; at 7 GB the kernel killed
// it). So each compile reserves an estimate from a budget (a quarter of the RAM; SAVAGEWIND_PRECOMPILE_MEM_MB) and a
// thread takes the largest pair left when it fits, else the smallest: the large ones don't end up alone at the end.
// glibc keeps what the driver frees in each thread's arena (7.1 GB at the end of a quarter of the shaders, 2.7 GB
// trimmed after the large ones): malloc_trim after those.
static int64_t pair_need_mb(const Work *w, const Pair *pr) {
    uint32_t bytes = 0;
    int ids[3] = {pr->vs, pr->fs, pr->cs};
    for (int k = 0; k < 3; k++)
        if (ids[k] >= 0 && w->set->shaders[w->jobs[ids[k]].shader].size > bytes) bytes = w->set->shaders[w->jobs[ids[k]].shader].size;
    return 16 + bytes / 32;
}

static int pipe_take(Work *w, int64_t *mb) {
    pthread_mutex_lock(&w->lock);
    int i = -1;
    while (w->next_big <= w->next_small && !atomic_load(&w->p->cancel)) {
        int64_t big = w->need_mb[w->order[w->next_big]], small = w->need_mb[w->order[w->next_small]];
        if (!w->used_mb || w->used_mb + big <= w->budget_mb) { i = w->order[w->next_big++]; *mb = big; break; }
        if (w->used_mb + small <= w->budget_mb) { i = w->order[w->next_small--]; *mb = small; break; }
        pthread_cond_wait(&w->cond, &w->lock);
    }
    if (i >= 0) w->used_mb += *mb;
    pthread_mutex_unlock(&w->lock);
    return i;
}

static void pipe_give_back(Work *w, int64_t mb) {
    pthread_mutex_lock(&w->lock);
    w->used_mb -= mb;
    pthread_cond_broadcast(&w->cond);
    pthread_mutex_unlock(&w->lock);
}

static const int64_t *sort_need;
static int by_need_desc(const void *a, const void *b) {
    int64_t x = sort_need[*(const int *)a], y = sort_need[*(const int *)b];
    return x < y ? 1 : x > y ? -1 : *(const int *)a - *(const int *)b;
}

// ---- A driver that dies in a compile. Intel's took setup down while it built the pipeline libraries, with no error of
// ours to log, every time at the same point (#1307; Esc before it and the game played). So before each compile its
// pair is written to cache/vk_precompile_inflight.bin (a slot of 8 bytes a thread), and a setup that returns removes
// the file. One found at the next setup names the compiles a crash cut short: they go into cache/vk_precompile_skip.bin
// and are left out from then on (the game builds them where it first draws them, if it ever does).
#define SETUP_CRASHES_MAX 3
static FILE *inflight;
static pthread_mutex_t inflight_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *skip_ids;
static int nskip;

static uint64_t pair_id(const Work *w, const Pair *pr) {
    uint64_t h = 0xcbf29ce484222325ull;
    int js[3] = {pr->vs, pr->fs, pr->cs};
    for (int k = 0; k < 3; k++) {
        h = (h ^ (uint64_t)(js[k] + 2)) * 0x100000001b3ull;
        if (js[k] < 0) continue;
        const Job *j = &w->jobs[js[k]];
        h = (h ^ w->set->shaders[j->shader].hash) * 0x100000001b3ull;
        const uint8_t *b = (const uint8_t *)&j->key;
        for (size_t i = 0; i < sizeof j->key; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h | 1;  // (0: a free slot)
}

// A fragment shader of the game's shadow archive (agl_technique_shdw.sharcb) that AMD's own shader compiler (Windows, RX
// 6000 and older: vk.h amd_sc) never gives back. Its branches don't nest, so it is translated as a state machine, of 75
// states (the next largest has 43). In every log of such a driver that built it with nothing cached (26.6.2 to 26.11.2,
// #359, #1610) it was the one compile left when setup gave up on it, after up to 10 minutes, and with one thread (the
// setup after a crash) setup ended there with 87 of 22191 built. With the text it had until 0.7.1 it hung (0.5.3's logs).
// Left out there: no pipeline of the seed's playthrough has it, and the game still builds it if it ever draws it. (The
// setups that crashed inside the driver from 092d9695 on were not in it, but in the shaders of amd_loop_shadow below.)
#define AMD_SC_ENDLESS_FS 0xeae34574762a4d77ull
static bool driver_endless(uint64_t shader) { return g_vk.amd_sc && shader == AMD_SC_ENDLESS_FS; }

// AMD's Windows driver crashes compiling some of the game's light shafts (loop_shadow.h: a depth-compare sample in a
// loop), at once (0.0 to 0.1 s into the compile) and in the same shaders on different PCs: 7516e064cef9566a on two
// (#1796, #1800: calling an address that is no code, amdvlk64.dll+20f8e9 down to +61f304 as #1766's), 02d3d49b88786f75 when
// setup went one compile at a time after such crashes (#1766, RX 6750 XT, 26.11.2), 973a1eb3eb8af312 (#1797: reading
// 0xffffffffffffffff). Each crash ended setup, and the setup after it crashed in another one. On AMD's driver these
// shaders are now translated with their samples' derivatives given (translate.c maxwell_dref_grad), the form meant to
// let it compile them; that has not been tried on an AMD card yet, and a crash here costs the player the setup, so on
// AMD's driver (either of its shader compilers: three of the reports name no GPU) the whole kind (36 shaders) is still
// left to the game: no pipeline of the seed's playthrough has one, and the game builds one where it first draws it,
// if it ever does. SAVAGEWIND_PRECOMPILE_LOOP_SHADOW=1: built here all the same (to try the translation on AMD).
static bool amd_loop_shadow(const SaShader *s) {
    static int all = -1;
    if (all < 0) all = getenv("SAVAGEWIND_PRECOMPILE_LOOP_SHADOW") && atoi(getenv("SAVAGEWIND_PRECOMPILE_LOOP_SHADOW"));
    return g_vk.amd_proprietary && !all && s->stage == STAGE_FRAGMENT && loop_shadow_sample(s->code, s->size);
}

// Intel: its crashes were the pipeline cache's copy (device.c cache_gate, #1502), not the compiles in flight then: what
// they left behind goes once, before anything reads it. The compiles left out (4 to 35 good ones a player), and the
// count of crashes in a row: a player with three from 0.7.1 had the fixed version leave the whole step out, for good.
// AMD's driver: the same, its crashes came with the light shafts above, and one thread takes many times as long.
static void driver_crashes_forget(void) {
    if (!g_vk.cache_lock && !g_vk.amd_proprietary) return;
    char path[1024], cleared[1024];
    vk_cache_path(cleared, sizeof cleared, g_vk.cache_lock ? "vk_precompile_skip_cleared2" : "vk_precompile_skip_cleared_amd2");
    FILE *c = fopen(cleared, "rb");
    if (c) { fclose(c); return; }
    static const char *const names[] = {"vk_precompile_skip.bin", "vk_precompile_suspect.bin", "vk_precompile_inflight.bin",
                                        "vk_precompile_crashes.txt", "vk_precompile_skip_cleared1", "vk_precompile_crashed.bin"};
    int n = 0;
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        vk_cache_path(path, sizeof path, names[i]);
        n += remove(path) == 0;
    }
    if (n) LOG("[precompile] earlier crashes of setup forgotten: every pipeline is tried again (%s)\n",
               g_vk.cache_lock ? "Intel's were the cache's copy" : "AMD's came with shaders now left out");
    if ((c = fopen(cleared, "wb"))) fclose(c);
}

// The compile a crash came in, when the thread that crashed was making it (pipe_crash_note writes it into
// cache/vk_precompile_crashed.bin, with plain open and write: that runs in the crash handler). No bystander: it is left
// out at once, and the next setup needs no single thread to find it (#1766: one compile at a time, the setup after a
// crash went on for long and stopped at 48 % in the next shader that crashes the driver). 0: none named.
#ifndef O_BINARY
#define O_BINARY 0
#endif
static char crashed_path[1024];
static uint64_t crashed_take(void) {
    uint64_t id = 0;
    FILE *f = fopen(crashed_path, "rb");
    if (!f) return 0;
    if (fread(&id, 8, 1, f) != 1) id = 0;
    fclose(f);
    remove(crashed_path);
    return id;
}

static void inflight_open(int nt, uint64_t crashed) {
    char path[1024], skip_path[1024];
    vk_cache_path(path, sizeof path, "vk_precompile_inflight.bin");
    vk_cache_path(skip_path, sizeof skip_path, "vk_precompile_skip.bin");
    char suspect_path[1024];
    vk_cache_path(suspect_path, sizeof suspect_path, "vk_precompile_suspect.bin");
    if (crashed) {
        FILE *sk = fopen(skip_path, "ab");
        if (sk) fwrite(&crashed, 8, 1, sk), fclose(sk);
        LOG("[precompile] the last setup crashed in the driver in compile %016llx (the thread that crashed was making it): "
            "left out from now on\n", (unsigned long long)crashed);
    }
    FILE *f = fopen(path, "rb");
    if (f && crashed) fclose(f), f = NULL;  // (the others in flight then were bystanders)
    if (f) {  // (the last setup didn't return: what it was compiling then)
        // Left out only when the same compile was in flight at two crashes: one sighting is as likely a bystander of
        // a crash elsewhere in the driver, and is kept in vk_precompile_suspect.bin
        uint64_t *sus = NULL, id;
        long ns = 0;
        FILE *s = fopen(suspect_path, "rb");
        if (s) {
            fseek(s, 0, SEEK_END);
            ns = ftell(s) / 8;
            fseek(s, 0, SEEK_SET);
            if (ns > 0 && (sus = malloc(8 * (size_t)ns))) ns = (long)fread(sus, 8, (size_t)ns, s);
            else ns = 0;
            fclose(s);
        }
        int n = 0, nleft = 0;
        FILE *sk = fopen(skip_path, "ab"), *su = fopen(suspect_path, "ab");
        while (fread(&id, 8, 1, f) == 1) {
            if (!id) continue;
            n++;
            bool again = false;
            for (long i = 0; i < ns && !again; i++) again = sus[i] == id;
            if (again) { if (sk) fwrite(&id, 8, 1, sk); nleft++; }
            else if (su) fwrite(&id, 8, 1, su);
        }
        if (sk) fclose(sk);
        if (su) fclose(su);
        free(sus);
        fclose(f);
        LOG("[precompile] the last setup ended in the middle of %d compiles (the driver stopped it): %d of them were in "
            "flight at a crash before too and are left out from now on\n", n, nleft);
    }
    free(skip_ids), skip_ids = NULL, nskip = 0;
    if ((f = fopen(skip_path, "rb"))) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f) / 8;
        fseek(f, 0, SEEK_SET);
        if (n > 0 && (skip_ids = malloc(8 * (size_t)n))) nskip = (int)fread(skip_ids, 8, (size_t)n, f);
        fclose(f);
        if (nskip) LOG("[precompile] %d compiles left out (cache/vk_precompile_skip.bin: a driver stopped setup in them)\n", nskip);
    }
    if ((inflight = fopen(path, "wb"))) {
        uint64_t zero = 0;
        for (int i = 0; i < nt; i++) fwrite(&zero, 8, 1, inflight);
        fflush(inflight);
    }
}

static void inflight_set(int slot, uint64_t id) {
    pthread_mutex_lock(&inflight_lock);
    if (inflight && !fseek(inflight, 8L * slot, SEEK_SET)) fwrite(&id, 8, 1, inflight), fflush(inflight);
    pthread_mutex_unlock(&inflight_lock);
}

static void inflight_close(void) {
    pthread_mutex_lock(&inflight_lock);
    if (inflight) {
        fclose(inflight), inflight = NULL;
        char path[1024];
        vk_cache_path(path, sizeof path, "vk_precompile_inflight.bin");
        remove(path);
    }
    pthread_mutex_unlock(&inflight_lock);
}

static bool skipped(uint64_t id) {
    for (int i = 0; i < nskip; i++)
        if (skip_ids[i] == id) return true;
    return false;
}

// For a crash while setup compiles (dispatch.c fatal_trace): the log of one inside a driver had no shader and no thread
// (#1735, #1766). Also for a compile left to the driver, which goes on while the game plays: its Work is never freed.
static Work *_Atomic note_work;
static __thread const PipeTh *pipe_self;
static void pipe_crash_note(void) {
    const Work *w = atomic_load(&note_work);
    if (!w) return;
    for (int i = 0; i < 32; i++) {
        const PipeTh *t = &w->th[i];
        if (!t->w || atomic_load(&t->pair) < 0) continue;
        fprintf(stderr, "  the driver was compiling shader %016llx, for %.1f s%s\n", (unsigned long long)atomic_load(&t->shader),
                (SDL_GetTicksNS() - atomic_load(&t->since)) / 1e9, t == pipe_self ? " (the thread that crashed)" : "");
    }
    int pi = pipe_self && pipe_self->w == w ? atomic_load(&pipe_self->pair) : -1;
    if (pi >= 0 && crashed_path[0]) {  // (crashed_take)
        uint64_t id = pair_id(w, &w->pairs[pi]);
        int fd = open(crashed_path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0644);
        if (fd >= 0) {
            if (write(fd, &id, 8) != 8) fprintf(stderr, "  (the compile could not be noted)\n");
            close(fd);
        }
    }
}

static void *pipe_worker(void *arg) {
    PipeTh *t = arg;
    Work *w = t->w;
    pipe_self = t;
    plat_thread_background();  // (as worker)
    int64_t mb;
    for (int i; (i = pipe_take(w, &mb)) >= 0;) {
        const Pair *pr = &w->pairs[i];
        atomic_store(&t->since, SDL_GetTicksNS());
        atomic_store(&t->shader, pair_shader(w, pr));
        atomic_store(&t->pair, i);
        bool ok = false;
        uint64_t id = pair_id(w, pr);
        int slot = (int)(t - w->th);
        if (skipped(id)) {
        } else if (inflight_set(slot, id), pr->cs >= 0) {
            const Job *c = &w->jobs[pr->cs];
            const SaShader *s = &w->set->shaders[c->shader];
            ShaderInfo *si = vk_xlate_read(s->code, s->max_size, s->stage, &c->key);
            if (si) ok = vk_pso_warm_compute(si, s->local);
            maxwell_free(si);
        } else if (pr->vs < 0 || pr->fs < 0) {  // (graphics pipeline libraries: a shader alone)
            const Job *j = &w->jobs[pr->vs >= 0 ? pr->vs : pr->fs];
            const SaShader *sh = &w->set->shaders[j->shader];
            ShaderInfo *si = vk_xlate_read(sh->code, sh->max_size, sh->stage, &j->key);
            if (si) ok = vk_pso_warm_stage(si, sh->stage);
            maxwell_free(si);
        } else {
            const Job *v = &w->jobs[pr->vs], *f = &w->jobs[pr->fs];
            const SaShader *vs = &w->set->shaders[v->shader], *fs = &w->set->shaders[f->shader];
            ShaderInfo *vi = vk_xlate_read(vs->code, vs->max_size, vs->stage, &v->key);
            ShaderInfo *fi = vi ? vk_xlate_read(fs->code, fs->max_size, fs->stage, &f->key) : NULL;
            if (vi && fi) ok = vk_pso_warm(vi, fi, v->key.attr_kind);
            maxwell_free(vi);
            maxwell_free(fi);
        }
        inflight_set(slot, 0);
        if (ok) atomic_fetch_add(&w->built, 1);
#ifdef __GLIBC__
        if (mb >= 128) malloc_trim(0);
#endif
        atomic_store(&t->pair, -1);
        pipe_give_back(w, mb);
        atomic_fetch_add(&w->p->done, 1);
    }
    atomic_store(&t->out, true);
    return NULL;
}

// The pipelines threads, waited for. A driver can take a compile and never give it back: on AMD's Windows driver, with
// its own shader compiler, after fragment shaders went through spirv-opt (0.5.2, the sky fix), setup stopped at
// 21502 of 21503 for good (#359), and Esc could not stop it either - it waited for that thread. So when no compile has
// finished for PIPE_STALL_S seconds, or setup is stopped, the compiles still running are logged (their shaders) and
// left to the driver: their threads are detached and the work they can still touch (w) is kept, never freed. Returns
// whether any was left. SAVAGEWIND_PRECOMPILE_STALL_S=<seconds> (180).
#define PIPE_STALL_S 180

// What setup has built so far, kept every PIPE_SAVE_S seconds. A driver that takes setup down (#1307, #1502: Intel's,
// after the switch from an RTX 2050 to the UHD 770 next to it) lost every library made since the start: the next
// setup, which leaves out what the crash was compiling, built them all again for as long as the first, and crashed
// again near the end. Now it finds them in the caches and goes on from about where it stopped. setup's status file
// (precompiled.txt) goes first, so a setup cut short is still offered again: it is written back at the end.
#define PIPE_SAVE_S 20
static void status_path(char *out, size_t n);
static void pipe_progress_save(bool *unmarked) {
    if (!*unmarked) {
        char path[512];
        status_path(path, sizeof path);
        remove(path);
        *unmarked = true;
    }
    extern void vk_pipeline_cache_save(void);
    vk_pipeline_cache_save();  // (Intel: the next compiles wait for it. With 12 threads compiling without a pause a save
    if (g_vk.gpl) vk_precompiled_cache_save();  //  that waited for a free moment never came: device.c cache_gate)
}
static bool pipe_watch(Work *w, pthread_t *th, int nt) {
    static int stall_s = -1;
    if (stall_s < 0) { const char *e = getenv("SAVAGEWIND_PRECOMPILE_STALL_S"); stall_s = e && atoi(e) > 0 ? atoi(e) : PIPE_STALL_S; }
    int last = atomic_load(&w->p->done);
    uint64_t last_t = SDL_GetTicksNS(), saved_t = last_t;
    bool unmarked = false;
    for (;;) {
        int out = 0;
        for (int i = 0; i < nt; i++) out += atomic_load(&w->th[i].out);
        if (out == nt) break;
        SDL_Delay(100);
        uint64_t now = SDL_GetTicksNS();
        extern int vk_cache_save_every_ms(void);
        uint64_t every = vk_cache_save_every_ms() ? (uint64_t)vk_cache_save_every_ms() * 1000000ull : PIPE_SAVE_S * 1000000000ull;
        if (now - saved_t >= every) saved_t = now, pipe_progress_save(&unmarked);
        int d = atomic_load(&w->p->done);
        if (d != last) last = d, last_t = now;
        bool cancel = atomic_load(&w->p->cancel);
        if (!cancel && now - last_t < (uint64_t)stall_s * 1000000000ull) continue;
        pthread_mutex_lock(&w->lock);  // (nothing more taken: a thread that comes back leaves)
        w->next_big = 1, w->next_small = 0;
        pthread_cond_broadcast(&w->cond);
        pthread_mutex_unlock(&w->lock);
        for (int k = 0; k < (cancel ? 100 : 20); k++) {  // (2 s for the ones between compiles; stopped, 10 s to finish theirs)
            out = 0;
            for (int i = 0; i < nt; i++) out += atomic_load(&w->th[i].out);
            if (out == nt) break;
            SDL_Delay(100);
        }
        bool left = false;
        for (int i = 0; i < nt; i++) {
            if (atomic_load(&w->th[i].out)) { pthread_join(th[i], NULL); continue; }
            int pi = atomic_load(&w->th[i].pair);
            uint64_t hv = 0, hf = 0, hc = 0;
            if (pi >= 0) {
                const Pair *pr = &w->pairs[pi];
                if (pr->vs >= 0) hv = w->set->shaders[w->jobs[pr->vs].shader].hash;
                if (pr->fs >= 0) hf = w->set->shaders[w->jobs[pr->fs].shader].hash;
                if (pr->cs >= 0) hc = w->set->shaders[w->jobs[pr->cs].shader].hash;
            }
            LOG("[precompile] a pipeline compile the driver has not given back for %.0f s, left to it (%s): vertex %016llx "
                "fragment %016llx compute %016llx\n", (now - atomic_load(&w->th[i].since)) / 1e9, cancel ? "setup stopped" : "stalled",
                (unsigned long long)hv, (unsigned long long)hf, (unsigned long long)hc);
            pthread_detach(th[i]);
            left = true;
        }
        return left;
    }
    for (int i = 0; i < nt; i++) pthread_join(th[i], NULL);
    return false;
}

static int pair_cmp(const void *a, const void *b) { return memcmp(a, b, sizeof(Pair)); }

static void scan_progress(float f, void *user) {
    ShaderPrecompile *p = user;
    atomic_store(&p->done, (int)(f * 1000));
}

float shader_precompile_progress(const ShaderPrecompile *p) {
    // reading the archives 2%, translating and compiling 33%, pipelines 65% (a first start: ~45 s and ~2 minutes)
    int st = atomic_load(&p->state), d = atomic_load(&p->done), t = atomic_load(&p->total);
    float f = t > 0 ? (float)d / (float)t : 0;
    if (f > 1) f = 1;
    switch (st) {
    case SP_READING: return 0.02f * f;
    case SP_COMPILING: return 0.02f + 0.33f * f;
    case SP_PIPELINES: return 0.35f + 0.65f * f;
    case SP_DONE: return 1;
    default: return 0;
    }
}

// The jobs: shader and key, each pair once (a hash set of them: the key log repeats the predicted keys)
typedef struct { Job *jobs; int n, cap; uint64_t *set; size_t set_cap, set_n; } Jobs;

static uint64_t job_hash(int shader, const ShaderKey *k) {
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)shader;
    const uint8_t *b = (const uint8_t *)k;
    for (size_t i = 0; i < sizeof *k; i++) h = (h ^ b[i]) * 0x100000001B3ull;
    return h ? h : 1;
}

static void add_job(Jobs *J, int shader, const ShaderKey *k, bool mvec) {
    uint64_t h = job_hash(shader, k);
    if ((J->set_n + 1) * 2 > J->set_cap) {
        size_t cap = J->set_cap ? J->set_cap * 2 : 1 << 15;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < J->set_cap; i++) {
            if (!J->set[i]) continue;
            size_t j = J->set[i] & (cap - 1);
            while (t[j]) j = (j + 1) & (cap - 1);
            t[j] = J->set[i];
        }
        free(J->set);
        J->set = t;
        J->set_cap = cap;
    }
    size_t j = h & (J->set_cap - 1);
    for (; J->set[j]; j = (j + 1) & (J->set_cap - 1))
        if (J->set[j] == h) return;  // (that one is there already)
    J->set[j] = h;
    J->set_n++;
    Job **jobs = &J->jobs;
    int *n = &J->n, *cap = &J->cap;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 4096;
        *jobs = realloc(*jobs, sizeof **jobs * (size_t)*cap);
    }
    (*jobs)[*n].shader = shader;
    (*jobs)[*n].key = *k;
    (*jobs)[*n].mvec = mvec;
    (*n)++;
}

// The motion vector variants (see the top): added to J for its keys so far; returns how many.
enum { MVEC_GBUFFER_SLOT = 6, MVEC_FORWARD_SLOT = 1 };  // (BOTW's motion passes: the G-buffer, the forward pass)
static uint32_t fs_omap(const uint8_t *code) {
    uint32_t omap;
    memcpy(&omap, code + 0x30 + 0x48, 4);  // (the SPH's 4 bits per color target, as vk_key_normalize reads it)
    return omap;
}
static bool gbuffer_fs(const uint8_t *code) {
    uint32_t o = fs_omap(code);
    return (o & 0xF0FF) == 0xF0FF && !(o >> 24);  // (targets 0, 1 and 3; nothing at 6 or 7)
}
static bool mask_source(const char *src) {  // (the materials' archive and the effects: what draws blended into the scene)
    size_t n = strlen(src), m = strlen("/uking_mat.product.sbfsha");
    return strstr(src, ".sesetlist") || (n >= m && !strcmp(src + n - m, "/uking_mat.product.sbfsha"));
}

static int add_mvec_jobs(Jobs *J, const SaSet *set) {
    bool *gb_vs = calloc((size_t)(set->nshaders ? set->nshaders : 1), 1);  // vertex shaders of G-buffer programs
    for (int i = 0; i < set->nprograms; i++) {
        const SaProgram *g = &set->programs[i];
        if (g->cs < 0 && g->vs >= 0 && g->fs >= 0 && gbuffer_fs(set->shaders[g->fs].code)) gb_vs[g->vs] = true;
    }
    int n0 = J->n;
    for (int i = 0; i < n0; i++) {
        Job j = J->jobs[i];  // (a copy: add_job may move J->jobs)
        const SaShader *s = &set->shaders[j.shader];
        if (s->stage == STAGE_VERTEX && !j.key.mvec && gb_vs[j.shader]) {
            j.key.mvec = 1;
            add_job(J, j.shader, &j.key, true);
        } else if (s->stage == STAGE_FRAGMENT && !j.key.mvec_rt) {
            if (gbuffer_fs(s->code)) {
                j.key.mvec_rt = MVEC_GBUFFER_SLOT + 1;
                add_job(J, j.shader, &j.key, true);
                j.key.mvec_rt = 0x40 | (MVEC_GBUFFER_SLOT + 1);
                add_job(J, j.shader, &j.key, true);
            } else if (fs_omap(s->code) == 0xF && mask_source(set->sources[s->source])) {
                j.key.mvec_rt = 0x80 | (MVEC_FORWARD_SLOT + 1);
                add_job(J, j.shader, &j.key, true);
            }
        }
    }
    free(gb_vs);
    return J->n - n0;
}

// ---- the pipeline seed: vk_pipelines.seed, the pipeline list of a playthrough in a form any install can use.
// The list (exec.c) names shaders by translation id, which depends on the translator build and is unknown until the
// shader is translated here; the seed names them by the hash of their binary (shader_code_hash, as the shader key
// log does) and the key, with the pipeline's fixed state as the list holds it. `savagewind --export-pipeline-seed
// <file>` writes one from this install's list (a developer's, after playing through the game); the precompilation
// reads the one in the data root or next to the executable (a shipped file): its keys join the translations to make,
// and at the end its records join the list, so a fresh install's first boot pre-warms every pipeline the playthrough
// met instead of linking them where first drawn. A seed of another key or state layout (another build of those
// structures) is ignored. Nothing of the game is in it: hashes, keys and render state.
// File: SeedHeader, then the records deflated (zlib): per record kind (1 graphics, 2 compute), two binary hashes,
// two keys and the state (state_size bytes; compute: the group size in the first 12).
typedef struct { char magic[8]; uint32_t version, nrecs, key_size, state_size, zsize, reserved; } SeedHeader;
#define SEED_MAGIC "SWPSEED1"
#define SEED_NAME "vk_pipelines.seed"

static size_t seed_rec_size(void) { return 4 + 16 + 2 * sizeof(ShaderKey) + vk_pso_state_size(); }

// The data root's, else the shipped one: next to the executable in a release (Makefile dist, tools/linux/package.sh),
// runtime/nvn/vulkan/vk_pipelines.seed in a source checkout.
static bool seed_find(char *path, size_t n) {
    snprintf(path, n, "%s/%s", rt_data_root(), SEED_NAME);
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return true; }
    return rt_resource(SEED_NAME, "runtime/nvn/vulkan/" SEED_NAME, path, n);
}

// The seed's records (malloc'd, seed_rec_size each) or NULL; *why says what is wrong with the file
static uint8_t *seed_read(const char *path, int *nrecs, const char **why) {
    *nrecs = 0;
    FILE *f = fopen(path, "rb");
    if (!f) { *why = "no file"; return NULL; }
    SeedHeader h;
    uint8_t *z = NULL, *d = NULL;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, SEED_MAGIC, 8) && h.version == 1;
    if (!ok) *why = "not a pipeline seed of this format";
    else if (h.key_size != sizeof(ShaderKey) || h.state_size != vk_pso_state_size()) { ok = false; *why = "made by another build (key or state layout)"; }
    else if (h.nrecs > (1u << 20) || h.zsize > (256u << 20)) { ok = false; *why = "damaged"; }
    if (ok) {
        size_t n = (size_t)h.nrecs * seed_rec_size();
        z = malloc(h.zsize ? h.zsize : 1);
        d = malloc(n ? n : 1);
        uLongf len = (uLongf)n;
        ok = z && d && fread(z, 1, h.zsize, f) == h.zsize && uncompress(d, &len, z, h.zsize) == Z_OK && len == n;
        if (!ok) *why = "damaged";
    }
    fclose(f);
    free(z);
    if (!ok) { free(d); return NULL; }
    *nrecs = (int)h.nrecs;
    return d;
}

static void seed_rec(const uint8_t *r, uint32_t *kind, uint64_t code[2], ShaderKey key[2], const void **state) {
    memcpy(kind, r, 4);
    memcpy(code, r + 4, 16);
    memcpy(key, r + 20, 2 * sizeof(ShaderKey));
    *state = r + 20 + 2 * sizeof(ShaderKey);
}

// The seed's keys as translations to make (before the jobs are counted)
static int seed_add_jobs(Jobs *J, const SaSet *set, const uint8_t *recs, int nrecs) {
    int n0 = J->n;
    for (int i = 0; i < nrecs; i++) {
        uint32_t kind;
        uint64_t code[2];
        ShaderKey key[2];
        const void *state;
        seed_rec(recs + (size_t)i * seed_rec_size(), &kind, code, key, &state);
        for (int k = 0; k < (kind == 1 ? 2 : 1); k++) {
            int sh = shader_archive_find(set, code[k]);
            int stage = kind == 1 ? (k == 0 ? STAGE_VERTEX : STAGE_FRAGMENT) : STAGE_COMPUTE;
            if (sh >= 0 && set->shaders[sh].stage == stage) add_job(J, sh, &key[k], key[k].mvec || key[k].mvec_rt);
        }
    }
    return J->n - n0;
}

// The seed's records into the pipeline list, by the ids their translations have with this translator
static int seed_import(const SaSet *set, const uint8_t *recs, int nrecs) {
    int added = 0, rekeyed = 0;
    for (int i = 0; i < nrecs; i++) {
        uint32_t kind;
        uint64_t code[2], id[2] = {0, 0};
        ShaderKey key[2];
        const void *state;
        seed_rec(recs + (size_t)i * seed_rec_size(), &kind, code, key, &state);
        for (int k = 0; k < (kind == 1 ? 2 : 1); k++) {
            int sh = shader_archive_find(set, code[k]);
            int stage = kind == 1 ? (k == 0 ? STAGE_VERTEX : STAGE_FRAGMENT) : STAGE_COMPUTE;
            if (sh >= 0 && set->shaders[sh].stage == stage)
                id[k] = vk_translate_id_for(set->shaders[sh].code, set->shaders[sh].max_size, stage, &key[k]);
        }
        if (id[0] && (kind != 1 || id[1]) && vk_pso_add((int)kind, id[0], id[1], state, kind == 1 ? vk_pso_state_size() : 12)) added++;
        // and with the fragment shader this device translates for that draw (an integer output into an integer view:
        // exec.c vk_pso_fragment_key), translated now so that the pre-warm finds it
        ShaderKey fk = key[1];
        int fs = kind == 1 && id[0] && id[1] ? shader_archive_find(set, code[1]) : -1;
        if (fs >= 0 && vk_pso_fragment_key(state, vk_pso_state_size(), &fk)) {
            char why[300] = "";
            maxwell_gmem_base = HEAP_BASE;  // (as worker: global memory relative to the guest heap)
            maxwell_gmem_size = HEAP_MAX;
            uint64_t fid = vk_precompile_one(set->shaders[fs].code, set->shaders[fs].max_size, STAGE_FRAGMENT, &fk, why, sizeof why) >= 0
                               ? vk_translate_id_for(set->shaders[fs].code, set->shaders[fs].max_size, STAGE_FRAGMENT, &fk) : 0;
            if (fid && vk_pso_add((int)kind, id[0], fid, state, vk_pso_state_size())) rekeyed++;  // (not in added: that counts the seed's own records)
            else if (!fid) LOG("[precompile] pipeline seed: fragment shader %016llx as drawn here: %s\n", (unsigned long long)code[1], why);
        }
    }
    if (rekeyed) LOG("[precompile] pipeline seed: %d records also with the fragment shader as this device draws it\n", rekeyed);
    vk_pso_flush();
    return added;
}

// --export-pipeline-seed: this install's list as a seed. The translation ids are matched to binaries and keys
// through the shader key log (every translation the game made is in it) and the archives.
typedef struct { uint64_t id, code; ShaderKey key; } IdMap;
typedef struct { IdMap *m; size_t cap, n; uint8_t *out; size_t nout, cap_out; int missing; } Export;

static void idmap_put(Export *e, uint64_t id, uint64_t code, const ShaderKey *key) {
    if ((e->n + 1) * 2 > e->cap) {
        size_t cap = e->cap ? e->cap * 2 : 1 << 16;
        IdMap *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < e->cap; i++) {
            if (!e->m[i].id) continue;
            size_t j = e->m[i].id & (cap - 1);
            while (t[j].id) j = (j + 1) & (cap - 1);
            t[j] = e->m[i];
        }
        free(e->m);
        e->m = t;
        e->cap = cap;
    }
    size_t j = id & (e->cap - 1);
    while (e->m[j].id && e->m[j].id != id) j = (j + 1) & (e->cap - 1);
    if (!e->m[j].id) e->n++;
    e->m[j] = (IdMap){id, code, *key};
}

static const IdMap *idmap_get(const Export *e, uint64_t id) {
    if (!e->cap) return NULL;
    size_t j = id & (e->cap - 1);
    while (e->m[j].id && e->m[j].id != id) j = (j + 1) & (e->cap - 1);
    return e->m[j].id ? &e->m[j] : NULL;
}

static int export_rec(void *ctx, int kind, const uint64_t id[2], const void *state, size_t n) {
    Export *e = ctx;
    const IdMap *m[2] = {idmap_get(e, id[0]), kind == 1 ? idmap_get(e, id[1]) : NULL};
    if (!m[0] || (kind == 1 && !m[1])) { e->missing++; return 0; }
    size_t rs = seed_rec_size();
    if (e->nout + rs > e->cap_out) {
        e->cap_out = e->cap_out ? e->cap_out * 2 : rs * 1024;
        e->out = realloc(e->out, e->cap_out);
    }
    uint8_t *r = e->out + e->nout;
    memset(r, 0, rs);
    uint32_t k = (uint32_t)kind;
    memcpy(r, &k, 4);
    uint64_t code[2] = {m[0]->code, m[1] ? m[1]->code : 0};
    memcpy(r + 4, code, 16);
    memcpy(r + 20, &m[0]->key, sizeof(ShaderKey));
    if (m[1]) memcpy(r + 20 + sizeof(ShaderKey), &m[1]->key, sizeof(ShaderKey));
    memcpy(r + 20 + 2 * sizeof(ShaderKey), state, n < vk_pso_state_size() ? n : vk_pso_state_size());
    e->nout += rs;
    return 1;
}

bool shader_precompile_export_seed(const char *romfs, const char *out, char *why, size_t nwhy) {
    SaSet set;
    if (!shader_archive_scan(romfs, &set, NULL, NULL, why, nwhy)) return false;
    VkKeyLogEntry *log;
    int nlog = vk_keylog_read(&log);
    Export e = {0};
    for (int i = 0; i < nlog; i++) {
        int k = shader_archive_find(&set, log[i].code);
        if (k < 0 || (int)log[i].stage != set.shaders[k].stage) continue;
        uint64_t id = vk_translate_id_for(set.shaders[k].code, set.shaders[k].max_size, set.shaders[k].stage, &log[i].key);
        idmap_put(&e, id, set.shaders[k].hash, &log[i].key);
    }
    int n = vk_pso_records(export_rec, &e);
    bool ok = false;
    uLongf zn = compressBound((uLong)e.nout);
    uint8_t *z = malloc(zn ? zn : 1);
    if (z && compress2(z, &zn, e.out ? e.out : (const uint8_t *)"", (uLong)e.nout, 9) == Z_OK) {
        SeedHeader h;
        memset(&h, 0, sizeof h);
        memcpy(h.magic, SEED_MAGIC, 8);
        h.version = 1;
        h.nrecs = (uint32_t)n;
        h.key_size = sizeof(ShaderKey);
        h.state_size = (uint32_t)vk_pso_state_size();
        h.zsize = (uint32_t)zn;
        FILE *f = fopen(out, "wb");
        ok = f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(z, 1, zn, f) == zn;
        if (f && fclose(f)) ok = false;
        if (!ok) snprintf(why, nwhy, "cannot write %s", out);
    } else {
        snprintf(why, nwhy, "deflate failed");
    }
    LOG("[precompile] pipeline seed: %d of the list's pipelines written to %s (%d whose shaders the key log does not name; "
        "%d keys known), %.1f KB\n", n, out, e.missing, (int)e.n, zn / 1024.0);
    free(z);
    free(e.out);
    free(e.m);
    free(log);
    shader_archive_free(&set);
    return ok;
}

static void status_path(char *out, size_t n) { vk_cache_path(out, n, "precompiled.txt"); }

// cache/precompiled.txt: the shader version with the device's translation variant (vk_shader_version_full), then
// "<shaders> <YYYY-MM-DD>". Another variant (the global memory switches changed with a driver, a device or a new
// default) means the global memory shaders' translations and libraries are missing: offered again, which only redoes
// those (the rest are cache hits).
int shader_precompile_status(int *shaders, char *date, int n) {
    char path[512], version[128] = "", day[32] = "";
    int count = 0;
    status_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(version, sizeof version, f) || fscanf(f, "%d %31s", &count, day) != 2) version[0] = 0;
    fclose(f);
    version[strcspn(version, "\r\n")] = 0;
    if (!version[0]) return 0;
    if (shaders) *shaders = count;
    if (date && n > 0) snprintf(date, (size_t)n, "%s", day);
    // (the shaders' libraries go with the GPU and driver: a new driver drops them)
    return strcmp(version, vk_shader_version_full()) || !vk_precompiled_cache_ok() ? 2 : 1;
}

bool shader_precompile_run(ShaderPrecompile *p, const char *romfs) {
    uint64_t t0 = SDL_GetTicksNS();
    atomic_store(&p->done, 0);
    atomic_store(&p->total, 1000);
    atomic_store(&p->state, SP_READING);
    SaSet set;
    if (!shader_archive_scan(romfs, &set, scan_progress, p, p->why, sizeof p->why)) {
        atomic_store(&p->state, SP_FAILED);
        return false;
    }
    // what the shader key log says: keys by binary, and attribute kinds by archive
    VkKeyLogEntry *log;
    int nlog = vk_keylog_read(&log);
    int (*seen)[32][5] = calloc((size_t)set.nsources, sizeof *seen);
    int origin[2] = {0}, depth[2] = {0};
    for (int i = 0; i < nlog; i++) {
        if (log[i].stage != STAGE_VERTEX) continue;
        origin[log[i].key.flip_y]++;
        depth[log[i].key.depth_minus_one]++;
        int k = shader_archive_find(&set, log[i].code);
        if (k < 0) continue;
        uint32_t in = vk_sph_inputs(set.shaders[k].code, STAGE_VERTEX);
        for (int a = 0; a < 32; a++)
            if ((in >> a) & 1 && log[i].key.attr_kind[a] < 5) seen[set.shaders[k].source][a][log[i].key.attr_kind[a]]++;
    }
    bool flip_y = origin[1] > origin[0], depth_minus_one = depth[1] >= depth[0];  // (BOTW: 0 and 1)
    // the jobs: per shader its predicted key, then the logged ones
    Jobs J = {0};
    for (int i = 0; i < set.nshaders; i++) {
        const SaShader *s = &set.shaders[i];
        ShaderKey k;
        memset(&k, 0, sizeof k);
        k.glsl = 1;
        if (s->stage == STAGE_VERTEX) {
            k.flip_y = flip_y;
            k.depth_minus_one = depth_minus_one;
            uint32_t in = vk_sph_inputs(s->code, STAGE_VERTEX);
            const char *src = set.sources[s->source];
            for (int a = 0; a < 32; a++) {
                if (!((in >> a) & 1)) continue;
                int best = -1, most = 0;
                for (int c = 0; c < 5; c++)
                    if (seen[s->source][a][c] > most) most = seen[s->source][a][c], best = c;
                if (best < 0) {
                    best = 0;
                    for (size_t t = 0; t < sizeof kinds / sizeof kinds[0]; t++) {
                        size_t ls = strlen(src), lt = strlen(kinds[t].archive);
                        if (kinds[t].attr == a && ls >= lt && !strcmp(src + ls - lt, kinds[t].archive)) best = kinds[t].kind;
                    }
                }
                k.attr_kind[a] = (uint8_t)best;
            }
        } else if (s->stage == STAGE_FRAGMENT) {
            k.vs_out_mask = vk_sph_inputs(s->code, STAGE_FRAGMENT);
        } else {
            k.shared_size = s->shared;
        }
        vk_key_normalize(s->code, s->stage, &k);
        add_job(&J, i, &k, false);
    }
    for (int i = 0; i < nlog; i++) {
        int k = shader_archive_find(&set, log[i].code);
        if (k >= 0 && (int)log[i].stage == set.shaders[k].stage) add_job(&J, k, &log[i].key, false);
    }
    char seed_path[1100];
    const char *seed_why = "no file";
    int nseed = 0, nseed_keys = 0;
    uint8_t *seed = seed_find(seed_path, sizeof seed_path) ? seed_read(seed_path, &nseed, &seed_why) : NULL;
    if (seed) nseed_keys = seed_add_jobs(&J, &set, seed, nseed);
    int nmvec = getenv("SAVAGEWIND_PRECOMPILE_NO_MVEC") ? 0 : add_mvec_jobs(&J, &set);
    Job *jobs = J.jobs;
    int njobs = J.n;
    free(J.set);
    free(seen);
    free(log);
    LOG("[precompile] %d shaders in %d archives (%llu files, %.0f MB) read in %.1f s: %d translations to make (%d of them "
        "motion vector variants)\n", set.nshaders, set.nsources, (unsigned long long)set.files, set.bytes / 1048576.0,
        (SDL_GetTicksNS() - t0) / 1e9, njobs, nmvec);
    if (seed) LOG("[precompile] pipeline seed %s: %d pipelines, %d keys of its own\n", seed_path, nseed, nseed_keys);
    else LOG("[precompile] pipeline seed: none (%s: %s)\n", seed_path, seed_why);
    // translate and compile them
    Work w = {.p = p, .set = &set, .jobs = jobs, .njobs = njobs};
    atomic_store(&p->done, 0);
    atomic_store(&p->total, njobs);
    atomic_store(&p->state, SP_COMPILING);
    int nt = SDL_GetNumLogicalCPUCores();
    if (nt < 1) nt = 1;
    if (nt > 32) nt = 32;
    pthread_t th[32];
    // Even one worker can drain the queue. Only join threads that started.
    p->pipelines = 0;
    const char *no_workers = NULL;
    int started = 0, err = 0;
    for (int i = 0; i < nt; i++) {
        err = pthread_create(&th[started], NULL, worker, &w);
        if (!err) started++;
    }
    if (!started && njobs) { no_workers = "shader"; goto finish; }
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
    vk_keylog_flush();
    LOG("[precompile] %d translations in %.1f s on %d threads: %d made, %d were cached, %d failed, %d motion variants the "
        "translator refuses (not drawn either)\n", njobs, (SDL_GetTicksNS() - t0) / 1e9, started, atomic_load(&w.made),
        atomic_load(&w.cached), atomic_load(&w.failed), atomic_load(&w.mvec_failed));
    // into the pipeline cache: the compute pipelines (their whole state is known: the group size); with graphics
    // pipeline libraries (exec.c), every vertex and fragment shader's libraries, into a cache of their own
    // (cache/vk_precompiled.bin, device.c). Without them, whole pipelines only
    // with SAVAGEWIND_PRECOMPILE_PIPELINES=1, one per program: those take ~0.85 GB of pipeline cache and help less
    // (in a walk where the driver had seen nothing: 12.7 -> 8.4 s of compiles on the render thread), since a later
    // draw with other blending, target formats or write masks costs the driver much of a compile again.
    bool graphics = !g_vk.gpl && getenv("SAVAGEWIND_PRECOMPILE_PIPELINES") != NULL;
    // A driver that keeps taking setup down: each crash leaves out the one compile it was in, and Intel's last driver
    // for Skylake (HD Graphics 530, 31.0.101.2111) died in another one start after start, 12 left out and no end in
    // sight (#1554): no way into the game. After SETUP_CRASHES_MAX setups in a row stopped by the driver, the pipelines
    // are left to the game, built where first drawn (as with Esc during setup, which played there: #1307).
    bool driver_stops = false;
    driver_crashes_forget();
    if (!atomic_load(&p->cancel)) {  // (stopped before the pipelines: the next setup counts it)
        char ipath[1024], cpath[1024];
        vk_cache_path(ipath, sizeof ipath, "vk_precompile_inflight.bin");
        vk_cache_path(cpath, sizeof cpath, "vk_precompile_crashes.txt");
        FILE *f = fopen(ipath, "rb");
        if (f) {
            fclose(f);
            int crashes = 0;
            FILE *c = fopen(cpath, "r");
            if (c) { if (fscanf(c, "%d", &crashes) != 1) crashes = 0; fclose(c); }
            crashes++;
            if ((c = fopen(cpath, "w"))) fprintf(c, "%d\n", crashes), fclose(c);
            if (crashes >= SETUP_CRASHES_MAX) {
                driver_stops = true;
                remove(ipath);  // (inflight_open would leave out one more compile: nothing is compiled now)
                LOG("[precompile] the driver stopped setup %d times in a row: the pipelines are left to the game "
                    "(built where it first draws them)\n", crashes);
            }
        } else remove(cpath);  // (the last setup returned)
    }
    if (g_vk.dev && !atomic_load(&p->cancel) && !getenv("SAVAGEWIND_PRECOMPILE_NO_PIPELINES") && !driver_stops) {
        int *first = malloc(sizeof *first * (size_t)(set.nshaders ? set.nshaders : 1));  // shader -> its predicted job
        for (int i = 0; i < set.nshaders; i++) first[i] = -1;
        for (int i = 0; i < njobs; i++)
            if (first[jobs[i].shader] < 0) first[jobs[i].shader] = i;
        Pair *pairs = malloc(sizeof *pairs * (size_t)(set.nprograms ? set.nprograms : 1));
        int np = 0;
        for (int i = 0; i < set.nprograms; i++) {
            const SaProgram *g = &set.programs[i];
            Pair pr = {-1, -1, -1};
            if (g->cs >= 0) pr.cs = first[g->cs];
            else pr.vs = first[g->vs], pr.fs = first[g->fs];
            if ((g->cs >= 0 && pr.cs >= 0) || (graphics && g->cs < 0 && pr.vs >= 0 && pr.fs >= 0)) pairs[np++] = pr;
        }
        // (only said: closing it now changes nothing, the driver gave its cache away as this process started)
        if (vk_precompiled_shared())
            LOG("[precompile] another savagewind.exe was open as this one started: NVIDIA's driver may not read these shaders "
                "at a later start, and then they are made again, once\n");
        if (g_vk.gpl) {  // (every key's: the predicted, the logged ones that differ, the motion vector variants)
            pairs = realloc(pairs, sizeof *pairs * (size_t)(np + njobs + 1));
            for (int i = 0; i < njobs; i++) {
                int stage = set.shaders[jobs[i].shader].stage;
                if (stage == STAGE_COMPUTE) continue;
                pairs[np++] = stage == STAGE_VERTEX ? (Pair){i, -1, -1} : (Pair){-1, i, -1};
            }
        }
        qsort(pairs, (size_t)np, sizeof *pairs, pair_cmp);
        int nu = 0, nendless = 0, nloop = 0, nloop_fs = 0;
        uint8_t *loop_fs = calloc((size_t)set.nshaders + 1, 1);  // (amd_loop_shadow by shader: 0 not asked, 1 no, 2 yes)
        for (int i = 0; i < np; i++) {
            if (driver_endless(pair_shader(&w, &pairs[i]))) { nendless++; continue; }
            int fs = pairs[i].fs >= 0 ? jobs[pairs[i].fs].shader : -1;
            if (fs >= 0 && !loop_fs[fs]) loop_fs[fs] = amd_loop_shadow(&set.shaders[fs]) ? 2 : 1, nloop_fs += loop_fs[fs] == 2;
            if (fs >= 0 && loop_fs[fs] == 2) { nloop += !i || memcmp(&pairs[i], &pairs[i - 1], sizeof *pairs); continue; }
            if (!nu || memcmp(&pairs[i], &pairs[nu - 1], sizeof *pairs)) pairs[nu++] = pairs[i];
        }
        free(loop_fs);
        if (nendless) LOG("[precompile] shader %016llx left to the game: AMD's own shader compiler never finishes it (#1766)\n",
                          (unsigned long long)AMD_SC_ENDLESS_FS);
        if (nloop) LOG("[precompile] %d light shaft shaders (%d compiles) left to the game: AMD's driver crashes compiling some of "
                       "them (a depth-compare sample in a loop, #1766 #1796 #1800 #1797)\n", nloop_fs, nloop);
        Work *pw = malloc(sizeof *pw);  // (on the heap: pipe_watch may leave threads that still touch it)
        memcpy(pw, &w, sizeof w);
        pw->pairs = pairs;
        pw->npairs = nu;
        pw->need_mb = malloc(sizeof *pw->need_mb * (size_t)(nu ? nu : 1));
        pw->order = malloc(sizeof *pw->order * (size_t)(nu ? nu : 1));
        for (int i = 0; i < nu; i++) pw->need_mb[i] = pair_need_mb(pw, &pairs[i]), pw->order[i] = i;
        sort_need = pw->need_mb;
        qsort(pw->order, (size_t)nu, sizeof *pw->order, by_need_desc);
        pw->next_big = 0;
        pw->next_small = nu - 1;
        pw->used_mb = 0;
        const char *mem = getenv("SAVAGEWIND_PRECOMPILE_MEM_MB");
        pw->budget_mb = mem && atoll(mem) > 0 ? atoll(mem) : (int64_t)SDL_GetSystemRAM() / 4;
        pthread_mutex_init(&pw->lock, NULL);
        pthread_cond_init(&pw->cond, NULL);
        atomic_store(&pw->next, 0);
        atomic_store(&p->done, 0);
        atomic_store(&p->total, nu);
        atomic_store(&p->state, SP_PIPELINES);
        uint64_t tp = SDL_GetTicksNS();
        // After a driver took setup down, one compile at a time: the next crash names the one compile that caused it
        // (with 8 threads each crash left out 8, 7 of them fine, and setup came back to it over and over: #589, Intel
        // UHD 620), and a driver that breaks with compiles on several threads at once gets through. Not when the crash
        // named its compile itself (crashed_take).
        int npt = nt;
        vk_cache_path(crashed_path, sizeof crashed_path, "vk_precompile_crashed.bin");
        uint64_t crashed = crashed_take();
        {
            char ipath[1024];
            vk_cache_path(ipath, sizeof ipath, "vk_precompile_inflight.bin");
            FILE *f = fopen(ipath, "rb");
            if (f && !crashed) {
                npt = 1;
                LOG("[precompile] pipelines one at a time (the last setup was stopped by the driver)\n");
            }
            if (f) fclose(f);
        }
        inflight_open(npt, crashed);
        for (int i = 0; i < npt; i++) {
            pw->th[i].w = pw;
            atomic_store(&pw->th[i].pair, -1);
            atomic_store(&pw->th[i].out, false);
        }
        atomic_store(&note_work, pw);
        rt_setup_crash_note = pipe_crash_note;
        // Keep the slots contiguous: pipe_watch would take an unstarted thread for a stalled driver.
        started = 0;
        for (int i = 0; i < npt; i++) {
            err = pthread_create(&th[started], NULL, pipe_worker, &pw->th[started]);
            if (!err) started++;
        }
        bool left = started && pipe_watch(pw, th, started);
        if (!left) atomic_store(&note_work, NULL);
        inflight_close();  // (returned: a compile left to a stuck driver is pipe_watch's, not a crash)
        if (!started && nu) { no_workers = "pipeline"; goto release_pipelines; }
        {
            char cpath[1024];
            vk_cache_path(cpath, sizeof cpath, "vk_precompile_crashes.txt");
            remove(cpath);  // (setups stopped in a row: none now)
        }
        p->pipelines = atomic_load(&pw->built);
        extern void vk_pipeline_cache_save(void);
        vk_pipeline_cache_save();
        if (g_vk.gpl) vk_precompiled_cache_save();
        LOG("[precompile] %d %s: %d built in %.1f s\n", nu, g_vk.gpl ? "shaders and compute programs (pipeline libraries)" : "programs",
            p->pipelines, (SDL_GetTicksNS() - tp) / 1e9);
        int added = 0;
        if (seed && !atomic_load(&p->cancel)) {  // (the list's header names the device: only with one)
            added = seed_import(&set, seed, nseed);
            LOG("[precompile] pipeline seed: %d pipelines added to the pipeline list (%d were there or have no shader here)\n",
                added, nseed - added);
        }
        // Pre-warmed again with the seed's new records (so that the boot right after this setup pre-warms them, not only
        // the next start), and also when translations were made here: the pre-warm of this start ran before them and
        // skipped every pipeline whose shaders were not translated yet. The first start after an update (a nightly's new
        // translator: 22159 translations, none cached) skipped all 17950 pipelines of the list, and every one was linked
        // where first drawn for the whole session - dips at the "You got" box's way in and out, 138 -> 120 fps (#1510).
        if (!atomic_load(&p->cancel) && (added || atomic_load(&w.made))) vk_pso_rewarm();
release_pipelines:
        free(first);
        if (!left) {
            free(pairs);
            free(pw->order);
            free(pw->need_mb);
            pthread_mutex_destroy(&pw->lock);
            pthread_cond_destroy(&pw->cond);
            free(pw);
        }
    }
finish:
    free(seed);
    p->shaders = set.nshaders;
    p->keys = njobs;
    p->made = atomic_load(&w.made);
    p->cached = atomic_load(&w.cached);
    p->failed = atomic_load(&w.failed);
    free(jobs);
    shader_archive_free(&set);
    if (atomic_load(&p->cancel)) {
        atomic_store(&p->state, SP_CANCELLED);
        return false;
    }
    if (no_workers) {
        snprintf(p->why, sizeof p->why, "could not start any %s workers (pthread_create: %d)", no_workers, err);
        atomic_store(&p->state, SP_FAILED);
        return false;
    }
    p->seconds = (SDL_GetTicksNS() - t0) / 1e9;
    char path[512];
    status_path(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (f) {
        time_t now = time(NULL);
        char date[32];
        strftime(date, sizeof date, "%Y-%m-%d", localtime(&now));
        fprintf(f, "%s\n%d %s\n", vk_shader_version_full(), p->shaders, date);
        fclose(f);
    }
    atomic_store(&p->state, SP_DONE);
    return true;
}
