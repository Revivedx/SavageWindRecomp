// Savage Wind entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "gamebuild.h"
#include "gamelib.h"
#include "game_file_check.h"
#include "game_sites.h"
#include "achievements.h"
#include "paths.h"
#include "post_update.h"
#include "steam_shortcuts.h"
#include "nvn/maxwell/shader.h"
#include "nvn/shader_archive.h"
#ifndef SW_METAL
#include "nvn/precompile.h"
#include "nvn/vulkan/shaders.h"  // (the shader key log: --scan-shaders)
#endif
#include "nup_mount.h"
#include "nup_convert.h"
#include "romfs_image.h"
#include "services/save_convert.h"
#include "services/save_profiles.h"
#include "codemods.h"
#include "mods.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"
#include "control.h"
#include "cli.h"
#include "launch_flags_boot.h"
#include "pouch_room.h"
#include "start_watch.h"

const char *g_romfs_dir;
uint64_t g_program_id;

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// Newer SDKs (BOTW 1.8.2's) also take x4, called if nnMain returns, before nninitFinalizeSdkModule
// and nnosQuickExit: the finalizers of what x3 set up (the SDK's never run: the exit is quick).
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

static void module_fini(Cpu *c, Module *m) {  // DT_FINI, else the fini_array backwards
    LOG("fini %s (DT_FINI %llx, %llu fini_array entries)\n", m->name, m->fini, m->fini_array_sz / 8);
    if (m->fini) { guest_call(c, m->fini); return; }
    for (uint64_t i = m->fini_array_sz / 8; i-- > 0;) {
        uint64_t fn = ((uint64_t *)m->fini_array)[i];
        if (fn) guest_call(c, fn);
    }
}

// x2 runs the SDK's; x3 the others, once the heap is up (their constructors may allocate), dependencies first: the
// reverse of load order, subsdk9..0 then main. x4 undoes x3 in load order: main, then subsdk0..9.
static void rtld_init_sdk(Cpu *c) { module_init(c, loader_module("sdk")); }
static void rtld_init_main(Cpu *c) {
    for (int i = g_nmodules - 1; i >= 0; i--) {
        if (i == (int)*gamelib_tables()->nmodules - 1) codemods_started();  // (the mods' modules come after the game's)
        if (!strcmp(g_modules[i].name, "sdk")) continue;
        module_init(c, &g_modules[i]);
        codemods_sync();
    }
    extern void rt_title_menu_prepare(void);  // runtime/ui/game_options.mm: tables the constructors filled
    rt_title_menu_prepare();
}
static void rtld_fini_main(Cpu *c) {
    LOG("nnMain returned\n");
    for (int i = 0; i < g_nmodules; i++)
        if (strcmp(g_modules[i].name, "sdk")) module_fini(c, &g_modules[i]);
}

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    if (plat_reserve_guest(GUEST_LO, GUEST_HI)) return;
    const char *tries = getenv("SAVAGEWIND_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("SAVAGEWIND_REEXEC", buf, 1);
    plat_exec_wait(NULL);
    perror("re-exec");
    exit(1);
}

// ------------------------------------------------------------------ boot / in-place reboot
// Going back to the start screen reboots the game inside this process: the window, GPU device, settings and shader
// caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the main thread, which then: stops every
// guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call / wait), resets the renderer (textures,
// address-keyed caches) and all per-boot host state (RT_ON_RESET hooks: services, HLE features, audio), empties the
// kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n", kind == RT_REBOOT_TITLE ? "start screen" : "boot");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// SAVAGEWIND_REBOOT_AT=<frame>:<game | title>[,...] (test): at that presented frame, reboot the game in place, or go
// back to the start screen (with SAVAGEWIND_LAUNCHER_AUTOPLAY it plays again). Frames count on across reboots. Called
// by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("SAVAGEWIND_REBOOT_AT"); }
    long at;
    char what[128];
    if (!next || !*next || sscanf(next, "%ld:%127[^,]", &at, what) != 2 || (long)frame < at) return;
    next = strchr(next, ',');
    if (next) next++;
    rt_request_reboot(!strcmp(what, "title") ? RT_REBOOT_TITLE : RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); exit(0); }
}

