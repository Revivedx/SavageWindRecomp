// Loads the recompiled game code library (runtime/gamelib.h).
#include "gamelib.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "game_cpu.h"
#include "game_sites.h"
#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

extern int simd_fma_unfused;
static const GameLibTables *g_tables;
static const GameLibTables *g_tables_b;  // (bench builds, SW_GAMELIB_AB: SAVAGEWIND_GAME_LIB_B, runtime/dispatch.c)
static char g_error[256];

// ------------------------------------------------------------------ the target (gamelib.h)
// GAMELIB_ARCH / GAMELIB_ARCH_COMPAT: the -march of each (Makefile GENARCH, GENARCH_COMPAT); GAMELIB_ID_COMPAT only
// where there is a compatible target.
#ifndef GAMELIB_ARCH
#define GAMELIB_ARCH ""
#endif

bool gamelib_compat(void) {
#ifdef GAMELIB_ID_COMPAT
    static int compat = -1;
    if (compat < 0) {
        const char *e = getenv("SAVAGEWIND_COMPAT_CPU");
        compat = (e && *e && strcmp(e, "0")) || !game_cpu_runs(GAMELIB_ARCH);
    }
    return compat;
#else
    return false;
#endif
}

const char *gamelib_id(void) {
#ifdef GAMELIB_ID_COMPAT
    if (gamelib_compat()) return GAMELIB_ID_COMPAT;
#endif
    return GAMELIB_ID;
}

const char *gamelib_cpu_problem(void) {
#ifdef GAMELIB_ID_COMPAT
    if (!game_cpu_runs(GAMELIB_ARCH_COMPAT))
        return "a CPU with SSE4.2 (Intel Nehalem / 2008 or newer, AMD Bulldozer / 2011 or newer)";
    return NULL;
#else
    return game_cpu_runs(GAMELIB_ARCH) ? NULL
                                       : "a CPU with AVX2 (Intel Haswell / 2013 or newer, AMD Excavator / Zen or newer)";
#endif
}

// ------------------------------------------------------------------ loading

GameSites g_site;
const char *g_game_version = "";

// Required sites must be present. Optional feature groups can be absent on an
// older game build; clear their helpers instead of preventing the game loading.
static bool take_sites(const GameLibTables *t) {
    static const struct {
        const char *name;
        size_t off;
        bool optional;
    } want[] = {
#define GAME_SITE_ENTRY(n) {#n, offsetof(GameSites, n), false},
        GAME_SITES(GAME_SITE_ENTRY)
#undef GAME_SITE_ENTRY
#define GAME_SITE_ENTRY(n) {#n, offsetof(GameSites, n), true},
        GAME_SITES_OPTIONAL(GAME_SITE_ENTRY)
#undef GAME_SITE_ENTRY
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        uint32_t k = 0;
        while (k < *t->nsites && strcmp(t->sites[k].name, want[i].name)) k++;
        if (k == *t->nsites) {
            if (want[i].optional) {
                *(uint64_t *)((char *)&g_site + want[i].off) = 0;
                continue;
            }
            snprintf(g_error, sizeof g_error, "the game code has no address for %s", want[i].name);
            return false;
        }
        *(uint64_t *)((char *)&g_site + want[i].off) = t->sites[k].addr;
    }
    g_game_version = t->version;
    return true;
}

// The library's id file (<library>.id, written next to it by the build): its GAMELIB_ID, read without loading it.
static bool read_id(const char *lib, char id[128]) {
    char path[1100];
    snprintf(path, sizeof path, "%s.id", lib);
    memset(id, 0, 128);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(id, 1, 127, f);
    fclose(f);
    while (n && (id[n - 1] == '\n' || id[n - 1] == '\r')) id[--n] = 0;
    return true;
}

static bool id_matches(const char *lib) {
    char id[128];
    return read_id(lib, id) && !strcmp(id, gamelib_id());
}

bool gamelib_other_cpu(const char *game_dir) {
#ifdef GAMELIB_ID_COMPAT
    char lib[1100], id[128];
    snprintf(lib, sizeof lib, "%s/%s", rt_game_code_dir(game_dir), GAMELIB_NAME);
    return read_id(lib, id) && !strcmp(id, gamelib_compat() ? GAMELIB_ID : GAMELIB_ID_COMPAT);
#else
    (void)game_dir;
    return false;
#endif
}

