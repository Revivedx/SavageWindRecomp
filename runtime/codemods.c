// Code mods (runtime/codemods.h). A layer of the mod overlay may hold savagewind-code/<mod>/subsdk<N>: a module for the
// console. SWMM+ puts it there for the mods the player turned on. It is translated and compiled like the game's own
// modules, once (<data root>/cache/codemods/), and loaded in the room tools/layout.py leaves before the sdk.
//
// Hooks. On the console a mod hooks a function by writing a jump over its first instructions, through a second mapping
// of the game's code, after copying them to a trampoline that jumps back behind them. The game's code isn't run from
// memory here, but the mod does all that the same way: the second mapping is a copy, what changed in it is carried over
// to the game's image, and a jump at a function's start is read as "this function is now that one" (g_fnhook, cpu.h
// FN_ENTER). A call to a trampoline is found by the jump at its end, and runs the function as it was.
// A hook in the middle of a function, or instructions a mod changes as it starts: those functions are translated again
// before the game runs (codemods_started), with the place of the hook as a function of its own. So is the code a mod
// writes into its own module for a hook to jump to (exlaunch's inline hooks: save the link register, call what saves
// the others and runs the mod's function, go on at the trampoline). Not supported: any of these once the game runs.
// They are named in the log.
//
// Patches. A mod's .pchtxt or .ips changes instructions and data in the game's files. SWMM+ leaves them in
// savagewind-code/<mod>/patches.txt, a line for each: `<build id of the module> <offset in its image> <bytes>`, in hex.
// They go into the game's image as it is loaded, and the functions whose instructions they change are translated again
// with them, once, into a library of their own (tools/gen.py patch). Those run in the place of the game's, found at
// their entry the way a hook is; a hook on the same function comes first, and its trampoline runs the patched one.
//
// Mods for an earlier version of the game (runtime/codemods_old.h). The addresses in such a module are places of that
// version's main module. The module is shown an empty one in main's place (old_main), at addresses of its own: what it
// works out from there can't be taken for a place of this game, and the hooks it writes there are looked up in the list
// and taken where that code is here. A place the list doesn't have leaves the whole module out, before the game runs.
#include "codemods.h"
#include "codemods_old.h"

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

#include "game_sites.h"
#include "gamebuild.h"
#include "hle.h"
#include "mods.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "update_crypto.h"

#define PAGE 0x1000ull

typedef struct {
    char name[128], nso[1200];
    const GameLibModule *m;
    const OldModule *old;  // made for an earlier version of the game (NULL: for this one)
    bool refused;          // ... and it can't be brought to this one: none of its hooks run
} CodeMod;
static CodeMod mods[MAX_CODE_MODS];
static int nmods;
static uint64_t old_main, old_main_size;  // what those modules see in main's place (0: there are none)
static char left_out[256];  // the mods to tell the player about (codemods_left_out)
static atomic_bool any_left_out;
static pthread_mutex_t left_out_lock = PTHREAD_MUTEX_INITIALIZER;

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

static const char *cache_dir(void) {
    static char dir[1100];
    snprintf(dir, sizeof dir, "%s/cache", rt_data_root());
    mkdir(dir, 0755);
    snprintf(dir, sizeof dir, "%s/cache/codemods", rt_data_root());
    mkdir(dir, 0755);
    static bool cleaned;
    if (!cleaned) cleaned = true, cache_clean(dir);
    return dir;
}

static void tell_left_out(const char *mod) {
    const char *name = mod;
    while (*name >= '0' && *name <= '9') name++;  // (SWMM+ puts the mod's number before its name)
    name = *name == ' ' ? name + 1 : mod;
    pthread_mutex_lock(&left_out_lock);
    size_t n = strlen(left_out);
    snprintf(left_out + n, sizeof left_out - n, "%s%s", n ? ", " : "", name);
    any_left_out = true;
    pthread_mutex_unlock(&left_out_lock);
}

