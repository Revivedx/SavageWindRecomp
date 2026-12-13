// Code mods (runtime/codemods.h). A layer of the mod overlay may hold savagewind-code/<mod>/subsdk<N>: a module for the
// console. SWMM+ puts it there for the mods the player turned on. It is translated and compiled like the game's own
// modules, once (<data root>/cache/codemods/), and loaded in the room tools/layout.py leaves before the sdk.
//
// Hooks. On the console a mod hooks a function by writing a jump over its first instructions, through a second mapping
// of the game's code, after copying them to a trampoline that jumps back behind them. The game's code isn't run from
// memory here, but the mod does all that the same way: the second mapping is a copy, what changed in it is carried over
// to the game's image, and a jump at a function's start is read as "this function is now that one" (g_fnhook, cpu.h
// FN_ENTER). A call to a trampoline is found by the jump at its end, and runs the function as it was.
// Not supported: hooks in the middle of a function, and changed instructions. They are named in the log.
#include "codemods.h"

#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "gamebuild.h"
#include "hle.h"
#include "mods.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"

#define PAGE 0x1000ull

typedef struct {
    char name[128], nso[1200];
    const GameLibModule *m;
} CodeMod;
static CodeMod mods[MAX_CODE_MODS];
static int nmods;

bool codemods_get(int i, const char **name, const char **nso, const GameLibModule **module) {
    if (i < 0 || i >= nmods) return false;
    if (name) *name = mods[i].name;
    if (nso) *nso = mods[i].nso;
    if (module) *module = mods[i].m;
    return true;
}

// ------------------------------------------------------------------ finding and building them

static uint64_t file_hash(const char *path) {  // FNV-1a; 0: unreadable
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint64_t h = 1469598103934665603ull;
    uint8_t buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;)
        for (size_t i = 0; i < n; i++) h = (h ^ buf[i]) * 1099511628211ull;
    fclose(f);
    return h ? h : 1;
}

// The image size of an NSO, page-rounded (tools/layout.py image_size); 0: not an NSO
static uint64_t nso_size(const char *path) {
    uint8_t h[0x100];
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(h, 1, sizeof h, f) : 0;
    if (f) fclose(f);
    if (n < sizeof h || memcmp(h, "NSO0", 4)) return 0;
    uint64_t end = 0;
    for (int i = 0; i < 3; i++) {
        uint32_t seg[3], bss;
        memcpy(seg, h + 0x10 + i * 0x10, sizeof seg);
        memcpy(&bss, h + 0x3C, sizeof bss);
        uint64_t e = (uint64_t)seg[1] + seg[2] + (i == 2 ? bss : 0);
        if (e > end) end = e;
    }
    return (end + PAGE - 1) & ~(PAGE - 1);
}

static int name_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void cache_clean(const char *dir) {  // libraries of other builds of Savage Wind can't be loaded any more
    char keep[160];
    snprintf(keep, sizeof keep, "-%s.", gamelib_id());
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.' || strstr(e->d_name, keep)) continue;
        char p[1500];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        remove(p);
    }
    closedir(d);
}