static void teardown(void) {
    extern void prof_shutdown(void);
    prof_shutdown();  // finish sampling before guest thread handles or the game library can be replaced
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    extern void nvn_queue_idle(void);
    nvn_queue_idle();  // (runtime/nvn/objects.c: what the game submitted has run)
    backend_clear_window();
    backend_reset();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    kernel_reset();
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

RT_ON_RESET(crash_files_reset) { gfc_recent_init(NULL); }

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    mods_session_begin(NULL);

    char why[512];
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    start_watch_step("the game's code is loaded");
    const char *check_files = getenv("SAVAGEWIND_CRASH_FILE_CHECK");
    gfc_recent_init(check_files && !strcmp(check_files, "1") ? g_game_version : NULL);
    codemods_load(exefs, reboot_idle);
    loader_load(exefs);
    { extern void fs_title_version_patch(void); fs_title_version_patch(); }  // (runtime/services/fs.c)
    { extern void settings_load(void); settings_load(); }
    { extern void language_booted(void); language_booted(); }  // (runtime/language.c)
    plat_cpu_placement();
    kernel_init();
    dispatch_init();
    { extern void rupees_start(void); rupees_start(); }  // (Cheats > Infinite rupees, `rupees`: runtime/rupees.c)
    { extern void collectibles_start(void); collectibles_start(); }  // (Cheats > Collectible hints on the map: collectibles.c)
    { extern void jpeg_debug_init(void); jpeg_debug_init(); }

    GfcNpdm npdm = {44, 0x100000, g_program_id};  // (a version without known values and no file: as it was)
    const GfcNpdm *known = gfc_npdm_known(g_game_version);
    bool npdm_ok = false;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        static uint8_t data[GFC_NPDM_MAX];
        npdm_ok = gfc_npdm_read(data, fread(data, 1, sizeof data, f), &npdm);
        fclose(f);
    }
    if (known && !(npdm_ok && gfc_npdm_same(&npdm, known))) {  // (#1847: never a reason to stop)
        LOG("main.npdm: not what version %s has, its own values used\n", g_game_version);
        npdm = *known;
    }
    const int prio = npdm.priority;
    const uint32_t stack_size = npdm.stack;
    g_program_id = npdm.program;
    LOG("main thread: prio %d, stack 0x%x, program %016llx\n", prio, stack_size, (unsigned long long)g_program_id);

    // nn::init::Start(thread_handle, args_region, init_sdk, init_main[, fini_main]): with x4 in newer SDKs
    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    bool has_fini = start != 0;
    if (!start) start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) FATAL("nn::init::Start not found\n");
    LOG("nn::init::Start at %llx (%s)\n", (unsigned long long)start, has_fini ? "init, init, fini" : "init, init");
    uint64_t init_sdk = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t init_main = hle_register("<rtld_init_main>", rtld_init_main);
    uint64_t fini_main = has_fini ? hle_register("<rtld_fini_main>", rtld_fini_main) : 0;
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    start_watch_step("the game starts");
    kernel_run_main(t, t->handle, 0, init_sdk, init_main, fini_main);
}

// --scan-shaders: what runtime/nvn/shader_archive.c finds in the game's RomFS image (a check of the enumeration the
// shader precompilation uses).
static int scan_shaders(const char *root) {
    char image[1100], why[256] = "";
    snprintf(image, sizeof image, "%s/romfs", root);
    SaSet set;
    uint64_t t0 = plat_now_ns();
    if (!shader_archive_scan(image, &set, NULL, NULL, why, sizeof why)) { fprintf(stderr, "[shaders] %s\n", why); return 1; }
    int n[6] = {0}, prog[3] = {0};
    for (int i = 0; i < set.nshaders; i++) n[set.shaders[i].stage]++;
    for (int i = 0; i < set.nprograms; i++) prog[set.programs[i].cs >= 0 ? 2 : 0]++;
    fprintf(stderr, "[shaders] %llu files (%llu MB) in %.1f s: %d archives, %d programs (%d compute), %d shaders: %d vertex, "
            "%d fragment, %d compute\n", (unsigned long long)set.files, (unsigned long long)(set.bytes >> 20),
            (plat_now_ns() - t0) / 1e9, set.nsources, set.nprograms, prog[2], set.nshaders, n[STAGE_VERTEX], n[STAGE_FRAGMENT],
            n[STAGE_COMPUTE]);
#ifndef SW_METAL
    {   // the shader key log of earlier sessions (SAVAGEWIND_CACHE_DIR): which of the shaders the game drew are in the
        // archives found, and the vertex attribute kinds they were drawn with, by archive and attribute
        VkKeyLogEntry *e;
        int n = vk_keylog_read(&e), found[6] = {0}, all[6] = {0};
        int (*kinds)[32][5] = calloc((size_t)set.nsources + 1, sizeof *kinds);
        for (int i = 0; i < n; i++) {
            if (e[i].stage > 5) continue;
            all[e[i].stage]++;
            int k = shader_archive_find(&set, e[i].code);
            if (k >= 0) found[e[i].stage]++;
            if (e[i].stage != STAGE_VERTEX) continue;
            uint32_t in = k >= 0 ? vk_sph_inputs(set.shaders[k].code, STAGE_VERTEX) : 0;
            for (int a = 0; a < 32; a++)
                if ((in >> a) & 1 && e[i].key.attr_kind[a] < 5) kinds[k >= 0 ? set.shaders[k].source : set.nsources][a][e[i].key.attr_kind[a]]++;
        }
        if (n)
            fprintf(stderr, "[shaders] key log: %d shader keys; found in the archives: vertex %d of %d, fragment %d of %d, compute %d of %d\n",
                    n, found[STAGE_VERTEX], all[STAGE_VERTEX], found[STAGE_FRAGMENT], all[STAGE_FRAGMENT], found[STAGE_COMPUTE], all[STAGE_COMPUTE]);
        for (int src = 0; src <= set.nsources && n; src++)
            for (int a = 0; a < 32; a++) {
                int *c = kinds[src][a];
                if (c[1] + c[2] + c[3] + c[4])
                    fprintf(stderr, "  attribute %2d: float %d, int %d, uint %d, int->float %d, uint->float %d  %s\n", a, c[0], c[1], c[2], c[3], c[4],
                            src < set.nsources ? set.sources[src] : "(not in the archives)");
            }
        free(kinds);
        free(e);
    }
#endif
    if (getenv("SAVAGEWIND_SCAN_LIST")) {
        int *per = calloc((size_t)set.nsources, sizeof *per);
        for (int i = 0; i < set.nshaders; i++) per[set.shaders[i].source]++;
        for (int i = 0; i < set.nsources; i++) if (per[i] || getenv("SAVAGEWIND_SCAN_LIST")[0] == '2') fprintf(stderr, "  %5d %s\n", per[i], set.sources[i]);
        free(per);
    }
    shader_archive_free(&set);
    return 0;
}