bool codemods_left_out(char *names, size_t size) {
    if (!any_left_out || !names) return any_left_out;
    pthread_mutex_lock(&left_out_lock);
    snprintf(names, size, "%s", left_out);
    left_out[0] = 0;
    any_left_out = false;
    pthread_mutex_unlock(&left_out_lock);
    return true;
}

static const OldModule *old_module(const char *nso) {
    uint8_t h[32];
    char hex[65];
    if (!uc_sha256_file(nso, h)) return NULL;
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    for (size_t i = 0; i < sizeof OLD_MODULES / sizeof OLD_MODULES[0]; i++)
        if (!strcmp(OLD_MODULES[i].sha256, hex)) return &OLD_MODULES[i];
    return NULL;
}

// version: the one of the game the module is said to be for (NULL: nothing says so)
static void add_module(const char *mod, const char *nso, const char *version, uint64_t *base, uint64_t end, void (*idle)(void)) {
    uint64_t size = nso_size(nso), hash = file_hash(nso);
    if (!size || !hash) { LOG("[codemods] %s: %s isn't a module, left out\n", mod, nso); return; }
    const OldModule *old = old_module(nso);
    if (old ? strcmp(old->now, g_game_version) != 0 : version != NULL) {
        LOG("[codemods] %s: left out, its code is made for version %s of the game and Savage Wind can't bring it to %s\n",
            mod, old ? old->then : version, g_game_version);
        tell_left_out(mod);
        return;
    }
    if (nmods == MAX_CODE_MODS || *base + size > end) { LOG("[codemods] %s: no room left, left out\n", mod); return; }
    char lib[1300], why[300] = "";
    const char *dir = cache_dir();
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
    m->old = old;
    m->refused = false;
    if (old) LOG("[codemods] %s: %s, made for version %s of the game\n", mod, old->name, old->then);
    LOG("[codemods] %s: %s at %llx-%llx, %llu functions\n", mod, strrchr(nso, '/') + 1, (unsigned long long)*base,
        (unsigned long long)(*base + size), (unsigned long long)*m->m->count);
    *base += size;
}

// ------------------------------------------------------------------ patches

typedef struct { uint32_t off; uint8_t byte; } Change;
typedef struct {  // a module with patches: one of the game's, or a mod's own (codemods_started)
    const char *module;
    const GameLibModule *lib;
    char nso[1200];
    uint64_t base, size;
    Change *changes;  // sorted by offset, one for each
    size_t n, cap;
    const uint64_t *addrs;  // the patched functions
    const GuestFn *fns;
    uint64_t count;
    uint64_t *extra_addrs;  // of those, the ones that are no function of the game's
    GuestFn *extra_fns;
    uint64_t nextra;
    uint64_t *splits;  // addresses in the middle of functions that are to be functions too
    size_t nsplits;
} Patched;
static Patched patched[2 * MAX_MODULES + MAX_CODE_MODS];  // (from the mods' files, then what the mods did as they started)
static int npatched;

static bool is_entry(const GameLibModule *g, uint64_t a) {
    uint64_t lo = 0, hi = *g->count;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (g->addrs[mid] < a) lo = mid + 1;
        else hi = mid;
    }
    return lo < *g->count && g->addrs[lo] == a;
}

static int hex_digit(char ch) {
    return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

static char exefs_dir[1024];
static Patched patched_new(const GameLibModule *m) {
    Patched p = {.module = m->name, .lib = m, .base = m->base, .size = m->size};
    snprintf(p.nso, sizeof p.nso, "%s/%s", exefs_dir, m->name);
    return p;
}

static void change_byte(Patched *p, uint32_t off, uint8_t byte, const char *mod) {
    size_t lo = 0, hi = p->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->changes[mid].off < off) lo = mid + 1;
        else hi = mid;
    }
    if (lo < p->n && p->changes[lo].off == off) {
        if (p->changes[lo].byte != byte && !(off & 3))
            LOG("[codemods] %s: changes %s+%x as another mod does: this one's stays\n", mod, p->module, off);
        p->changes[lo].byte = byte;
        return;
    }
    if (p->n == p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 256;
        Change *c = realloc(p->changes, cap * sizeof *c);
        if (!c) return;
        p->changes = c, p->cap = cap;
    }
    memmove(p->changes + lo + 1, p->changes + lo, (p->n - lo) * sizeof *p->changes);
    p->changes[lo] = (Change){off, byte};
    p->n++;
}