static void add_module(const char *mod, const char *nso, uint64_t *base, uint64_t end, void (*idle)(void)) {
    uint64_t size = nso_size(nso), hash = file_hash(nso);
    if (!size || !hash) { LOG("[codemods] %s: %s isn't a module, left out\n", mod, nso); return; }
    if (nmods == MAX_CODE_MODS || *base + size > end) { LOG("[codemods] %s: no room left, left out\n", mod); return; }
    char dir[1100], lib[1300], why[300] = "";
    snprintf(dir, sizeof dir, "%s/cache", rt_data_root());
    mkdir(dir, 0755);
    snprintf(dir, sizeof dir, "%s/cache/codemods", rt_data_root());
    mkdir(dir, 0755);
    static bool cleaned;
    if (!cleaned) cleaned = true, cache_clean(dir);
    const char *ext = strrchr(GAMELIB_NAME, '.');
    snprintf(lib, sizeof lib, "%s/%016llx-%llx-%s%s", dir, (unsigned long long)hash,
             (unsigned long long)(*base - MAIN_BASE), gamelib_id(), ext);
    struct stat st;
    if (stat(lib, &st) != 0) {
        uint64_t t0 = plat_now_ns();
        LOG("[codemods] %s: building its code\n", mod);
        if (!gamebuild_mod(nso, *base, dir, lib, idle, why, sizeof why)) {
            LOG("[codemods] %s: left out, %s\n", mod, why);
            return;
        }
        LOG("[codemods] %s: built in %.1f s\n", mod, (double)(plat_now_ns() - t0) / 1e9);
    }
    const GameLibTables *t = gamelib_open_mod(lib, why, sizeof why);
    if (!t || *t->nmodules != 1 || t->modules[0].base != *base || t->modules[0].size != size) {
        LOG("[codemods] %s: left out, %s\n", mod, why[0] ? why : "its library isn't the one expected");
        remove(lib);  // (built again next time)
        return;
    }
    CodeMod *m = &mods[nmods++];
    snprintf(m->name, sizeof m->name, "%s", mod);
    snprintf(m->nso, sizeof m->nso, "%s", nso);
    m->m = &t->modules[0];
    LOG("[codemods] %s: %s at %llx-%llx, %llu functions\n", mod, strrchr(nso, '/') + 1, (unsigned long long)*base,
        (unsigned long long)(*base + size), (unsigned long long)*m->m->count);
    *base += size;
}

static void fn_hooks_reset(void);

void codemods_load(void (*idle)(void)) {
    nmods = 0;
    fn_hooks_reset();
    const char *off = getenv("SAVAGEWIND_NO_CODE_MODS");  // debugging: the mods' files without their code
    if (off && *off && strcmp(off, "0")) return;
    const GameLibTables *g = gamelib_tables();
    uint64_t end = 0;
    for (uint32_t i = 0; i < *g->nmodules; i++)
        if (!strcmp(g->modules[i].name, "sdk")) end = g->modules[i].base;
    uint64_t base = end - CODE_MODS_SIZE;
    for (int l = 0; l < mods_active_count(); l++) {
        char root[1100];
        snprintf(root, sizeof root, "%s/" CODE_MODS_DIR, mods_active_dir(l));
        static char names[64][128];
        int n = 0;
        DIR *d = opendir(root);
        if (!d) continue;
        for (struct dirent *e; n < 64 && (e = readdir(d));)
            if (e->d_name[0] != '.' && strlen(e->d_name) < sizeof names[0]) strcpy(names[n++], e->d_name);
        closedir(d);
        qsort(names, (size_t)n, sizeof names[0], name_cmp);  // (SWMM+ numbers them in load order)
        for (int i = 0; i < n; i++)
            for (int k = 1; k < 10; k++) {  // (subsdk0 is the game's)
                char nso[1300];
                struct stat st;
                snprintf(nso, sizeof nso, "%s/%s/subsdk%d", root, names[i], k);
                if (strlen(nso) < sizeof mods[0].nso && stat(nso, &st) == 0) add_module(names[i], nso, &base, end, idle);
            }
    }
}