#ifndef SW_METAL
// --precompile-shaders: the shader precompilation without the start screen (runtime/nvn/precompile.h);
// --precompile-shaders-if-needed: only when they aren't precompiled for this GPU and driver yet. The pipelines
// need the Vulkan device: a window is made for it (SAVAGEWIND_PRECOMPILE_NO_PIPELINES=1: translations and SPIR-V
// only, no window).
// SAVAGEWIND_PREPARE_PROGRESS=<file>, set by --prepare for the process it starts (launcher.mm prepare_shaders): how far
// it is goes to that file, the window stays hidden, and without a display there is nothing to do.
static void *precompile_progress(void *arg) {
    ShaderPrecompile *p = arg;
    const char *to = getenv("SAVAGEWIND_PREPARE_PROGRESS");
    while (atomic_load(&p->state) < SP_DONE) {
        FILE *f = to ? fopen(to, "wb") : NULL;
        if (f) fprintf(f, "%.4f %d\n", shader_precompile_progress(p), atomic_load(&p->state)), fclose(f);
        if (!to) fprintf(stderr, "\r[precompile] %3d%%", (int)(shader_precompile_progress(p) * 100));
        SDL_Delay(500);
    }
    return NULL;
}

bool ui_window_init_cli(void);  // (runtime/nvn/vulkan/device.c: the device on a hidden window; false: no display)
extern bool vk_pso_prewarm_running(void);
extern void vk_pso_prewarm_stop(void);
extern void vk_pipeline_cache_save(void);
static void prewarm_finish(void) {  // the pipelines' pre-warm that is going: built and kept
    double w0 = plat_now_ns() / 1e9;
    while (vk_pso_prewarm_running()) SDL_Delay(100);
    vk_pipeline_cache_save();
    fprintf(stderr, "[precompile] pipelines pre-warmed and saved (%.1f s)\n", plat_now_ns() / 1e9 - w0);
}
static int precompile_shaders(const char *root, bool if_needed) {
    extern void ui_window_init(void);  // (the Vulkan device, for the pipelines; SAVAGEWIND_HIDDEN keeps the window hidden)
    if (getenv("SAVAGEWIND_PREPARE_PROGRESS")) {
        if (!ui_window_init_cli()) {
            fprintf(stderr, "[precompile] no display: left for the first start\n");
            return 1;
        }
    } else if (!getenv("SAVAGEWIND_PRECOMPILE_NO_PIPELINES")) ui_window_init();
    // --precompile-shaders-if-needed: nothing to do when they were made for this translator, GPU and driver (the
    // status needs the device made above: without it a new driver isn't seen). For a launcher or script that calls
    // it before every start: a run on precompiled shaders still makes every library again (about a minute).
    if (if_needed) {
        char date[32] = "";
        int nsh = 0;
        if (shader_precompile_status(&nsh, date, sizeof date) == 1) {
            fprintf(stderr, "[precompile] up to date: %d shaders, %s\n", nsh, date);
            // (after a crash in the last run's pre-warm: this one's, begun with the device, has to get to its end here
            // too, or the crashes left in it would close the game at its start)
            if (shader_apart_process()) prewarm_finish();
            else vk_pso_prewarm_stop();  // (the one begun with the device: stopped before the exit)
            return 0;
        }
    }
    char image[1100];
    snprintf(image, sizeof image, "%s/romfs", root);
    static ShaderPrecompile p;
    pthread_t t;
    bool started = pthread_create(&t, NULL, precompile_progress, &p) == 0;
    bool ok = shader_precompile_run(&p, image);
    if (started) pthread_join(t, NULL);
    fprintf(stderr, "\n[precompile] %s: %d shaders, %d translations (%d made, %d cached, %d failed) in %.1f s%s%s\n",
            ok ? "done" : "stopped", p.shaders, p.keys, p.made, p.cached, p.failed, p.seconds, ok ? "" : ": ", ok ? "" : p.why);
    if (!getenv("SAVAGEWIND_PRECOMPILE_NO_PIPELINES")) prewarm_finish();
#if defined(_WIN32) || defined(__linux__)
    plat_exit_status = ok ? 0 : 1;  // (with a device up, the exit goes through plat_terminate)
#endif
    return ok ? 0 : 1;
}