static void read_patches(const char *mod, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    const GameLibTables *g = gamelib_tables();
    static char line[0x20000];
    int used = 0, other = 0;
    while (fgets(line, sizeof line, f)) {
        char id[65], *s;
        int at = 0;
        unsigned long long off;
        if (sscanf(line, "%64s %llx %n", id, &off, &at) != 2 || !at || strlen(id) < 16) continue;
        const GameLibModule *m = NULL;  // (a build id shorter than the file's own is its start)
        for (uint32_t i = 0; i < *g->nmodules && !m; i++) {
            size_t k = 0;
            while (id[k] && hex_digit(id[k]) == hex_digit(g->modules[i].build_id[k])) k++;
            if (!id[k]) m = &g->modules[i];
        }
        if (!m) { other++; continue; }
        Patched *p = NULL;
        for (int i = 0; i < npatched && !p; i++)
            if (!strcmp(patched[i].module, m->name)) p = &patched[i];
        if (!p) p = &patched[npatched++], *p = patched_new(m);
        for (s = line + at; off < m->size && hex_digit(s[0]) >= 0 && hex_digit(s[1]) >= 0; s += 2, off++)
            change_byte(p, (uint32_t)off, (uint8_t)(hex_digit(s[0]) << 4 | hex_digit(s[1])), mod);
        used++;
    }
    fclose(f);
    LOG("[codemods] %s: %d changes to the game's code%s\n", mod, used, other ? " (and others for another game version)" : "");
}

static bool write_lists(const Patched *p, const GameLibModule *g, const char *changes, const char *entries, const char *splits) {
    FILE *f = fopen(changes, "w");
    if (!f) return false;
    for (size_t i = 0; i < p->n; i++) fprintf(f, "%x %02x\n", p->changes[i].off, p->changes[i].byte);
    bool ok = !fclose(f);
    if (!(f = fopen(entries, "w"))) return false;
    for (uint64_t i = 0; i < *g->count; i++) fprintf(f, "%llx\n", (unsigned long long)g->addrs[i]);
    ok = !fclose(f) && ok;
    if (!(f = fopen(splits, "w"))) return false;
    for (size_t i = 0; i < p->nsplits; i++) fprintf(f, "%llx\n", (unsigned long long)p->splits[i]);
    return !fclose(f) && ok;
}

static uint64_t hash_bytes(uint64_t h, uint64_t v, int n) {
    for (int i = 0; i < n; i++) h = (h ^ (v >> (8 * i) & 0xFF)) * 1099511628211ull;
    return h;
}