static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// The library's file is whole as far as its headers say: on Windows a PE image (MZ, PE at e_lfanew) whose sections'
// data all lie within the file; elsewhere an ELF or Mach-O header. A library with the right id that fails this was cut
// short or overwritten, and LoadLibrary refused it with error 193 (#1084): it counts as not built, so the start screen
// builds it again instead of the game stopping at Play.
static bool lib_intact(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    unsigned char h[64] = {0};
    bool ok = fread(h, 1, sizeof h, f) == sizeof h;
#ifdef _WIN32
    uint32_t pe = le32(h + 0x3c);
    unsigned char coff[24];
    ok = ok && h[0] == 'M' && h[1] == 'Z' && pe >= 0x40 && pe < (1u << 20) && !fseek(f, (long)pe, SEEK_SET) &&
         fread(coff, 1, sizeof coff, f) == sizeof coff && !memcmp(coff, "PE\0\0", 4);
    if (ok) {
        unsigned nsec = coff[6] | coff[7] << 8, opt = coff[20] | coff[21] << 8;
        uint64_t end = 0;
        ok = !fseek(f, (long)(pe + 24 + opt), SEEK_SET);
        for (unsigned i = 0; ok && i < nsec; i++) {
            unsigned char s[40];
            ok = fread(s, 1, sizeof s, f) == sizeof s;
            uint64_t e = (uint64_t)le32(s + 20) + le32(s + 16);  // (PointerToRawData + SizeOfRawData)
            if (ok && e > end) end = e;
        }
        long long size = ok && !_fseeki64(f, 0, SEEK_END) ? _ftelli64(f) : -1;
        ok = ok && size >= 0 && end <= (uint64_t)size;
    }
#elif defined(__APPLE__)
    uint32_t m = le32(h);
    ok = ok && (m == 0xfeedfacfu || m == 0xcffaedfeu || m == 0xcafebabeu || m == 0xbebafecau);
#else
    ok = ok && !memcmp(h, "\x7f" "ELF", 4);
#endif
    fclose(f);
    return ok;
}

bool gamelib_tools_match(const char *src_dir) {
    char path[1200], id[64] = "";
    snprintf(path, sizeof path, "%s/id.txt", src_dir);
    FILE *f = fopen(path, "rb");
    if (!f) return true;  // (a source checkout)
    bool read = fscanf(f, "%63s", id) == 1;
    fclose(f);
    if (read && !strcmp(id, GAMELIB_ID)) return true;
    LOG("[gamelib] the game code builder is of another version: %s, this program needs %s\n", read ? id : "none", GAMELIB_ID);
    return false;
}

bool gamelib_damaged(const char *game_dir) {
    char lib[1100];
    snprintf(lib, sizeof lib, "%s/%s", rt_game_code_dir(game_dir), GAMELIB_NAME);
    return exists(lib) && id_matches(lib) && !lib_intact(lib);
}

// The places to look, in order (gamelib.h). Returns how many were filled.
static int candidates(const char *game_dir, char out[3][1100]) {
    int n = 0;
    const char *env = getenv("SAVAGEWIND_GAME_LIB");
    if (env && *env) snprintf(out[n++], 1100, "%s", env);
    char exe_side[1024];
    if (rt_resource(GAMELIB_NAME, NULL, exe_side, sizeof exe_side) && exists(exe_side))
        snprintf(out[n++], 1100, "%s", exe_side);
    if (game_dir) snprintf(out[n++], 1100, "%s/%s", rt_game_code_dir(game_dir), GAMELIB_NAME);
    return n;
}

bool gamelib_present(const char *game_dir) {
    if (g_tables) return true;
    char c[3][1100];
    int n = candidates(game_dir, c);
    for (int i = 0; i < n; i++)
        if (exists(c[i]) && id_matches(c[i]) && lib_intact(c[i])) return true;
    return false;
}