// --export-pipeline-seed <file>: this install's pipeline list (cache/vk_pipelines.list) as a portable seed that any
// install's precompilation reads (runtime/nvn/vulkan/precompile.c): a developer's playthrough gives every install its
// first boot's pre-warm. Needs the Vulkan device (the list is named after it) and the game files.
static int export_pipeline_seed(const char *root, const char *out) {
    extern void ui_window_init(void);
    ui_window_init();
    char image[1100], why[256] = "";
    snprintf(image, sizeof image, "%s/romfs", root);
    bool ok = shader_precompile_export_seed(image, out, why, sizeof why);
    fprintf(stderr, "[precompile] pipeline seed %s: %s%s\n", ok ? "written" : "NOT written", out, ok ? "" : why);
#if defined(_WIN32) || defined(__linux__)
    plat_exit_status = ok ? 0 : 1;  // (with a device up, the exit goes through plat_terminate)
#endif
    return ok ? 0 : 1;
}
#endif

// --dump-romfs <file>: writes the RomFS image the game reads (runtime/romfs_image.h) to a file, to compare it with
// another build's or check it with RomFS tools (development). Exit status 0 when the image was written.
static int dump_romfs(const char *root, const char *out_path) {
    char dir[1100], why[256] = "";
    snprintf(dir, sizeof dir, "%s/romfs", root);
    RomfsImage *img = romfs_image_open(dir, why, sizeof why);
    if (!img) { fprintf(stderr, "[romfs] cannot read %s: %s\n", dir, why); return 1; }
    FILE *out = fopen(out_path, "wb");
    uint64_t size = romfs_image_size(img), chunk = 8u << 20;
    uint8_t *buf = malloc(chunk);
    bool ok = out != NULL;
    for (uint64_t off = 0; ok && off < size; off += chunk) {
        uint64_t n = size - off < chunk ? size - off : chunk;
        ok = romfs_image_pread(img, buf, n, off) == (ssize_t)n && fwrite(buf, 1, n, out) == n;
        if ((off / chunk) % 64 == 0) fprintf(stderr, "\r[romfs] %llu / %llu MB", (unsigned long long)(off >> 20),
                                             (unsigned long long)(size >> 20));
    }
    if (out && fclose(out) != 0) ok = false;
    if (!ok) remove(out_path);
    free(buf);
    romfs_image_close(img);
    fprintf(stderr, "\n[romfs] %s %s\n", ok ? "wrote" : "failed to write", out_path);
    return ok ? 0 : 1;
}

// The start screen (runtime/ui/launcher.mm), in one of two modes: SETUP sets the game files up and nothing else (a
// plain start before they're ready; the game starts once they are), CONFIG is the whole configuration screen - Play,
// Settings, the game files, Quit ("Savage Wind Configuration", --config; Quit to Start Screen comes back to it).
// SHADERS is SETUP's flow with only the shader precompilation: a plain start whose shaders aren't precompiled for
// this GPU and driver (below).
enum { LAUNCHER_SETUP, LAUNCHER_CONFIG, LAUNCHER_NONE, LAUNCHER_SHADERS };  // (SHADERS: precompile them, then play)
void launcher_run(const char *root, int mode);
bool launcher_game_ready(const char *root);
int launcher_prepare(const char *root, const char *src, const char *to);  // --prepare --game <folder>: the setup, without a window
static void build_code_progress(double fraction, const char *step) {  // (--build-game-code)
    static int last = -1;
    int pc = (int)(fraction * 100);
    if (pc != last) fprintf(stderr, "[gamebuild] %3d%% %s\n", last = pc, step ? step : "");
}
bool launcher_config_key_held(void);  // (macOS: Option held while the app opens)
// The start's steps before a window, in the log (#1281: a start that stayed without a window logged nothing after the
// settings): the step it is in, and how long the one before took.
static void start_step(const char *what) {
    static uint64_t t;
    uint64_t now = plat_now_ns();
    if (t) LOG("[start] %s (the step before: %llu ms)\n", what, (unsigned long long)((now - t) / 1000000));
    else LOG("[start] %s\n", what);
    t = now;
}