static uint64_t alloc_below(uint64_t top, uint64_t size) {  // zeroed pages anywhere below top (0: none)
    for (uint64_t a = top - 0x1000000; a > 0x100000000ull; a -= a > 0x1000000000ull ? 0x400000000ull : 0x10000000ull) {
#ifdef _WIN32
        if (VirtualAlloc((void *)(uintptr_t)a, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return a;
#else
        void *p = mmap((void *)(uintptr_t)a, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED && (uint64_t)(uintptr_t)p + size <= top) return (uint64_t)(uintptr_t)p;
        if (p != MAP_FAILED) munmap(p, size);
#endif
    }
    return 0;
}

uint64_t codemods_rtld(void) {
    static uint64_t at;
    if (!nmods) return 0;
    if (!at) at = alloc_below(MAIN_BASE, 3 * PAGE);
    if (!at) LOG("[codemods] no memory below the game's modules: mods may not find them\n");
    return at;
}

// ------------------------------------------------------------------ hooks

typedef struct { uint64_t addr, target, back; } Hook;  // back: where its trampoline jumps to, behind the jump
typedef struct { uint64_t pc, addr; } Tramp;
#define MAX_HOOKS 4096
static Hook hooks[MAX_HOOKS];
static _Atomic int nhooks;
static Tramp tramps[MAX_HOOKS];
static _Atomic int ntramps;
typedef struct { uint64_t dst, src, size; uint32_t *seen; } Map;  // seen: the copy as it was last carried over
static Map maps[64];
static int nmaps;
static int nunsupported;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void fn_hooks_reset(void) {
    for (int i = 0; i < nmaps; i++) free(maps[i].seen);
    nmaps = nunsupported = 0;
    nhooks = ntramps = 0;
    g_fnprof &= ~FNPROF_HOOKS;
    if (!(g_fnprof & FNPROF_PROFILE)) memset(g_fnhook, 0, sizeof g_fnhook);
}
RT_ON_RESET(codemods_reset) { fn_hooks_reset(); }  // (the maps' guest memory is gone)

static const CodeMod *mod_at(uint64_t a) {
    for (int i = 0; i < nmods; i++)
        if (a >= mods[i].m->base && a < mods[i].m->base + mods[i].m->size) return &mods[i];
    return NULL;
}

static bool game_text(uint64_t a) {
    for (int i = 0; i < g_nmodules; i++) {
        const Module *m = &g_modules[i];
        if (a >= m->base + m->text_off && a < m->base + m->text_off + m->text_size) return !mod_at(a);
    }
    return false;
}

#define NOP 0xD503201Fu
static uint32_t word(uint64_t a) { return *(const u32u *)(uintptr_t)a; }

// The jump at a: `b`, or `ldr x16/x17, #8; br x16/x17; <address>`. Returns its size, 0 if there is none.
static int jump_at(uint64_t a, uint64_t *target) {
    uint32_t w = word(a);
    if (w >> 26 == 5) {
        *target = a + (uint64_t)((int64_t)(int32_t)(w << 6) >> 4);
        return 4;
    }
    if ((w == 0x58000051u && word(a + 4) == 0xD61F0220u) || (w == 0x58000050u && word(a + 4) == 0xD61F0200u)) {
        *target = *(const u64u *)(uintptr_t)(a + 8);
        return 16;
    }
    return 0;
}

static void unsupported(uint64_t a, const char *what) {
    if (nunsupported++ < 20) LOG("[codemods] change to the game's code at %llx not applied: %s\n", (unsigned long long)a, what);
}

// The game's code changed at a. Returns the end of what was read there.
static uint64_t code_changed(uint64_t a) {
    uint64_t fn = a, target = 0;
    if (!dispatch_lookup(fn) && word(a - 4) == NOP) fn = a - 4;  // (a jump aligned with a nop the function had already)
    uint64_t at = word(fn) == NOP ? fn + 4 : fn;
    int size = jump_at(at, &target);
    if (!size) { unsupported(a, "changed instructions"); return a + 4; }
    if (!dispatch_lookup(fn)) { unsupported(a, "a hook in the middle of a function"); return at + size; }
    if (!dispatch_lookup(target)) { unsupported(a, "a hook to code made while running"); return at + size; }
    int i = 0, n = nhooks;
    while (i < n && hooks[i].addr != fn) i++;
    if (i == MAX_HOOKS) { unsupported(a, "too many hooks"); return at + size; }
    hooks[i].target = target, hooks[i].back = at + size;
    hooks[i].addr = fn;
    if (i == n) nhooks = n + 1;
    g_fnhook[(fn >> 2) & (FNHOOK_SIZE - 1)] = 1;
    g_fnprof |= FNPROF_HOOKS;
    const CodeMod *m = mod_at(target);
    LOG("[codemods] %s hooks %llx with %llx\n", m ? m->name : "?", (unsigned long long)fn, (unsigned long long)target);
    return at + size;
}

static void carry_over(Map *m) {
    const uint32_t *now = (const uint32_t *)(uintptr_t)m->dst;
    uint64_t n = m->size / 4, read_to = 0;
    for (int pass = 0; pass < 2; pass++)  // the words first, then what they say
        for (uint64_t i = 0; i < n; i++) {
            if (now[i] == m->seen[i]) continue;
            uint64_t a = m->src + i * 4;
            if (!pass) { *(u32u *)(uintptr_t)a = now[i]; continue; }
            m->seen[i] = now[i];
            if (a >= read_to && game_text(a)) read_to = code_changed(a);
        }
}

void codemods_map(uint64_t dst, uint64_t src, uint64_t size) {
    pthread_mutex_lock(&lock);
    uint32_t *seen = nmaps < (int)(sizeof maps / sizeof maps[0]) ? malloc(size) : NULL;
    if (seen) {
        memcpy(seen, (void *)(uintptr_t)dst, size);
        maps[nmaps++] = (Map){dst, src, size, seen};
    } else {
        LOG("[codemods] mapping %llx+%llx not followed\n", (unsigned long long)src, (unsigned long long)size);
    }
    pthread_mutex_unlock(&lock);
}

void codemods_unmap(uint64_t dst) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nmaps; i++)
        if (maps[i].dst == dst) {
            carry_over(&maps[i]);
            free(maps[i].seen);
            maps[i] = maps[--nmaps];
            break;
        }
    pthread_mutex_unlock(&lock);
}