// Gets the library with the module's patched functions. false: the module stays as the game has it, data included
static bool build_patched(Patched *p, void (*idle)(void)) {
    const GameLibModule *g = p->lib;
    uint64_t h = hash_bytes(1469598103934665603ull, p->base, 8);
    for (int i = 0; i < 16; i++) h = hash_bytes(h, (uint8_t)g->build_id[i], 1);
    for (size_t i = 0; i < p->n; i++) h = hash_bytes(hash_bytes(h, p->changes[i].off, 4), p->changes[i].byte, 1);
    for (size_t i = 0; i < p->nsplits; i++) h = hash_bytes(h, p->splits[i], 8);
    const char *dir = cache_dir();
    char lib[1300], changes[1200], entries[1200], splits[1200], why[300] = "";
    snprintf(lib, sizeof lib, "%s/patch-%s-%016llx-%s%s", dir, p->module, (unsigned long long)h, gamelib_id(), strrchr(GAMELIB_NAME, '.'));
    struct stat st;
    if (stat(lib, &st) != 0) {
        uint64_t t0 = plat_now_ns();
        snprintf(changes, sizeof changes, "%s/changes.txt", dir);
        snprintf(entries, sizeof entries, "%s/entries.txt", dir);
        snprintf(splits, sizeof splits, "%s/splits.txt", dir);
        LOG("[codemods] building the changed functions of %s\n", p->module);
        bool ok = write_lists(p, g, changes, entries, splits);
        if (!ok) snprintf(why, sizeof why, "%s can't be written", dir);
        ok = ok && gamebuild_patch(p->nso, p->base, &(GamePatch){p->module, changes, entries, p->nsplits ? splits : NULL}, dir, lib, idle, why, sizeof why);
        remove(changes);
        remove(entries);
        remove(splits);
        if (!ok) {
            LOG("[codemods] the mods' changes to %s are left out, %s\n", p->module, why);
            return false;
        }
        LOG("[codemods] %s: built in %.1f s\n", p->module, (double)(plat_now_ns() - t0) / 1e9);
    }
    const GameLibTables *t = gamelib_open_mod(lib, why, sizeof why);
    if (!t || *t->nmodules != 1 || t->modules[0].base != p->base) {
        LOG("[codemods] the mods' changes to %s are left out, %s\n", p->module, why[0] ? why : "its library isn't the one expected");
        remove(lib);  // (built again next time)
        return false;
    }
    p->addrs = t->modules[0].addrs, p->fns = t->modules[0].fns, p->count = *t->modules[0].count;
    p->extra_addrs = malloc((p->count + 1) * sizeof *p->extra_addrs);
    p->extra_fns = malloc((p->count + 1) * sizeof *p->extra_fns);
    if (!p->extra_addrs || !p->extra_fns) return false;
    for (uint64_t i = 0; i < p->count; i++) {
        if (is_entry(g, p->addrs[i])) {
            g_fnhook[(p->addrs[i] >> 2) & (FNHOOK_SIZE - 1)] = 1;
            g_fnprof |= FNPROF_HOOKS;
        } else {
            p->extra_addrs[p->nextra] = p->addrs[i];
            p->extra_fns[p->nextra++] = p->fns[i];
        }
    }
    LOG("[codemods] %s: %llu functions run with the mods' changes\n", p->module, (unsigned long long)p->count);
    return true;
}

static void build_patches(void (*idle)(void)) {
    for (int i = 0; i < npatched; i++)
        if (!build_patched(&patched[i], idle)) patched[i].n = patched[i].count = patched[i].nextra = 0;
}

static void patches_reset(void) {
    for (int i = 0; i < npatched; i++) free(patched[i].changes), free(patched[i].extra_addrs), free(patched[i].extra_fns), free(patched[i].splits);
    memset(patched, 0, sizeof patched);
    npatched = 0;
}

static GuestFn patched_fn(uint64_t addr) {
    for (int i = npatched - 1; i >= 0; i--) {
        for (uint64_t k = 0; k < patched[i].nextra; k++)
            if (patched[i].extra_addrs[k] == addr) return NULL;  // (it is already what runs)
        for (uint64_t k = 0; k < patched[i].count; k++)
            if (patched[i].addrs[k] == addr) return patched[i].fns[k];
    }
    return NULL;
}

void codemods_patch_image(const char *module, uint64_t base) {
    for (int i = 0; i < npatched; i++)
        if (!strcmp(patched[i].module, module))
            for (size_t k = 0; k < patched[i].n; k++) *(uint8_t *)(uintptr_t)(base + patched[i].changes[k].off) = patched[i].changes[k].byte;
}

bool codemods_extra(int i, const uint64_t **addrs, const GuestFn **fns, uint64_t *count) {
    if (i < 0 || i >= npatched) return false;
    const Patched *p = &patched[npatched - 1 - i];  // (the last one first: it has the others' changes too)
    *addrs = p->extra_addrs, *fns = p->extra_fns, *count = p->nextra;
    return true;
}

static void fn_hooks_reset(void);