int main(int argc, char **argv) {
    // SW Update asks this of a version it has just installed: getting here means every DLL loaded
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--update-health")) return POST_UPDATE_HEALTH_EXIT;
    if (post_update_recover_if_cut()) return 0;  // (a new copy of this program is running now, with its files put back)
    const char *cmd = argc > 1 ? cli_command(argv[1]) : NULL;  // savagewind <command> (runtime/cli.h)
    if (cmd && !strcmp(cmd, "help")) return cli_help(argc > 2 ? argv[2] : NULL);
    if (cmd && !strcmp(cmd, "completion")) return cli_completion(argc > 2 ? argv[2] : NULL);
    if (cmd && !strcmp(cmd, "version")) {
        extern const char *rt_version(void);
        printf("Savage Wind %s (%s)\n", rt_version(), SW_SOURCE);
        return 0;
    }
    cli_out = stdout;
    bool quiet = cmd && strcmp(cmd, "run") && strcmp(cmd, "config") && !(argc > 2 && cli_has(argc - 2, argv + 2, "--verbose"));
    if (cmd) {
        cli_keep_stdout();
        // A command adds to the log instead of starting a new one (the game's last log stays), and in a terminal its
        // own output isn't mixed with the log's lines (--verbose shows them)
        if (strcmp(cmd, "run")) setenv("SAVAGEWIND_LOG_APPEND", "1", 1);
        if (quiet) setenv("SAVAGEWIND_LOG_QUIET", "1", 1);
    }
    plat_init();
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    // every log starts with which Savage Wind made it: the version and the source it was built from (Makefile SW_SOURCE)
    extern const char *rt_version(void);  // (runtime/ui/launcher.mm)
    fprintf(stderr, "[savagewind] Savage Wind %s (%s)\n", rt_version(), SW_SOURCE);
#ifdef _WIN32
    // A crash's report from the start, not from the game's: setup and the start screen crashed in drivers (Intel's,
    // #1502) with nothing in the log to say where (kernel.c installs it again, a no-op)
    extern void crash_handler_install(void);
    crash_handler_install();
#endif
    if (cli_applies_launch_options(cmd)) launch_flags_boot(argc, argv);  // the saved launch options (runtime/launch_flags.h): in the environment before anything reads it
    // -dev (or --dev; a Steam launch option too): the console's developer commands and cheats, as SAVAGEWIND_DEV=1
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-dev") || !strcmp(argv[i], "--dev")) setenv("SAVAGEWIND_DEV", "1", 1);
    control_init();
    const char *root = NULL;  // the game files' folder given as an argument, else the one set up (rt_game_dir)
    bool skip_launcher = getenv("SAVAGEWIND_NO_LAUNCHER") || getenv("SAVAGEWIND_INPUT");  // tests boot straight in
    bool config = false, game_first = false;
    static char arg_root[1024];
    const char *dump = NULL, *seed_out = NULL, *game_src = NULL;
    bool scan = false, precompile = false, precompile_if_needed = false, add_steam = false, prepare = false, build_code = false;
    static char cmd_src[1024];  // (setup's folder: made absolute now, rt_paths_init changes the working directory)
    static char place[1024];  // (--to: the place for the game files; absolute too)
    const char *profile = NULL;
    bool json = false, yes = false, delete_folder = false;
    // (--game takes a folder only with --prepare: a plain --game stays the Steam entry below)
    for (int i = 1; i < argc; i++) prepare |= !strcmp(argv[i], "--prepare");
    for (int i = cmd ? 2 : 1; i < argc && !(cmd && cli_owns_args(cmd)); i++) {
        if (!strcmp(argv[i], "--json")) json = true;
        else if (!strcmp(argv[i], "--yes")) yes = true;
        else if (!strcmp(argv[i], "--verbose")) {}
        else if (cmd && !strcmp(cmd, "convert-nup") && !strcmp(argv[i], "--delete-folder")) delete_folder = true;
        else if (cmd && !strcmp(cmd, "convert-nup") && argv[i][0] != '-' && !cmd_src[0]) {  // (a file to make: its folder is there)
            char dir[1024];
            snprintf(dir, sizeof dir, "%s", argv[i]);
            char *name = dir + strlen(dir);
            while (name > dir && name[-1] != '/' && !(PLAT_EXE_SUFFIX[0] && name[-1] == '\\')) name--;
            const char *file = argv[i] + (name - dir);
            *name = 0;
            if (realpath(argv[i], cmd_src)) {}
            else if (strlen(file) < 5 || strcmp(file + strlen(file) - 4, ".nup") || !realpath(*dir ? dir : ".", cmd_src) ||
                     strlen(cmd_src) + strlen(file) + 2 > sizeof cmd_src) {
                fprintf(cli_out, "savagewind convert-nup: %s isn't a folder, nor a new .nup file in one\n", argv[i]);
                return 2;
            } else {
                char *end = cmd_src + strlen(cmd_src);
                if (end[-1] != '/' && end[-1] != '\\') strcat(cmd_src, "/");
                strcat(cmd_src, file);
            }
        }
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = argv[++i];
        else if (!strcmp(argv[i], "--to") && i + 1 < argc && (prepare || (cmd && !strcmp(cmd, "setup")))) {
            if (!realpath(argv[++i], place)) { fprintf(cli_out, "savagewind: --to %s: no such folder\n", argv[i]); return 2; }
        }
        else if (cmd && !strcmp(cmd, "setup") && argv[i][0] != '-' && !cmd_src[0]) {
            if (!realpath(argv[i], cmd_src)) { fprintf(cli_out, "savagewind setup: %s doesn't exist\n", argv[i]); return 2; }
        }
        else if (!strcmp(argv[i], "--play") || !strcmp(argv[i], "--skip-launcher") ||
                 !strcmp(argv[i], "--no-launcher")) skip_launcher = true;
        else if (!strcmp(argv[i], "--config")) config = true;
        else if (!strcmp(argv[i], "--game")) {
            game_first = true;  // (the Steam entry: into the game when it's ready)
            if (prepare && i + 1 < argc && argv[i + 1][0] != '-') game_src = argv[++i];
        }
        else if (!strcmp(argv[i], "--dump-romfs") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--scan-shaders")) scan = true;
        else if (!strcmp(argv[i], "--add-to-steam")) add_steam = true;
        else if (!strcmp(argv[i], "--precompile-shaders")) precompile = true;
        else if (!strcmp(argv[i], "--build-game-code")) build_code = true;
        else if (!strcmp(argv[i], "--precompile-shaders-if-needed")) precompile = precompile_if_needed = true;
        else if (!strcmp(argv[i], "--export-pipeline-seed") && i + 1 < argc) seed_out = argv[++i];
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
#ifdef __APPLE__
    if (launcher_config_key_held()) config = true;  // (the Mac's "Savage Wind Configuration": Option held)
#endif
    // Started by SWMM+ (its Launch sets SWMM_LAUNCHED=1, with SAVAGEWIND_ROMFS_OVERLAY): straight into the game with the
    // mods, as Steam's game entry - not Configuration, which "Open this screen first" would show. (A new version still
    // sets itself up first; --config still opens Configuration.)
    const char *swmm = getenv("SWMM_LAUNCHED");
    bool from_swmm = swmm && !strcmp(swmm, "1");
    if (from_swmm) game_first = true;
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    // (after it: savagewind.ini is in the data root; before it the file wasn't found where that isn't where we started)
    settings_load();
    if (!g_settings.game_files_dir[0]) {
        char place[sizeof g_settings.game_files_dir];
        if (rt_game_links_place(place, sizeof place)) snprintf(g_settings.game_files_dir, sizeof g_settings.game_files_dir, "%s", place);
    }
    if (g_settings.game_files_dir[0])
        LOG("[settings] game files in %s\n", g_settings.game_files_dir);
    rt_set_game_dir(g_settings.game_files_dir);
    if (g_settings.game_files_dir[0]) rt_game_links_update();
    if (!root) root = rt_game_dir();
    if (from_swmm) LOG("[launcher] started by SWMM+: straight into the game%s\n", config ? " (--config: Configuration)" : "");
    // Savage Wind Configuration's Companion apps switch: the read-only companion socket (runtime/control.h)
    if (g_settings.companion_apps) control_companion_start(CONTROL_COMPANION_PORT);
    {   // (before the renderer: it sizes its view of the heap by HEAP_MAX). SAVAGEWIND_GAME_MEMORY_MB=<MB> overrides
        // game_memory_mb for one run (a launcher starting the game with an HD texture pack)
        const char *e = getenv("SAVAGEWIND_GAME_MEMORY_MB");
        kernel_memory_setup(e && *e ? atoi(e) : g_settings.game_memory_mb, SDL_GetSystemRAM());
    }
    static const char *const sparse_heap_modes[SPARSE_HEAP_COUNT] = {"auto", "on", "off"};
    int sparse_heap = g_settings.sparse_heap;
    if (sparse_heap < 0 || sparse_heap >= SPARSE_HEAP_COUNT) sparse_heap = SPARSE_HEAP_AUTO;
    LOG("[settings] sparse_heap=%s\n", sparse_heap_modes[sparse_heap]);
    nup_convert_clean(root);  // (what a conversion that was cut off left: runtime/nup_convert.h)
    if (cmd) {
        if (cli_owns_args(cmd)) return cli_run(cmd, argc - 2, argv + 2);
        if (!strcmp(cmd, "setup")) return launcher_setup_cli(root, cmd_src[0] ? cmd_src : NULL, place[0] ? place : NULL, json);
        if (!strcmp(cmd, "convert-nup") || !strcmp(cmd, "unpack-nup"))
            return launcher_convert_cli(root, cmd_src[0] ? cmd_src : NULL, !strcmp(cmd, "unpack-nup"), delete_folder, yes, json);
        if (!strcmp(cmd, "status")) return launcher_status_cli(root, json);
        if (!strcmp(cmd, "verify")) return launcher_verify_cli(root, json);
        if (!strcmp(cmd, "delete")) {
            if (!yes) { fprintf(cli_out, "savagewind delete: add --yes to delete the game files\n"); return 2; }
            return launcher_delete_cli(root);
        }
        if (!strcmp(cmd, "run")) {
            if (!launcher_game_ready(root)) {
                launcher_status_cli(root, false);
                fprintf(cli_out, "savagewind run: the game files aren't ready (savagewind setup <folder>)\n");
                fflush(cli_out);
                return 1;
            }
            if (profile) {
                SpCode c = sp_set_active(NULL, profile);
                if (c != SP_OK) { fprintf(cli_out, "savagewind run: can't use the save profile %s (code %d)\n", profile, (int)c); return 1; }
            }
            skip_launcher = true;
        }
        if (!strcmp(cmd, "config")) config = true;
        if (!strcmp(cmd, "precompile-shaders")) precompile = true;
        if (!strcmp(cmd, "add-to-steam")) add_steam = true;
    }
    nup_mount(root);  // (game files played from the player's .nup; else nothing: runtime/nup_mount.h)
    if (dump) return dump_romfs(root, dump);
    if (scan) return scan_shaders(root);
    if (add_steam) {  // what Configuration's Add to Steam does, from a terminal (runtime/steam_shortcuts.h)
        char msg[800];
        bool ok = steam_add_savage_wind(msg, sizeof msg);
        fprintf(stderr, "[steam] %s\n", msg);
        printf("%s\n", msg);
        return ok ? 0 : 1;
    }
    if (build_code) {
        // (tests) the game code alone, from <root>/exefs into <root>/swgame.*, with this build's flags (Makefile
        // GENOPT): what Set up game files does after its copy, without the copy, the shaders or a window. For a data
        // root of its own (SAVAGEWIND_DATA_ROOT), so another build's library and pieces stay as they are.
        int cores = plat_cpu_count();
        GameBuildOpts o = {build_code_progress, cores > 1 ? cores : 1};
        char why[800] = "";
        uint64_t t0 = plat_now_ns();
        bool ok = gamebuild_run(root, &o, why, sizeof why);
        fprintf(stderr, "[gamebuild] %s in %.0f s%s%s\n", ok ? "built" : "failed", (plat_now_ns() - t0) / 1e9, ok ? "" : ": ", why);
        return ok ? 0 : 1;
    }
    if (prepare) {  // a launcher brings the player's own copy: the setup of the start screen, with no window
        if (!game_src) {
            fprintf(stderr, "[prepare] --prepare needs --game <folder with exefs and romfs>\n");
            return 1;
        }
        return launcher_prepare(root, game_src, place[0] ? place : NULL);
    }
#ifndef SW_METAL
    if (precompile) return precompile_shaders(root, precompile_if_needed);
    if (seed_out) return export_pipeline_seed(root, seed_out);
#else
    (void)precompile;
    (void)precompile_if_needed;
    (void)seed_out;
#endif
    // A plain start goes straight into the game once the game files are set up and the game code built from them
    // matches this build; the start screen only when there is something to set up, or when asked for.
    start_step("checking the game files");
    int mode = config ? LAUNCHER_CONFIG : skip_launcher || launcher_game_ready(root) ? LAUNCHER_NONE : LAUNCHER_SETUP;
    // A release (runtime/post_update.h): the first start of a new version finishes setting it up first (the shader caches
    // go now, before Vulkan opens them), and a plain start opens Savage Wind Configuration, where updates are offered.
    if (!skip_launcher && !getenv("SAVAGEWIND_HIDDEN")) {
        start_step("the update check of this version");
        bool new_version = post_update_pending(rt_version());
        if (new_version) post_update_reset_shaders(rt_version());
        else post_update_tidy(rt_version());
        if (new_version || (mode == LAUNCHER_NONE && g_settings.start_in_config && !game_first && post_update_shipped()))
            mode = LAUNCHER_CONFIG;
    }
#ifndef SW_METAL
    // A plain start whose shaders aren't precompiled for this GPU and driver - never done (game files set up without the
    // start screen, its option turned off then), or made by another driver or translator (a driver update, the data
    // folder from another PC): with Precompile all shaders on, the start screen precompiles them first, on its
    // overlay (Esc / B stops it: what is done stays), and goes on into the game. Otherwise the first play stutters
    // while they compile, and only Game Files says why.
    if (mode == LAUNCHER_NONE && !skip_launcher && !getenv("SAVAGEWIND_HIDDEN") && g_settings.precompile_shaders &&
        shader_precompile_available()) {
        extern void ui_window_init_hidden(void);
        start_step("the shader precompile check");
        ui_window_init_hidden();  // (the status needs the device: the GPU and driver the libraries were made for)
        int pst = shader_precompile_status(NULL, NULL, 0);
        if (pst != 1) {
            LOG("[launcher] shaders %s: precompiling them before the game\n", pst ? "out of date" : "not precompiled");
            mode = LAUNCHER_SHADERS;
        }
    }
#endif
    // (tests of the start screen - screenshots, setup and delete runs - show it: the configuration screen, or
    // SAVAGEWIND_LAUNCHER_MODE=setup / config)
    const char *test_mode = getenv("SAVAGEWIND_LAUNCHER_MODE");
    if (test_mode || getenv("SAVAGEWIND_LAUNCHER_SHOT") || getenv("SAVAGEWIND_LAUNCHER_EXTRACT") ||
        getenv("SAVAGEWIND_LAUNCHER_SETUP") || getenv("SAVAGEWIND_LAUNCHER_DELETE"))
        mode = test_mode && !strcmp(test_mode, "setup") ? LAUNCHER_SETUP : LAUNCHER_CONFIG;
    if (mode == LAUNCHER_NONE) launch_wrapper_boot(argc, argv);
    // (after the wrapper: this process waits while the wrapped one plays, and must not watch the same saves meanwhile)
    start_step("achievements");
    ach_start();  // achievements: watches the save folder (runtime/achievements.h)
#ifdef _WIN32
    if (mode == LAUNCHER_NONE) {
        // Select the GPU before the game's SetHeapSize chooses eager or lazy backing. (Hidden: shown with the boot
        // picture's first frame, boot_splash_start, not as an empty black window while the game code loads.)
        extern void ui_window_init_hidden(void);
        ui_window_init_hidden();
    }
#endif
    start_step(mode == LAUNCHER_NONE ? "the game" : "Savage Wind Configuration");
    for (;;) {
        if (mode != LAUNCHER_NONE) {
            launcher_run(root, mode);
            launch_flags_play(root);  // changed launch options: restart straight into the game with them
#ifndef SW_METAL
            // Ray tracing changed on the start screen: its window made the device, with the rows as they were then,
            // so the game would run without the change until the next start (#1363). Started again, it has them.
            extern bool rtr_restart_needed(void);
            if (rtr_restart_needed()) {
                settings_save();
                launch_play_restart(root, "ray tracing changed");
            }
            // The game's memory changed there (Mods > More memory for HD textures): its size was settled before that window
            // opened, so Play went on with the old one until the start after.
            if (!getenv("SAVAGEWIND_GAME_MEMORY_MB") && kernel_memory_changed(g_settings.game_memory_mb)) {
                settings_save();
                launch_play_restart(root, "the game's memory changed");
            }
#endif
        }
        // The game holds the lock on its save folder while it runs, so the Saves tab of another Savage Wind refuses to
        // swap or copy saves under it. Not getting it (somebody else has it, or no lock file can be made) never stops
        // the game; it is let go before the start screen of a reboot, which is this same process.
        ScLock *save_lock = NULL;
        sp_session_begin();  // the save profile chosen on the start screen (runtime/services/save_profiles.h)
        // (Saves > Back up at each start: the session's profile, so after sp_session_begin; before the lock)
        { extern void save_backup_at_start(void); save_backup_at_start(); }
        if (sc_lock_take(sp_session_save_dir(), &save_lock) == SC_LOCK_BUSY)
            fprintf(stderr, "[saves] another Savage Wind is running with this save folder; saving from both can overwrite saves\n");
        { extern void fs_manual_history_start(bool); fs_manual_history_start(save_lock != NULL); }
#ifndef SW_METAL
        // the start screen's picture, moving, until the game's title screen is up (vulkan/device.c; a window made
        // already: Windows, or back from the start screen)
        extern void boot_splash_start(void);
        start_watch_begin();  // (its title screen is seen by vulkan/device.c)
        boot_splash_start();
#endif
        { extern void launcher_swmm_mods_apply(void); launcher_swmm_mods_apply(); }  // (SWMM+'s mods: runtime/ui/launcher.mm)
        settings_game(true);
        pouch_room_init();
        boot(root);
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
        settings_game(false);
        sc_lock_drop(save_lock);
        mode = kind == RT_REBOOT_TITLE ? LAUNCHER_CONFIG : LAUNCHER_NONE;
    }
}