// The game code (over 200 MB) and this program are read from the disk page by page, as each function first runs: on a
// hard drive ~10 ms each time, on whatever thread runs it, so the first minutes after the PC starts stopped for every
// new place and enemy (#1580). A thread reads them ahead, in file order (a couple of seconds), while the game starts.
// They go to the system's file cache, which gives the memory back when something else needs it.
static void *warm_thread(void *lib) {
    uint64_t t0 = plat_now_ns(), total = 0;
#ifdef _WIN32
    HMODULE mod[2] = {(HMODULE)lib, GetModuleHandleW(NULL)};
    for (int i = 0; i < 2; i++) {
        const IMAGE_DOS_HEADER *dos = (const void *)mod[i];
        size_t size = ((const IMAGE_NT_HEADERS *)((const char *)mod[i] + dos->e_lfanew))->OptionalHeader.SizeOfImage;
        for (size_t at = 0; at < size; at += 4u << 20) {  // (in pieces, so the game's own reads get their turn)
            WIN32_MEMORY_RANGE_ENTRY r = {(char *)mod[i] + at, size - at < 4u << 20 ? size - at : 4u << 20};
            if (!PrefetchVirtualMemory(GetCurrentProcess(), 1, &r, 0)) break;
            total += r.NumberOfBytes;
        }
    }
#else
    char *path = lib, *buf = malloc(1u << 20);
    FILE *f = fopen(path, "rb");
    for (size_t n; f && buf && (n = fread(buf, 1, 1u << 20, f)) > 0;) total += n;
    if (f) fclose(f);
    free(buf);
    free(path);
#endif
    LOG("[gamelib] %llu MB of code read ahead in %.0f ms\n", (unsigned long long)(total >> 20), (plat_now_ns() - t0) / 1e6);
    return NULL;
}

static void warm(const char *path) {
#ifdef _WIN32
    void *arg = LoadLibraryA(path);  // (the one open_lib loaded: never unloaded)
#else
    void *arg = strdup(path);
#endif
    pthread_t t;
    if (arg && pthread_create(&t, NULL, warm_thread, arg) == 0) pthread_detach(t);
}
// The game code on 2 MB pages (Linux). The library is about 180 MB of code, mapped from its file in 4 KB pages, and a
// frame runs a few MB of it spread all over: on a Steam Deck (64 + 512 instruction TLB entries, 4 MB of L3) the
// game's main thread ran 0.6 instructions a cycle, with 1.4 instruction TLB misses and 31 instruction-cache misses per
// thousand instructions. SAVAGEWIND_GAME_TEXT_HUGE=<MB> (or "all") copies the first <MB> of the library's code into
// anonymous memory at the same addresses, asked for as huge pages; "file" only asks the kernel for huge pages on the
// file's own mapping. It is done right after loading, before any of that code runs. Made for a library whose hot
// functions are linked first, on a 2 MB boundary (a link with a symbol ordering file: then <MB> covers them and no
// more memory is spent). perf and a debugger no longer find the file behind the copied part. Off by default.
#ifdef __linux__
#include <sys/mman.h>
static long smaps_kb(uintptr_t start, const char *field) {
    FILE *f = fopen("/proc/self/smaps", "r");
    if (!f) return -1;
    char line[1400];
    bool in = false;
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        unsigned long a, b;
        if (sscanf(line, "%lx-%lx ", &a, &b) == 2 && strchr(line, '-') < strchr(line, ' ')) in = a == start;
        else if (in && !strncmp(line, field, strlen(field))) { kb = atol(line + strlen(field)); break; }
    }
    fclose(f);
    return kb;
}