void codemods_load(const char *exefs, void (*idle)(void)) {
    nmods = 0;
    left_out[0] = 0, any_left_out = false;
    patches_reset();
    snprintf(exefs_dir, sizeof exefs_dir, "%s", exefs);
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
        for (int i = 0; i < n; i++) {
            char list[1300];
            snprintf(list, sizeof list, "%s/%s/" CODE_PATCHES, root, names[i]);
            read_patches(names[i], list);
            for (int k = 1; k < 20; k++) {  // (subsdk0 is the game's; the second time, the modules marked as 1.6.0's)
                if (k == 10) continue;
                const char *version = k > 10 ? "1.6.0" : NULL;
                char nso[1300];
                struct stat st;
                snprintf(nso, sizeof nso, "%s/%s/%s%ssubsdk%d", root, names[i], version ? version : "", version ? "/" : "", k % 10);
                if (strlen(nso) < sizeof mods[0].nso && stat(nso, &st) == 0) add_module(names[i], nso, version, &base, end, idle);
            }
        }
    }
    build_patches(idle);
}

static uint64_t alloc_below(uint64_t top, uint64_t size) {  // zeroed pages anywhere below top (0: none)
    for (uint64_t a = top - ((size + 0xFFFFFF) & ~0xFFFFFFull); a > 0x100000000ull; a -= a > 0x1000000000ull ? 0x400000000ull : 0x10000000ull) {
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
    static uint64_t at, at_size;
    if (!nmods) return 0;
    uint64_t size = 3 * PAGE;
    old_main = 0;
    for (int i = 0; i < nmods; i++)
        if (mods[i].old) old_main_size = g_modules[0].size, size = 3 * PAGE + old_main_size;
    if (at && (size > 3 * PAGE || at_size < size)) {  // (what the last start's mods wrote in the empty main goes)
#ifdef _WIN32
        VirtualFree((void *)(uintptr_t)at, 0, MEM_RELEASE);
#else
        munmap((void *)(uintptr_t)at, at_size);
#endif
        at = 0;
    }
    if (!at) at = alloc_below(MAIN_BASE, size), at_size = size;
    if (!at) LOG("[codemods] no memory below the game's modules: mods may not find them\n");
    if (at && size > 3 * PAGE) old_main = at + 3 * PAGE;
    return at;
}

// ------------------------------------------------------------------ hooks

typedef struct {
    uint64_t addr, target, back;  // back: where its trampoline jumps to, behind the jump
    uint32_t fix;                 // OLD_*
} Hook;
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
// What the mods changed as they started that needs its function translated again (codemods_started): a hook in the middle
// of one (size: the jump's, with what is before it), or an instruction (size 0). at: where the mod wrote it, which isn't
// a for a mod that has old_main
typedef struct { uint64_t a, at; uint32_t size, word; } Pending;
static Pending pending[1024];
static int npending;
static uint64_t written[8192];  // the mods' own code that they wrote as they started (addresses)
static int nwritten;
static bool started;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void fn_hooks_reset(void) {
    for (int i = 0; i < nmaps; i++) free(maps[i].seen);
    nmaps = nunsupported = 0;
    nhooks = ntramps = 0;
    npending = nwritten = 0, started = false;
    g_fnprof &= ~FNPROF_HOOKS;
    if (!(g_fnprof & FNPROF_PROFILE)) memset(g_fnhook, 0, sizeof g_fnhook);
}
RT_ON_RESET(codemods_reset) { fn_hooks_reset(); }  // (the maps' guest memory is gone)

static CodeMod *mod_at(uint64_t a) {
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

static bool in_old_main(uint64_t a) { return old_main && a >= old_main && a < old_main + old_main_size; }

bool codemods_old_main(uint64_t pc, uint64_t *base, uint64_t *size) {
    const CodeMod *m = old_main ? mod_at(pc) : NULL;
    if (!m || !m->old) return false;
    *base = old_main, *size = old_main_size;
    return true;
}

static bool in_stubs(uint64_t a) { return a >= HLE_BASE && a < HLE_BASE + HLE_SIZE; }

// A mod for an earlier version runs whole or not at all
static void refuse(CodeMod *m, uint64_t a, const char *what) {
    if (m->refused) return;
    m->refused = true;
    for (int i = 0; i < nhooks; i++)
        if (in_stubs(hooks[i].addr) && mod_at(hooks[i].target) == m) loader_rebind_plt(hooks[i].target, hooks[i].addr);
    LOG("[codemods] %s: left out, its change at %llx of version %s's main can't be brought to this one: %s\n", m->name,
        (unsigned long long)(a - old_main), m->old->then, what);
    uint64_t target;
    for (int i = 0; i < npending; i++)  // (nothing of the game's is translated again for it)
        if (pending[i].size && jump_at(pending[i].at + (word(pending[i].at) == NOP ? 4 : 0), &target) && mod_at(target) == m)
            pending[i] = (Pending){0};
    tell_left_out(m->name);
}

static bool later(uint64_t a, uint64_t at, uint32_t size) {
    if (started || npending == (int)(sizeof pending / sizeof pending[0])) return false;
    pending[npending++] = (Pending){a, at, size, word(at)};
    return true;
}

static void unsupported(uint64_t a, const char *what) {
    if (in_old_main(a)) {
        for (int i = 0; i < nmods; i++)  // (which of them wrote it isn't known for a change that isn't a jump)
            if (mods[i].old) refuse(&mods[i], a, what);
        return;
    }
    if (nunsupported++ < 20) LOG("[codemods] change to the game's code at %llx not applied: %s\n", (unsigned long long)a, what);
}

// The place of this game that a mod for an earlier version hooks at a (NULL: the list doesn't have it)
static const OldPlace *old_place(uint64_t a, uint64_t target) {
    const CodeMod *m = mod_at(target);
    for (int i = 0; m && m->old && i < (int)(sizeof m->old->places / sizeof m->old->places[0]) && m->old->places[i].now; i++)
        if (old_main + m->old->places[i].then == a) return &m->old->places[i];
    return NULL;
}

static bool add_hook(uint64_t fn, uint64_t target, uint64_t back, uint32_t fix) {
    int i = 0, n = nhooks;
    while (i < n && hooks[i].addr != fn) i++;
    if (i == MAX_HOOKS) return false;
    hooks[i].target = target, hooks[i].back = back, hooks[i].fix = fix;
    hooks[i].addr = fn;
    if (i == n) nhooks = n + 1;
    const CodeMod *m = mod_at(target);
    LOG("[codemods] %s hooks %llx with %llx\n", m ? m->name : "?", (unsigned long long)fn, (unsigned long long)target);
    return true;
}

// A mod for an earlier version hooked one of the sdk's functions that the runtime does itself (the controllers'
// state): no game code runs at its address, so the game's calls to it go to the mod
static uint64_t stub_changed(uint64_t a) {
    uint64_t target, from = a;
    int size = jump_at(a, &target);
    const CodeMod *m = size ? mod_at(target) : NULL;
    if (!m || !m->old || m->refused || !hle_function(a)) return a + 4;
    for (int i = 0, n = nhooks; i < n; i++)
        if (hooks[i].addr == a) from = hooks[i].target;  // (hooked before)
    if (!add_hook(a, target, a + size, 0)) unsupported(a, "too many hooks");
    else loader_rebind_plt(from, target);
    return a + size;
}

// The game's code changed at a. Returns the end of what was read there.
static uint64_t code_changed(uint64_t a) {
    bool old = in_old_main(a);
    uint64_t wrote = a, target = 0;
    if (!old && !dispatch_lookup(a) && word(a - 4) == NOP) wrote = a - 4;  // (a jump aligned with a nop the function had already)
    uint64_t at = word(wrote) == NOP ? wrote + 4 : wrote;
    int size = jump_at(at, &target);
    if (!size) {
        if (old || !later(a, a, 0)) unsupported(a, "changed instructions");
        return a + 4;
    }
    uint64_t fn = wrote;
    const OldPlace *place = NULL;
    if (old) {
        const CodeMod *m = mod_at(target);
        if (m && m->refused) return at + size;
        place = old_place(wrote, target);
        if (!place) { unsupported(a, "it isn't in the list"); return at + size; }
        fn = MAIN_BASE + place->now;
    }
    if (!dispatch_lookup(fn)) {
        if (!later(fn, wrote, (uint32_t)(at + size - wrote))) unsupported(a, "a hook in the middle of a function");
        return at + size;
    }
    if (!dispatch_lookup(target)) {
        if (!later(fn, wrote, (uint32_t)(at + size - wrote))) unsupported(a, "a hook to code made while running");
        return at + size;
    }
    if (!add_hook(fn, target, at + size, place ? place->fix : 0)) { unsupported(a, "too many hooks"); return at + size; }
    g_fnhook[(fn >> 2) & (FNHOOK_SIZE - 1)] = 1;
    g_fnprof |= FNPROF_HOOKS;
    return at + size;
}

static void carry_over(Map *m) {
    const uint32_t *now = (const uint32_t *)(uintptr_t)m->dst;
    uint64_t n = m->size / 4, read_to = 0;
    for (int pass = 0; pass < 2; pass++)  // the words first, then what they say
        for (uint64_t i = 0; i < n; i++) {
            if (now[i] == m->seen[i]) continue;
            uint64_t a = m->src + i * 4;
            if (!pass) {
                *(u32u *)(uintptr_t)a = now[i];
                if (!started && nwritten < (int)(sizeof written / sizeof written[0]) && mod_at(a)) written[nwritten++] = a;
                continue;
            }
            m->seen[i] = now[i];
            if (a >= read_to && (game_text(a) || in_old_main(a))) read_to = code_changed(a);
            else if (a >= read_to && in_stubs(a)) read_to = stub_changed(a);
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

static int addr_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static bool was_written(uint64_t a) {
    for (int i = 0; i < nwritten; i++)
        if (written[i] == a) return true;
    return false;
}

// Code a mod wrote for a hook to jump to, from a up to the jump it ends with: changes to the mod's own module
static void add_stub(Patched *late, uint64_t a) {
    const CodeMod *m = mod_at(a);
    if (!m || m->refused || !was_written(a)) return;
    Patched *p = &late[m - mods];
    if (!p->lib) {
        *p = patched_new(m->m);
        snprintf(p->nso, sizeof p->nso, "%s", m->nso);
    }
    uint64_t *s = realloc(p->splits, (p->nsplits + 2) * sizeof *s);
    if (!s) return;
    p->splits = s;
    uint64_t end = a;
    for (bool last = false; !last && end < a + 0x100; end += 4) {
        uint32_t w = word(end);
        last = w >> 26 == 5 || (w & 0xFE000000u) == 0xD6000000u;  // b; br, ret
        for (int b = 0; b < 4; b++) change_byte(p, (uint32_t)(end - p->base) + (uint32_t)b, (uint8_t)(w >> (8 * b)), "a mod");
    }
    for (int k = 0; k < 2; k++) {
        uint64_t at = k ? end : a;
        bool have = is_entry(p->lib, at);
        for (size_t i = 0; i < p->nsplits && !have; i++) have = p->splits[i] == at;
        if (!have) p->splits[p->nsplits++] = at;
    }
}

// The functions to translate again, for the last of `patched`
static void build_late(void) {
    Patched *p = &patched[npatched++];
    qsort(p->splits, p->nsplits, sizeof *p->splits, addr_cmp);
    if (!build_patched(p, NULL)) p->n = p->count = p->nextra = 0;
}

void codemods_started(void) {
    codemods_sync();
    pthread_mutex_lock(&lock);
    int n = npending, before = npatched;
    started = true;
    pthread_mutex_unlock(&lock);
    Patched late[MAX_CODE_MODS] = {0};
    uint64_t target;
    for (int i = 0; i < nhooks; i++) add_stub(late, hooks[i].target);
    for (int i = 0; i < n; i++)
        if (pending[i].size && jump_at(pending[i].at + (word(pending[i].at) == NOP ? 4 : 0), &target)) add_stub(late, target);
    for (int i = 0; i < MAX_CODE_MODS; i++)
        if (late[i].n) patched[npatched] = late[i], build_late();
    if (!n && npatched == before) return;
    const GameLibTables *g = gamelib_tables();
    for (uint32_t k = 0; k < *g->nmodules; k++) {
        const GameLibModule *m = &g->modules[k];
        Patched p = patched_new(m);
        p.splits = malloc(((size_t)n * 2 + 1) * sizeof *p.splits);
        bool any = false;
        for (int i = 0; i < n && p.splits; i++) {
            const Pending *q = &pending[i];
            if (q->a < m->base || q->a >= m->base + m->size) continue;
            any = true;
            if (!q->size)
                for (int b = 0; b < 4; b++) change_byte(&p, (uint32_t)(q->a - m->base) + (uint32_t)b, (uint8_t)(q->word >> (8 * b)), "a mod");
            else  // (and behind the jump, where a mod may go back to)
                for (int b = 0; b < (q->a == q->at ? 2 : 1); b++)
                    if (!is_entry(m, q->a + (b ? q->size : 0))) p.splits[p.nsplits++] = q->a + (b ? q->size : 0);
        }
        if (!any) { free(p.splits); continue; }
        for (int i = 0; i < before; i++)  // (with the changes of the mods' files: this library's functions run, not that one's)
            if (!strcmp(patched[i].module, m->name))
                for (size_t c = 0; c < patched[i].n; c++) change_byte(&p, patched[i].changes[c].off, patched[i].changes[c].byte, "a mod");
        patched[npatched] = p;
        build_late();
    }
    dispatch_init();  // (one thread runs so far)
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++)
        if (pending[i].size) code_changed(pending[i].at);
    pthread_mutex_unlock(&lock);
}

static __thread uint64_t unhooked;  // the function this thread is about to enter as it was

static void swap_v0_v1(Cpu *c) {
    __uint128_t v = c->v[0];
    c->v[0] = c->v[1], c->v[1] = v;
}

static uint32_t fix_of(uint64_t addr) {
    for (int i = 0, n = nhooks; i < n; i++)
        if (hooks[i].addr == addr) return hooks[i].fix;
    return 0;
}

int codemods_enter(Cpu *c, uint64_t addr) {
    bool as_it_was = unhooked == addr;
    if (as_it_was) unhooked = 0;
    for (int i = 0, n = nhooks; i < n && !as_it_was; i++)
        if (hooks[i].addr == addr) {
            const CodeMod *m = old_main ? mod_at(hooks[i].target) : NULL;
            if (m && m->refused) break;
            c->pc = hooks[i].target;
            if (hooks[i].fix & OLD_SWAP_V0_V1) swap_v0_v1(c);
            RT_DISPATCH(c);
            return 1;
        }
    GuestFn f = patched_fn(addr);
    if (!f) return 0;
    GUEST_CALL(f, c);
    return 1;
}

static void run_trampoline(Cpu *c) {
    uint64_t pc = c->pc;
    for (int i = 0, n = ntramps; i < n; i++)
        if (tramps[i].pc == pc) {
            unhooked = tramps[i].addr;
            if (in_stubs(unhooked)) {
                HostFn host = hle_function(unhooked);
                unhooked = 0;
                host(c);
                return;
            }
            GuestFn f = dispatch_lookup(unhooked);
            if (old_main && (fix_of(unhooked) & OLD_SWAP_V0_V1)) swap_v0_v1(c);
            __attribute__((musttail)) return f(c);
        }
    FATAL("no trampoline at %llx\n", (unsigned long long)pc);
}

GuestFn codemods_resolve(uint64_t pc) {
    if (!nmods || !mod_at(pc)) return NULL;
    for (int i = 0; i < npatched; i++)  // (code it wrote that was translated: what a hook jumps to, not a trampoline)
        for (size_t k = 0; k < patched[i].nsplits; k++)
            if (patched[i].splits[k] == pc) return NULL;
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