void codemods_sync(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nmaps; i++) carry_over(&maps[i]);
    pthread_mutex_unlock(&lock);
}

static __thread uint64_t unhooked;  // the function this thread is about to enter as it was

int codemods_enter(Cpu *c, uint64_t addr) {
    if (unhooked == addr) { unhooked = 0; return 0; }
    for (int i = 0, n = nhooks; i < n; i++)
        if (hooks[i].addr == addr) {
            c->pc = hooks[i].target;
            rt_dispatch(c);
            return 1;
        }
    return 0;
}

static void run_trampoline(Cpu *c) {
    uint64_t pc = c->pc;
    for (int i = 0, n = ntramps; i < n; i++)
        if (tramps[i].pc == pc) {
            unhooked = tramps[i].addr;
            GuestFn f = dispatch_lookup(unhooked);
            __attribute__((musttail)) return f(c);
        }
    FATAL("no trampoline at %llx\n", (unsigned long long)pc);
}

GuestFn codemods_resolve(uint64_t pc) {
    if (!nmods || !mod_at(pc)) return NULL;
    GuestFn r = NULL;
    pthread_mutex_lock(&lock);
    int n = ntramps;
    for (int i = 0; i < n && !r; i++)
        if (tramps[i].pc == pc) r = run_trampoline;
    for (int k = 0; k < nmaps && !r; k++) {
        if (pc < maps[k].src || pc >= maps[k].src + maps[k].size) continue;
        carry_over(&maps[k]);  // (a trampoline pool stays mapped for good)
        // the moved instructions, at most 5 of up to 10 words each, then the jump back behind the hook
        uint64_t end = maps[k].src + maps[k].size;
        for (uint64_t a = pc, t; a < pc + 0xD0 && a + 16 <= end && !r; a += 4) {
            if (!jump_at(a, &t)) continue;
            for (int i = 0; i < nhooks && !r; i++)
                if (hooks[i].back == t && n < MAX_HOOKS) {
                    tramps[n] = (Tramp){pc, hooks[i].addr};
                    ntramps = n + 1;
                    r = run_trampoline;
                }
        }
    }
    pthread_mutex_unlock(&lock);
    return r;
}