static void text_huge(const GameLibTables *t, const char *spec, const char *path) {
    if (!t || !spec || !*spec || !strcmp(spec, "0") || !*t->nmodules || !*t->modules[0].count) return;
    const uintptr_t HP = (uintptr_t)2 << 20;
    uintptr_t inside = (uintptr_t)t->modules[0].fns[0], lo = 0, hi = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[1400];
    while (fgets(line, sizeof line, f)) {
        unsigned long a, b;
        char perm[8];
        if (sscanf(line, "%lx-%lx %7s", &a, &b, perm) == 3 && perm[2] == 'x' && inside >= a && inside < b) {
            lo = a, hi = b;
            break;
        }
    }
    fclose(f);
    if (!lo) return;
    if (!strcmp(spec, "file")) {
        int rc = madvise((void *)lo, hi - lo, MADV_HUGEPAGE);
        LOG("[gamelib] huge pages: asked for on the file's mapping, %zu MB at %#lx%s (%s)\n", (size_t)(hi - lo) >> 20,
            (unsigned long)lo, rc ? ": refused" : (lo & (HP - 1)) ? " (not on a 2 MB boundary)" : "", path);
        return;
    }
    uintptr_t a = (lo + HP - 1) & ~(HP - 1), b = hi & ~(HP - 1);
    long mb = strcmp(spec, "all") ? atol(spec) : 0;
    if (mb > 0 && a + ((uintptr_t)mb << 20) < b) b = a + ((uintptr_t)mb << 20);
    if (b <= a) return;
    size_t n = b - a;
    void *tmp = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tmp == MAP_FAILED) {
        LOG("[gamelib] huge pages: no memory for %zu MB, left as it is\n", n >> 20);
        return;
    }
    memcpy(tmp, (void *)a, n);
    void *p = mmap((void *)a, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) FATAL("[gamelib] huge pages: the code's addresses could not be mapped again\n");
    madvise(p, n, MADV_HUGEPAGE);
    memcpy(p, tmp, n);
    munmap(tmp, n);
    if (mprotect(p, n, PROT_READ | PROT_EXEC)) FATAL("[gamelib] huge pages: the copied code could not be made executable\n");
    LOG("[gamelib] huge pages: %zu MB of code at %#lx, %ld MB of them on 2 MB pages%s (%s)\n", n >> 20, (unsigned long)a,
        smaps_kb(a, "AnonHugePages:") >> 10, a != lo ? " (the code does not start on a 2 MB boundary)" : "", path);
}
#else
static void text_huge(const GameLibTables *t, const char *spec, const char *path) { (void)t, (void)spec, (void)path; }
#endif

static const GameLibTables *open_lib(const char *path) {
#ifdef _WIN32
    HMODULE h = LoadLibraryA(path);
    if (!h) {
        DWORD err = GetLastError();
        snprintf(g_error, sizeof g_error, "can't load %s (error %lu)", path, err);
        if (plat_app_control_error(err))  // (the start screen and the error box go by these words)
            snprintf(g_error, sizeof g_error, "Windows app control blocked %s (error %lu)", path, err);
        if (err == ERROR_PROC_NOT_FOUND) {  // it calls a function this program doesn't have: built by another version's
            // files with this one's id (#1823). Without its id it counts as not built, so the start screen builds it again.
            char id[1100];
            snprintf(id, sizeof id, "%s.id", path);
            remove(id);
            snprintf(g_error, sizeof g_error, "%s was built with files of another version. Close Savage Wind, update it or "
                     "extract the whole download again, then start it: it will build the game code again", path);
        }
        return NULL;
    }
    // (the library asks for the functions of "savagewind.exe": with this program under another name, a second copy of the
    // program next to it was loaded for them, and the game crashed at its start)
    HMODULE host = GetModuleHandleA("savagewind.exe");
    if (host && host != GetModuleHandleA(NULL)) {
        snprintf(g_error, sizeof g_error, "this program was renamed: it has to be called savagewind.exe to run the game");
        return NULL;
    }
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { snprintf(g_error, sizeof g_error, "%s", dlerror()); return NULL; }
    GameLibEntry entry = (GameLibEntry)dlsym(h, GAMELIB_ENTRY);
#endif
    if (!entry) { snprintf(g_error, sizeof g_error, "%s: not game code", path); return NULL; }
    const GameLibTables *t = entry();
    if (!t || t->abi != GAMELIB_ABI || !t->id || strcmp(t->id, gamelib_id())) {
        snprintf(g_error, sizeof g_error, "%s was built for another version", path);
        return NULL;  // (left loaded: nothing of it runs)
    }
    return t;
}

const GameLibTables *gamelib_open_mod(const char *path, char *why, size_t why_size) {
    const GameLibTables *t = open_lib(path);
    if (!t) snprintf(why, why_size, "%s", g_error);
    else if (t->fma_unfused) *t->fma_unfused = simd_fma_unfused;
    return t;
}

bool gamelib_load(const char *game_dir, char *why, size_t why_size) {
    static bool tried;
    if (!tried) {
        tried = true;
        snprintf(g_error, sizeof g_error, "the game code hasn't been built: set up the game files on the start screen");
        char c[3][1100];
        int n = candidates(game_dir, c);
        const char *env = getenv("SAVAGEWIND_GAME_LIB");
        for (int i = 0; i < n && !g_tables; i++) {
            if (!exists(c[i])) continue;
            bool given = i == 0 && env && *env;  // SAVAGEWIND_GAME_LIB: loaded as given, the library's own id decides
            if (!given && !id_matches(c[i])) {
                snprintf(g_error, sizeof g_error, "%s was built for another version", c[i]);
                LOG("[gamelib] not loaded: %s\n", g_error);
                continue;
            }
            if (!lib_intact(c[i])) {
                snprintf(g_error, sizeof g_error, "%s is damaged: in Savage Wind Configuration, choose Set up game "
                         "files to build the game code again", c[i]);
                LOG("[gamelib] not loaded: %s\n", g_error);
                continue;
            }
            g_tables = open_lib(c[i]);
            if (g_tables && !take_sites(g_tables)) g_tables = NULL;
            // (every library tried gets its line in the log: the error shown is only the last one's)
            if (!g_tables) LOG("[gamelib] not loaded: %s (%s)\n", c[i], g_error);
            if (g_tables) {
                warm(c[i]);
                LOG("[gamelib] %s (game version %s, %u sites)\n", c[i], g_game_version, *g_tables->nsites);
                text_huge(g_tables, getenv("SAVAGEWIND_GAME_TEXT_HUGE"), c[i]);
#ifdef GAMELIB_ID_COMPAT
                LOG("[gamelib] target: %s\n", gamelib_compat() ? "compatible (" GAMELIB_ARCH_COMPAT
                                                                  ", no FMA instructions: slower)"
                                                                : GAMELIB_ARCH);
#endif
                for (uint32_t k = 0; k < *g_tables->nmodules; k++) {
                    const GameLibModule *m = &g_tables->modules[k];
                    LOG("[gamelib]   %-8s %llx-%llx %llu functions\n", m->name, (unsigned long long)m->base,
                        (unsigned long long)(m->base + m->size), (unsigned long long)*m->count);
                }
            }
        }
    }
#ifdef SW_GAMELIB_AB
    static bool tried_b;
    const char *lib_b = getenv("SAVAGEWIND_GAME_LIB_B");
    if (g_tables && !tried_b && lib_b && *lib_b) {  // (it must carry this runtime's id, as the first one does)
        tried_b = true;
        g_tables_b = open_lib(lib_b);
        if (g_tables_b == g_tables) g_tables_b = NULL;  // (the same file twice)
        if (g_tables_b) {
            LOG("[gamelib] second library %s\n", lib_b);
            text_huge(g_tables_b, getenv("SAVAGEWIND_GAME_TEXT_HUGE_B"), lib_b);
        } else {
            LOG("[gamelib] second library %s not loaded: %s\n", lib_b, g_error);
        }
    }
#endif
    if (!g_tables && why) snprintf(why, why_size, "%s", g_error);
    return g_tables != NULL;
}

const GameLibTables *gamelib_tables(void) { return g_tables; }
const GameLibTables *gamelib_tables_b(void) { return g_tables_b; }

#ifndef _WIN32
__attribute__((visibility("hidden")))
#endif
int simd_fma_unfused;  // (the runtime's own copy, for its code built without FMA instructions)

void gamelib_sync(void) {
    static int env = -2, cur = -1;
    if (env == -2) {  // SAVAGEWIND_FAST_FMA=0/1: in place of the setting
        const char *e = getenv("SAVAGEWIND_FAST_FMA");
        env = e && *e ? strcmp(e, "0") != 0 : -1;
    }
    int want = gamelib_compat() && (env >= 0 ? env : g_settings.fast_fma);
    if (!g_tables || want == cur) return;
    cur = want;
    if (g_tables->fma_unfused) *g_tables->fma_unfused = want;
    simd_fma_unfused = want;
    if (gamelib_compat()) LOG("[gamelib] fma: %s\n", want ? "fast (two roundings)" : "exact (as the console)");
}
