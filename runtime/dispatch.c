// Guest address -> recompiled function lookup, and host (HLE) function registry.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "codemods.h"
#include "benchopt.h"
#include "control_mem.h"
#include "gamelib.h"
#include "hle.h"
#include "kernel.h"

// Every function on the way from rt_dispatch to the game function tail-calls the next with the same signature (the
// game code's: runtime/cpu.h GFN_PARAMS), so chains of indirect jumps don't grow the host stack, and hands the game
// function the slots it was given. rt_dispatch gives them the Cpu's values (its callers stored every register first),
// which also makes it the right call for a library of the older kind, void f(Cpu *c); rt_dispatch_r (gen.py --regabi)
// takes them as its caller hands them. A host function (HLE, an override) is called and returns X0 from the Cpu.
// (Windows x64: three slots, so that every argument is in a register: runtime/cpu.h GFN_PARAMS)
#if defined(_WIN32)
#define DARGS Cpu *c, uint64_t a0_, uint64_t a1_, uint64_t a2_
#define DPASS c, a0_, a1_, a2_
#define DLOAD() (a0_ = c->x[0], a1_ = c->x[1], a2_ = c->x[2])
#else
#define DARGS Cpu *c, uint64_t a0_, uint64_t a1_, uint64_t a2_, uint64_t a3_, uint64_t a4_
#define DPASS c, a0_, a1_, a2_, a3_, a4_
#define DLOAD() (a0_ = c->x[0], a1_ = c->x[1], a2_ = c->x[2], a3_ = c->sp, a4_ = c->x[19])
#endif
#define DGO(f) __attribute__((musttail)) return ((GuestFnR)(void (*)(void))(f))(DPASS)

typedef struct { const uint64_t *addrs; const GuestFn *fns; uint64_t count, lo, hi; } FnTable;
static FnTable tables[3 * MAX_MODULES + 2 * MAX_CODE_MODS];  // one per module of the game code (runtime/gamelib.h) and code mod
static int ntables;

// Bench builds (make GAMELIB_AB=1): a second build of the game code, loaded beside the first
// (SAVAGEWIND_GAME_LIB_B, runtime/gamelib.c), and the `gamelib a|b` control command picks whose functions run. Two
// builds are then compared in one start, on the same scene, a few seconds apart: two starts of one build differ by
// about 3% in cycles a frame, more than most changes to the game code give. g_ab counts the switches and its lowest
// bit is the library (0: the first). A thread's cache keys carry the count, so after a switch each entry misses once
// and is looked up in the other library's table. Calls the game code makes directly stay inside their library: a
// function that never returns (a thread's loop) keeps running the library it started in, what it calls through a
// pointer follows the switch.
#ifdef SW_GAMELIB_AB
#include <stdatomic.h>
static FnTable tables_b[MAX_MODULES];
static bool have_b;
static _Atomic uint64_t g_ab;
#define AB_NOW() atomic_load_explicit(&g_ab, memory_order_relaxed)
#define AB_KEY(pc, n) ((pc) ^ ((n) << 44))  // (guest addresses stay under 2^40)
#define AB_TABLES(n) (((n) & 1) ? tables_b : tables)
#else
#define AB_NOW() 0ull
#define AB_KEY(pc, n) (pc)
#define AB_TABLES(n) tables
#endif


// HLE stubs live at fake addresses HLE_BASE + 16*i
#define MAX_HLE 4096
typedef struct { const char *name; HostFn fn; } HleSlot;
static HleSlot hle_slots[MAX_HLE];
static int hle_count;

// Overrides of recompiled guest functions (by address). Each also has a host stub (an HLE address for the same
// function), which the PLT slots that bind the guest function hold instead of it (loader.c): game code generated
// with gen.py --plt-direct calls a PLT slot's function directly while the slot holds that function's address, so
// without this it never reaches the override (the sdk's call to CommandListProcessor::Process did that, and the
// game was silent: audio.c sdk_process never took the final mix).
#define MAX_OVERRIDE 1024
static struct { uint64_t addr; HostFn fn; const char *name; uint64_t stub; } overrides[MAX_OVERRIDE];
static int override_count;

// Host implementations registered by name (runtime/hle/*.c fill this via HLE_FUNC)
typedef struct { const char *name; HostFn fn; } HleImpl;
#ifdef __APPLE__
extern const HleImpl __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImpl __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__)
extern const HleImpl __start_hle_impls[], __stop_hle_impls[];  // (ELF: defined by the linker)
#else
// PE/COFF: the linker sorts .hle$a < .hle$m (entries, hle.h) < .hle$z by the text after '$'.
__attribute__((section(".hle$a"), used)) static const HleImpl __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImpl __stop_hle_impls[1];
#endif

HostFn hle_lookup_impl(const char *name) {
    const char *skip = getenv("SAVAGEWIND_HLE_SKIP");  // debugging: disable HLE for names containing this
    if (skip && strstr(name, skip)) return NULL;
    const HleImpl *start = __start_hle_impls, *stop = __stop_hle_impls;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const HleImpl *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p->fn;
    return NULL;
}

static void hle_unimplemented(Cpu *c);

uint64_t hle_register(const char *name, HostFn fn) {
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) return HLE_BASE + 16ull * i;
    if (hle_count == MAX_HLE) FATAL("too many HLE stubs\n");
    hle_slots[hle_count].name = strdup(name);
    hle_slots[hle_count].fn = fn;
    return HLE_BASE + 16ull * hle_count++;
}

void hle_override(uint64_t addr, HostFn fn, const char *name) {
    if (override_count == MAX_OVERRIDE) FATAL("too many overrides\n");
    char stub_name[256];
    snprintf(stub_name, sizeof stub_name, "<override %llx> %s", (unsigned long long)addr, name);
    uint64_t stub = hle_register(stub_name, fn);
    overrides[override_count].addr = addr;
    overrides[override_count].fn = fn;
    overrides[override_count].name = name;
    overrides[override_count].stub = stub;
    override_count++;
    int n = loader_rebind_plt(addr, stub);
    LOG("[hle] override %s at %llx: %d PLT slots call it\n", name, (unsigned long long)addr, n);
}

HostFn hle_function(uint64_t stub) {
    uint64_t i = (stub - HLE_BASE) / 16;
    return stub >= HLE_BASE && i < (uint64_t)hle_count ? hle_slots[i].fn : NULL;
}

uint64_t hle_override_stub(uint64_t addr) {
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == addr) return overrides[i].stub;
    return 0;
}

static __thread uint64_t unimpl_pc;
static int unimpl_counts[MAX_HLE];
static void hle_unimplemented(Cpu *c) {
    int i = (int)((unimpl_pc - HLE_BASE) / 16);
    if (unimpl_counts[i]++ < 3)
        LOG("[hle] UNIMPLEMENTED %s (x0=%llx x1=%llx lr=%llx) -> returning 0\n", hle_slots[i].name, c->x[0],
            c->x[1], c->x[30]);
    c->x[0] = 0;
}

uint64_t guest_sym(const char *name) {
    // small cache: callers pass string literals, so pointer identity is a good key
    static struct { const char *name; uint64_t addr; } cache[64];
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64 && cache[i].name; i++)
        if (cache[i].name == name) { uint64_t a = cache[i].addr; pthread_mutex_unlock(&m); return a; }
    pthread_mutex_unlock(&m);
    uint64_t a = loader_find_symbol(name);
    if (!a) FATAL("guest symbol %s not found\n", name);
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64; i++) if (!cache[i].name) { cache[i].name = name; cache[i].addr = a; break; }
    pthread_mutex_unlock(&m);
    return a;
}

static uint64_t hle_next = HLE_HEAP;
RT_ON_RESET(hle_heap_reset) { hle_next = HLE_HEAP; }  // (guest memory, wiped by the reboot)

void *hle_alloc(uint64_t size) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) FATAL("HLE heap exhausted\n");
    pthread_mutex_unlock(&m);
    plat_commit(a, size);
    memset((void *)a, 0, size);
    return (void *)a;
}

static void dispatch_hash_build(unsigned set, const void *tb);
void dispatch_init(void) {  // (after gamelib_load)
    const GameLibTables *g = gamelib_tables();
    ntables = 0;
    for (uint32_t i = 0; i < *g->nmodules && i < MAX_MODULES; i++) {
        const GameLibModule *m = &g->modules[i];
        uint64_t n = *m->count;
        if (n) tables[ntables++] = (FnTable){m->addrs, m->fns, n, m->addrs[0], m->addrs[n - 1]};
    }
    const GameLibModule *m;
    for (int i = 0; codemods_get(i, NULL, NULL, &m); i++) {
        uint64_t n = *m->count;
        if (n) tables[ntables++] = (FnTable){m->addrs, m->fns, n, m->addrs[0], m->addrs[n - 1]};
    }
    const uint64_t *addrs;
    const GuestFn *fns;
    uint64_t count;
    for (int i = 0; codemods_extra(i, &addrs, &fns, &count); i++)
        if (count) tables[ntables++] = (FnTable){addrs, fns, count, addrs[0], addrs[count - 1]};
    extern uintptr_t dispatch_fn_base;
    if (ntables) dispatch_fn_base = (uintptr_t)tables[0].fns[0];
    dispatch_hash_build(0, tables);
#ifdef SW_GAMELIB_AB
    extern const GameLibTables *gamelib_tables_b(void);  // runtime/gamelib.c
    const GameLibTables *b = gamelib_tables_b();
    int k = 0;
    have_b = b && *b->nmodules == *g->nmodules;
    for (uint32_t i = 0; have_b && i < *b->nmodules && i < MAX_MODULES; i++) {
        const GameLibModule *m = &b->modules[i];
        uint64_t n = *m->count;
        if (!n) continue;
        if (k >= ntables || n != tables[k].count || memcmp(m->addrs, tables[k].addrs, n * sizeof *m->addrs)) have_b = false;
        else tables_b[k++] = (FnTable){m->addrs, m->fns, n, m->addrs[0], m->addrs[n - 1]};
    }
    if (have_b && k != ntables) have_b = false;
    if (have_b) dispatch_hash_build(1, tables_b);
    if (b) LOG("[gamelib] second library: %s\n", have_b ? "the same functions, ready (gamelib b)" : "its functions are not the first one's: not used");
#endif
}

// (bench builds) Which library's functions run: 0 the first, 1 the second; -1 when there is no second one.
int dispatch_gamelib(void) {
#ifdef SW_GAMELIB_AB
    if (have_b) return (int)(AB_NOW() & 1);
#endif
    return -1;
}

// (bench builds) Picks the library. Called from the control commands only (one at a time, on the presenting thread).
bool dispatch_gamelib_set(int second) {
#ifdef SW_GAMELIB_AB
    if (!have_b) return !second;
    if ((int)(AB_NOW() & 1) != (second != 0)) atomic_fetch_add_explicit(&g_ab, 1, memory_order_relaxed);
    return true;
#else
    return !second;
#endif
}

static GuestFn lookup_in(const FnTable *tb, uint64_t addr) {
    for (int t = 0; t < ntables; t++) {
        const FnTable *ft = &tb[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

// The recompiled function a host address is in (the thread dump: runtime/sampler.c sampler_thread_where): an index of
// every function's host address, sorted once. pc 0 only builds it. false: not in a recompiled function.
typedef struct { uintptr_t host; uint64_t guest; } HostIndexEntry;
static HostIndexEntry *host_index;
static size_t host_count;
static int host_fn_cmp(const void *a, const void *b) {
    uintptr_t x = ((const HostIndexEntry *)a)->host, y = ((const HostIndexEntry *)b)->host;
    return x < y ? -1 : x > y;
}
bool dispatch_host_fn(uintptr_t pc, uint64_t *guest, uintptr_t *off) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (!host_index) {
        size_t n = 0;
        for (int t = 0; t < ntables; t++) n += tables[t].count;
        host_index = n ? malloc(n * sizeof *host_index) : NULL;
        for (int t = 0; host_index && t < ntables; t++)
            for (uint64_t k = 0; k < tables[t].count; k++)
                host_index[host_count++] = (HostIndexEntry){(uintptr_t)tables[t].fns[k], tables[t].addrs[k]};
        if (host_index) qsort(host_index, host_count, sizeof *host_index, host_fn_cmp);
    }
    pthread_mutex_unlock(&m);
    if (!pc || !host_count || pc < host_index[0].host) return false;
    size_t lo = 0, hi = host_count;
    while (hi - lo > 1) {
        size_t mid = (lo + hi) / 2;
        if (host_index[mid].host <= pc) lo = mid;
        else hi = mid;
    }
    if (pc - host_index[lo].host > (1u << 20)) return false;  // (past the last function: the runtime's own code)
    *guest = host_index[lo].guest, *off = pc - host_index[lo].host;
    return true;
}

GuestFn dispatch_lookup(uint64_t addr) { return lookup_in(AB_TABLES(AB_NOW()), addr); }

// Small direct-mapped cache in front of the binary search (dispatch_old: dispatch_lean 0, cpuopts bit 1024 off)
#define DCACHE 4096
typedef struct { uint64_t addr; GuestFn fn; } DEntry;
static __thread DEntry dcache[DCACHE];

// What a call to c->pc runs, found the slow way. *kind: 0 one of the game code's functions (cacheable), 1 a host
// function (HLE) with a fixed target (every call still passes the unwind point; only cpuopts bit 1024's table keeps
// these), 2 not to be cached (an HLE stub without an implementation, an override: looked up at every call, as they
// always were). hashed: dispatch_lean's hash table of the game's functions before the binary search.
static GuestFn hash_find(unsigned set, uint64_t pc);
static GuestFn dispatch_find(Cpu *c, uint64_t ab, int *kind, bool hashed) {
    uint64_t pc = c->pc;
    *kind = 2;
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        rt_unwind_point();  // (an HLE call is a reboot's safe point)
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            if (hle_slots[i].fn) { *kind = 1; return hle_slots[i].fn; }
            unimpl_pc = pc;
            *kind = 2;
            return hle_unimplemented;
        }
    }
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == pc) return overrides[i].fn;
    GuestFn f = codemods_resolve(pc);  // (a hook's way back to the function it took over)
    if (!f && hashed) f = hash_find((unsigned)(ab & 1), pc);
    if (!f) f = lookup_in(AB_TABLES(ab), pc);
    if (!f) {
        uint64_t off;
        const char *s = loader_symbol_at(c->x[30], &off);
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", pc, c->x[30], s ? s : "?", off);
    }
    *kind = 0;
    return f;
}

static GuestFn dispatch_slow(Cpu *c, bool *gamep) {
    uint64_t ab = AB_NOW();  // (read once: the function and its cache key are the same library's)
    int kind;
    GuestFn f = dispatch_find(c, ab, &kind, false);
    *gamep = kind == 0;
    if (kind == 0) {  // (HLE calls aren't cached here, so every one passes the unwind point)
        unsigned h = (unsigned)(c->pc >> 2) & (DCACHE - 1);
        dcache[h].addr = AB_KEY(c->pc, ab);
        dcache[h].fn = f;
    }
    return f;
}

// The path as it was (benchopt.h dispatch_lean 0, cpuopts bit 1024 off). Always tail-calls a game function, so chains
// of indirect jumps don't grow the host stack.
__attribute__((noinline)) static uint64_t dispatch_old(DARGS) {
    KThread *t = c->thread;  // (a better thread waiting for this one's core gets it: kernel.c kernel_preempt)
    if (t && t->core_held >= 0 && __builtin_expect(g_core_best_wait[t->core_held].v < t->prio, 0)) kernel_preempt(t);
    unsigned h = (unsigned)(c->pc >> 2) & (DCACHE - 1);
    if (dcache[h].addr == AB_KEY(c->pc, AB_NOW())) DGO(dcache[h].fn);
    bool game;
    GuestFn f = dispatch_slow(c, &game);
    if (!game) { f(c); return c->x[0]; }
    DGO(f);
}

// The lean path (benchopt.h dispatch_lean, on by default). On a Steam Deck rt_dispatch was 9.5% of the game's main
// thread and 6% of all the process's CPU time, and inside it: 39% the load of the cache entry (16 bytes each, 64 KB a
// thread: twice the L1 data cache), 13% the two loads of the core hand-over check (g_core_best_wait is written by
// the other game threads), 9% the pushes and pops of a stack frame only the miss path needs. So:
//   - an entry is 8 bytes: the address as its offset in the guest's code range, the function as its offset from the
//     first one (32 KB a thread, twice as many entries per cache line);
//   - every way out is a tail call, so the hit path has no frame;
//   - a miss finds the function in a hash table of all of them (one probe, 4 MB, shared) instead of a binary search
//     over 180,000 addresses: measured, that search was 3.8% of the main thread;
//   - dispatch_lean above 1 runs the hand-over check only every that many calls of a thread. Measured at 16 it took
//     5% of the main thread's instructions away and 1.5% of the frame rate with them (a better thread waits for its
//     core): the default is 1, the check at every call as before.
typedef struct { uint32_t key; int32_t off; } DLean;  // key: pc - GUEST_CODE_LO + 1 (0: empty); off: fn - fn_base
#define GUEST_CODE_LO 0x7000000000ull
#ifdef SW_GAMELIB_AB
#define DLEAN_SETS 2  // (one cache per library: nothing to forget at a switch)
#define DLEAN_SET(ab) ((ab) & 1)
#else
#define DLEAN_SETS 1
#define DLEAN_SET(ab) 0
#endif
// (16384 entries a set instead of 4096 measured no gain: 2026-11-20, Kakariko and castle, in one start)
#define DMASK (DCACHE - 1)
static __thread DLean dlean[DLEAN_SETS][DCACHE];
static __thread int disp_left;  // calls of this thread until its next hand-over check
uintptr_t dispatch_fn_base;     // (dispatch_init: the first function of the game code)
#define fn_base dispatch_fn_base

// Every function of the game code by address, open addressing: key (pc - GUEST_CODE_LO) / 4 + 1 (0: empty).
#define HBITS 19
static DLean *htab[2];  // (one per library; NULL: not built, the binary search answers)

static void hash_build(unsigned set, const FnTable *tb);
static void dispatch_hash_build(unsigned set, const void *tb) { hash_build(set, tb); }
static void hash_build(unsigned set, const FnTable *tb) {
    free(htab[set]);
    htab[set] = NULL;
    uint64_t total = 0;
    for (int t = 0; t < ntables; t++) total += tb[t].count;
    if (!fn_base || total > (1u << HBITS) * 3 / 4) return;
    DLean *h = calloc((size_t)1 << HBITS, sizeof *h);
    if (!h) return;
    for (int t = 0; t < ntables; t++)
        for (uint64_t i = 0; i < tb[t].count; i++) {
            uint64_t d = tb[t].addrs[i] - GUEST_CODE_LO;
            intptr_t off = (intptr_t)((uintptr_t)tb[t].fns[i] - fn_base);
            if ((d & 3) || (d >> 2) + 1 > UINT32_MAX || off != (int32_t)off) { free(h); return; }  // (not built: the search)
            uint32_t key = (uint32_t)(d >> 2) + 1, k = (key * 0x9E3779B1u) >> (32 - HBITS);
            while (h[k].key) k = (k + 1) & ((1u << HBITS) - 1);
            h[k].key = key, h[k].off = (int32_t)off;
        }
    htab[set] = h;
}

static GuestFn hash_find(unsigned set, uint64_t pc) {
    const DLean *h = htab[set];
    uint64_t d = pc - GUEST_CODE_LO;
    if (!h || (d & 3) || (d >> 2) + 1 > UINT32_MAX) return NULL;
    uint32_t key = (uint32_t)(d >> 2) + 1;
    for (uint32_t k = (key * 0x9E3779B1u) >> (32 - HBITS);; k = (k + 1) & ((1u << HBITS) - 1)) {
        if (h[k].key == key) return (GuestFn)(fn_base + (intptr_t)h[k].off);
        if (!h[k].key) return NULL;
    }
}

__attribute__((noinline)) static uint64_t lean_miss(DARGS) {
    uint64_t ab = AB_NOW();
    int kind;
    GuestFn f = dispatch_find(c, ab, &kind, true);
    bool game = kind == 0;
    uint64_t d = c->pc - GUEST_CODE_LO;
    intptr_t off = (intptr_t)((uintptr_t)f - fn_base);
    if (game && d + 1 <= UINT32_MAX && off == (int32_t)off) {
        DLean *e = &dlean[DLEAN_SET(ab)][(unsigned)(d >> 2) & DMASK];
        e->off = (int32_t)off;
        e->key = (uint32_t)(d + 1);
    }
    if (!game) { f(c); return c->x[0]; }
    DGO(f);
}

__attribute__((noinline)) static uint64_t lean_go(DARGS) {
    uint64_t d = c->pc - GUEST_CODE_LO;
    DLean e = dlean[DLEAN_SET(AB_NOW())][(unsigned)(d >> 2) & DMASK];
    if (__builtin_expect((uint64_t)e.key == d + 1, 1)) DGO(fn_base + (intptr_t)e.off);
    __attribute__((musttail)) return lean_miss(DPASS);
}

__attribute__((noinline)) static uint64_t lean_check(DARGS) {
    int every = OPT_VAL(DISPATCH_LEAN);
    disp_left = every > 0 ? every : 1;
    KThread *t = c->thread;
    if (t && t->core_held >= 0 && g_core_best_wait[t->core_held].v < t->prio) kernel_preempt(t);
    __attribute__((musttail)) return lean_go(DPASS);
}

__attribute__((noinline)) static uint64_t lean_yield(DARGS) {
    if (c->thread) kernel_preempt(c->thread);  // (it checks again whether a better thread waits)
    __attribute__((musttail)) return lean_go(DPASS);
}

// cpuopts bit 1024 (Beta 1, PR #989), the new body: the thread's table is found through its KThread (already read for the preemption check), not through
// the thread-local storage (on Windows: the TLS index, the thread block's slot table, the slot, then the table),
// holds host (HLE) targets too (the entry's address with bit 0 set; every call of one still passes the unwind point, which
// only does something while g_rt_unwind is set: then the slow path takes it), and every path that is not a hit is out of
// line, so that a hit needs no stack frame (the old body pushed 5 registers and took 0x40 bytes of stack before its first
// compare). A Cpu without a thread (a host thread calling guest code) takes the old body.
// Beta 1 wrote it for rt_dispatch's old signature; here it takes this file's (DARGS), so a host target is called and X0
// returned from the Cpu, as in dispatch_old, and is never a tail call: a hit on one goes through dispatch_fast_slow,
// which passes the unwind point. A game entry's key carries the library switch count in bench builds (AB_KEY), as
// dcache's. It runs only where dispatch_lean is 0 (benchopt.h): dispatch_lean's own cache is the Deck's path, and no
// call goes through both.
static __attribute__((noinline, cold)) uint64_t dispatch_fast_slow(DARGS) {
    KThread *t = c->thread;
    if (t->core_held >= 0 && g_core_best_wait[t->core_held].v < t->prio) kernel_preempt(t);
    uint64_t pc = c->pc, ab = AB_NOW();
    DEntry *tab = (DEntry *)t->dcache;
    if (!tab) tab = t->dcache = calloc(DCACHE, sizeof(DEntry));  // (NULL when out of memory: nothing is cached)
    DEntry *e = tab ? &tab[(pc >> 2) & (DCACHE - 1)] : NULL;
    if (e && e->addr == AB_KEY(pc, ab)) DGO(e->fn);
    if (e && e->addr == (pc | 1)) {  // (an HLE target)
        rt_unwind_point();
        e->fn(c);
        return c->x[0];
    }
    int kind;
    GuestFn f = dispatch_find(c, ab, &kind, false);
    if (e && kind <= 1 && !(pc & 1)) {  // (an odd pc is never cached: its address would read as an even pc's host tag)
        e->addr = kind ? pc | 1 : AB_KEY(pc, ab);
        e->fn = f;
    }
    if (kind) { f(c); return c->x[0]; }
    DGO(f);
}

static __attribute__((noinline)) uint64_t dispatch_fast(DARGS) {
    KThread *t = c->thread;
    if (__builtin_expect(!t, 0)) __attribute__((musttail)) return dispatch_old(DPASS);
    if (__builtin_expect(t->core_held >= 0 && g_core_best_wait[t->core_held].v < t->prio, 0))
        __attribute__((musttail)) return dispatch_fast_slow(DPASS);
    DEntry *tab = (DEntry *)t->dcache;
    if (__builtin_expect(!tab, 0)) __attribute__((musttail)) return dispatch_fast_slow(DPASS);
    uint64_t pc = c->pc;
    DEntry *e = &tab[(pc >> 2) & (DCACHE - 1)];
    if (__builtin_expect(e->addr == AB_KEY(pc, AB_NOW()), 1)) DGO(e->fn);
    __attribute__((musttail)) return dispatch_fast_slow(DPASS);  // (a miss, or a host target)
}

volatile int g_opt_dispatch_fast;  // (exec.c: cpuopts bit 1024)

// dispatch_lean 0 (the path as it was, or with cpuopts bit 1024 Beta 1's per-thread table) and above 1 (the
// hand-over check only every that many calls)
__attribute__((noinline)) static uint64_t dispatch_other(DARGS) {
    if (!OPT_VAL(DISPATCH_LEAN)) {
        if (g_opt_dispatch_fast) __attribute__((musttail)) return dispatch_fast(DPASS);
        __attribute__((musttail)) return dispatch_old(DPASS);
    }
    if (--disp_left <= 0) __attribute__((musttail)) return lean_check(DPASS);
    __attribute__((musttail)) return lean_go(DPASS);
}

// Always tail-calls a game function, so chains of indirect jumps don't grow the host stack. A better thread waiting
// for this one's core gets it first (kernel.c kernel_preempt): benchopt dispatch_hand reads that from the flag the
// kernel keeps in the Cpu (preempt, as generated loops do), else from the thread and its core's shared entry as before.
#define DISPATCH_BODY                                                                                                 \
    if (__builtin_expect(OPT_VAL(DISPATCH_LEAN) != 1, 0)) __attribute__((musttail)) return dispatch_other(DPASS);    \
    if (OPT_VAL(DISPATCH_HAND)) {                                                                                     \
        if (__builtin_expect(c->preempt, 0)) __attribute__((musttail)) return lean_yield(DPASS);                    \
    } else {                                                                                                          \
        KThread *t = c->thread;                                                                                       \
        if (__builtin_expect(t && t->core_held >= 0 && g_core_best_wait[t->core_held].v < t->prio, 0))                \
            __attribute__((musttail)) return lean_yield(DPASS);                                                       \
    }                                                                                                                 \
    uint64_t d = c->pc - GUEST_CODE_LO;                                                                               \
    DLean e = dlean[DLEAN_SET(AB_NOW())][(unsigned)(d >> 2) & DMASK];                                                 \
    if (__builtin_expect((uint64_t)e.key == d + 1, 1)) DGO(fn_base + (intptr_t)e.off);                               \
    __attribute__((musttail)) return lean_miss(DPASS);
uint64_t rt_dispatch(DARGS) {
    DLOAD();  // (REGABI_CPU)
    DISPATCH_BODY
}
uint64_t rt_dispatch_r(DARGS) {
    DISPATCH_BODY
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    RT_DISPATCH(c);
    c->x[30] = lr;
}

// Host pc -> recompiled guest function containing it ("f_<addr>"), for hosts without symbol lookup.
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static uint64_t (*byhost)[2];  // {host address, guest address}, sorted by host address
    static uint64_t n;
    static __thread char name[32];
    if (!byhost) {
        uint64_t total = 0, k = 0;
        for (int t = 0; t < ntables; t++) total += tables[t].count;
        uint64_t (*v)[2] = malloc(total * sizeof *v);
        if (!v) return NULL;
        for (int t = 0; t < ntables; t++)
            for (uint64_t i = 0; i < tables[t].count; i++) {
                v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
                v[k++][1] = tables[t].addrs[i];
            }
        qsort(v, k, sizeof *v, cmp_host);
        n = k;
        byhost = v;
    }
    uint64_t lo = 0, hi = n;  // last entry with host address <= pc
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (byhost[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - byhost[lo - 1][0] > 0x100000) return NULL;
    snprintf(name, sizeof name, "f_%llx", (unsigned long long)byhost[lo - 1][1]);
    if (offset) *offset = pc - byhost[lo - 1][0];
    return name;
}

static const char *host_sym(uint64_t pc, uint64_t *offset) {
    const char *s = plat_symbol(pc, offset);
    return s ? s : rt_host_fn_name(pc, offset);
}

void (*rt_crash_note)(void);
void (*rt_crash_memory_note)(void);
void (*rt_setup_crash_note)(void);
void (*rt_pipe_crash_note)(void);

uint64_t rt_log_bytes;  // what rt_log has taken this run (rt.h RT_LOG_CAP)

void rt_log_capped(void) {
    fprintf(stderr, "[log] this log reached %llu MB: later lines are left out until the next start, crash reports "
                    "still come through\n", (unsigned long long)(RT_LOG_CAP >> 20));
}

// Threads that faulted during another's report. The report names them at its end: their own line landed inside one of its.
static _Atomic uint64_t late_faults[8];
static _Atomic unsigned nlate_faults;
static void late_fault_line(unsigned i) {
    uint64_t t = atomic_exchange(&late_faults[i], 0);  // (whoever takes it writes it: once)
    if (t) fprintf(stderr, "FATAL: another fault on thread %llu while reporting the first one\n", (unsigned long long)t);
}

static void fatal_claim(void) {
    static atomic_flag reporting = ATOMIC_FLAG_INIT;
    static __thread volatile sig_atomic_t entered;
    // Mark entry before claiming: a fault during the claim must not park this thread behind itself.
    if (entered) { signal(SIGABRT, SIG_DFL); abort(); }
    entered = 1;
    if (atomic_flag_test_and_set(&reporting)) {
        unsigned i = atomic_fetch_add(&nlate_faults, 1);
        if (i < 8) atomic_store(&late_faults[i], (uint64_t)(uintptr_t)pthread_self());
        for (int s = 1;; s++) {
            plat_wait_until_ns(plat_now_ns() + 1000000000ull);
            if (s == 5 && i < 8) late_fault_line(i);  // (the report is stuck, or was done before this fault)
        }
    }
}

// A length-prefixed name of the game's files, printable characters only.
static bool peek_name(uint64_t at, char *out, size_t max) {
    uint16_t n;
    if ((at & 1) || !control_mem_peek(at, &n, sizeof n) || !n || n >= max || !control_mem_peek(at + 2, out, n)) return false;
    out[n] = 0;
    for (int i = 0; i < n; i++) if (out[i] < 0x20 || out[i] > 0x7e) return false;
    return true;
}
// The model file an address lies in, looked for backwards from it (0: none).
static uint64_t model_file_of(uint64_t p) {
    static uint64_t page[512];
    uint64_t at = p & ~0xfffull;
    for (int n = 0; n < 0x4000 && at >= HEAP_BASE; n++, at -= 0x1000) {  // (64 MB)
        if (!control_mem_peek(at, page, sizeof page)) return 0;
        for (int i = 511; i >= 0; i--) {
            uint64_t f = at + 8 * (uint64_t)i;
            uint32_t h[6];  // from +8: version, byte order, the name's place, flags, relocations, size
            if (page[i] != 0x2020202053455246ull || f > p || !control_mem_peek(f + 8, h, sizeof h)) continue;  // "FRES    "
            if ((h[1] & 0xffff) == 0xfeff && p - f < h[5]) return f;
        }
    }
    return 0;
}
// The material's textures that aren't there: in its file (left out, or not loaded yet) or only in the object that draws it. The
// game's own drawing of the malice takes them without a look (#1762: a read at 0x1c, with no room left in the texture pool).
static void fatal_material(uint64_t mat, uint64_t obj) {
    uint8_t n = 0;
    uint64_t in_file = 0, names = 0, in_obj = 0;
    if (!control_mem_peek(mat + 0xa9, &n, sizeof n) || !control_mem_peek(mat + 0x30, &in_file, sizeof in_file) ||
        !control_mem_peek(mat + 0x38, &names, sizeof names)) return;
    if (obj && !control_mem_peek(obj + 0x50, &in_obj, sizeof in_obj)) in_obj = 0;
    for (int i = 0; i < n; i++) {
        uint64_t name, f = 1, o = 1;
        char tex[128];
        if (!control_mem_peek(names + 8 * (uint64_t)i, &name, sizeof name) || !peek_name(name, tex, sizeof tex)) continue;
        if (!control_mem_peek(in_file + 8 * (uint64_t)i, &f, sizeof f)) f = 1;
        if (in_obj && !control_mem_peek(in_obj + 8 * (uint64_t)i, &o, sizeof o)) o = 1;
        if (!f || !o) fprintf(stderr, "    without its texture %d, %s (%s)\n", i, tex, f ? "in the object only" : o ? "in the file only" : "in both");
    }
}
// Which model the crash was handling: a register, or the first word of the object it holds, that points into a model file.
static void fatal_models(const Cpu *c) {
    uint64_t seen[31];
    int nseen = 0;
    for (int i = 0; i < 31; i++) {
        uint64_t p = c->x[i], w = 0;
        if ((p & 7) || p < HEAP_BASE || !control_mem_peek(p, &w, sizeof w)) continue;
        for (int k = 0; k < 2; k++) {
            uint64_t a = k ? w : p, name;
            uint32_t magic;
            if ((a & 7) || a < HEAP_BASE || !control_mem_peek(a, &magic, sizeof magic)) continue;
            // (a section of a model file: FMDL, FMAT, FSHP, FSKL, FMAA...; its name's address at +0x10)
            if ((magic & 0xffff) != 0x4d46 && (magic & 0xffff) != 0x5346) continue;  // "FM", "FS"
            char part[128], file[128];
            if (!control_mem_peek(a + 0x10, &name, sizeof name) || !peek_name(name, part, sizeof part)) continue;
            bool dup = false;
            for (int j = 0; j < nseen; j++) dup |= seen[j] == a;
            if (dup) continue;
            seen[nseen++] = a;
            uint64_t f = model_file_of(a);
            uint32_t at;
            if (!f || !control_mem_peek(f + 0x10, &at, sizeof at) || at < 2 || !peek_name(f + at - 2, file, sizeof file)) snprintf(file, sizeof file, "?");
            fprintf(stderr, "  x%d: %.4s %s of the model file %s\n", i, (const char *)&magic, part, file);
            if (magic == 0x54414d46) fatal_material(a, k ? p : 0);  // "FMAT"
            break;
        }
    }
}

static void fatal_trace(void) __attribute__((noreturn));
static void fatal_trace(void) {
    fprintf(stderr, "host backtrace (guest functions are f_<addr>):\n");
    plat_print_backtrace();
    if (rt_crash_note) rt_crash_note();
    if (rt_setup_crash_note) rt_setup_crash_note();
    if (rt_pipe_crash_note) rt_pipe_crash_note();
    Cpu *c = kernel_current_cpu();
    if (c) {
        fprintf(stderr, "guest: sp=%llx lr=%llx\n", c->sp, c->x[30]);
        for (int i = 0; i < 31; i += 4)
            fprintf(stderr, "  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i, c->x[i], i + 1,
                    c->x[i + 1], i + 2, c->x[i + 2], i + 3, c->x[i + 3]);
        // Who called: the frame records ([fp] the caller's fp, [fp + 8] its return address). And what the registers
        // point at: an object's first word inside the game's modules is its vtable, which names its class. (A crash
        // writing 0x8 after the game's allocator returned NULL, #363, showed only lr.)
        // (whole lines, so that what other threads log meanwhile doesn't land inside them)
        char line[512];
        int len = snprintf(line, sizeof line, "guest frames:");
        uint64_t fp = c->x[29];
        for (int i = 0; i < 16 && fp; i++) {
            uint64_t rec[2];
            if ((fp & 7) || !control_mem_peek(fp, rec, sizeof rec)) break;
            len += snprintf(line + len, sizeof line - (size_t)len, " %llx", (unsigned long long)rec[1]);
            if (rec[0] <= fp) break;
            fp = rec[0];
        }
        fprintf(stderr, "%s\n", line);
        for (int i = 0; i < 31; i++) {
            uint64_t w;
            if ((c->x[i] & 7) || !control_mem_peek(c->x[i], &w, sizeof w) || w < MAIN_BASE || w >= MAIN_BASE + 0x4000000)
                continue;
            fprintf(stderr, "  x%d -> %llx\n", i, (unsigned long long)w);
        }
        // The objects the callee-saved registers hold, 0x80 bytes each from their address: a pointer read from one of
        // them can be garbage (#1805: 0xbfe8c244 in an effect holder, a float where its effect pointer was), and
        // whether the rest of the object is whole or another object's memory tells a stray write from a stale object.
        for (int i = 19; i < 29; i++) {
            uint64_t p = c->x[i], w[16];
            bool seen = false;
            for (int j = 19; j < i; j++) seen |= c->x[j] == p;
            if (seen || (p & 7) || p < HEAP_BASE || !control_mem_peek(p, w, sizeof w)) continue;
            len = snprintf(line, sizeof line, "  [x%d]", i);
            for (int k = 0; k < 16; k++)
                len += snprintf(line + len, sizeof line - (size_t)len, "%s%llx", k == 8 ? "\n       " : " ", (unsigned long long)w[k]);
            fprintf(stderr, "%s\n", line);
        }
        fatal_models(c);
    }
    extern int fs_recent_files(const char **out, int max);  // runtime/services/fs.c
    const char *files[8];
    int nfiles = fs_recent_files(files, 8);
    if (nfiles) fprintf(stderr, "last RomFS files read (newest last):\n");
    for (int i = 0; i < nfiles; i++) fprintf(stderr, "  %s\n", files[i]);
    extern const char *fs_damaged_note(void);  // runtime/services/fs.c (a known bad dump's file read just before)
    const char *damaged = fs_damaged_note();
    if (damaged) fprintf(stderr, "FATAL: %s\n", damaged);  // (the line plat_fatal_notice shows)
    { extern void gfc_recent_report(void); gfc_recent_report(); }
    if (rt_crash_memory_note) rt_crash_memory_note();
    for (unsigned i = 0; i < 8; i++) late_fault_line(i);
    plat_fatal_notice();
    // our crash handler also catches SIGABRT: without this abort() re-entered it forever (a 5 GB log)
    signal(SIGABRT, SIG_DFL);
    abort();
}

void rt_fatal_trace(void) {
    fatal_claim();
    fatal_trace();
}

void rt_fatal(const char *fmt, ...) {
    fatal_claim();
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fatal_trace();
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    FATAL("brk #%u at %llx\n", imm, pc);
}

// ---- crash reporting

// Debug data watchpoint: the page is protected; accesses in [lo, hi) are attributed to the host
// function (f_<guest addr>) doing them, then the page is reopened until the next re-arm.
uint64_t g_watch_lo, g_watch_hi;
int g_fault_is_write;
static uint64_t watch_page;
static uint64_t retired_pages[8];  // pages watched before a retarget: the protect thread may still close one
// SAVAGEWIND_WATCH_STEP=1 (Windows): the page closes again right after each access (single-step) instead of on
// the 100 us timer below, so every access in the range is seen.
static int watch_step = -1;
static bool watch_stepping(void) {
    if (watch_step < 0) watch_step = getenv("SAVAGEWIND_WATCH_STEP") != NULL;
    return watch_step;
}
// A second range, the node SAVAGEWIND_WATCH_FOLLOW moves to (its own page; the first range stays watched too).
static uint64_t node_lo, node_hi, node_page;

uint64_t rt_watch_step_page(uint64_t fa) {
    uint64_t page = fa & ~(PLAT_PAGE - 1);
    return watch_stepping() && (page == watch_page || page == node_page) ? page : 0;
}

bool rt_watch_in_range(uint64_t fa) { return (fa >= g_watch_lo && fa < g_watch_hi) || (fa >= node_lo && fa < node_hi); }

// SAVAGEWIND_WATCH_FOLLOW=<off>[:<len>] (hex, with WATCH_STEP): each time a write stores a pointer at watch_lo + off
// (a list head's next), the second range moves to [pointer, pointer + len) (default 0x20: a block header), so the
// writes to the newest node are caught. Returns that node's page to close now, or 0.
uint64_t rt_watch_after_write(uint64_t addr, uint64_t value) {
    static int follow = -1;
    static uint64_t off, len;
    if (follow < 0) {
        const char *e = getenv("SAVAGEWIND_WATCH_FOLLOW");
        follow = e != NULL;
        if (e) { off = strtoull(e, (char **)&e, 16); len = *e == ':' ? strtoull(e + 1, NULL, 16) : 0x20; }
    }
    if (!follow || addr != g_watch_lo + off || !value || (value & 7) || (value >= g_watch_lo && value < g_watch_hi))
        return 0;
    uint64_t old = node_page;
    node_lo = value;
    node_hi = value + len;
    node_page = value & ~(PLAT_PAGE - 1);
    if (old && old != node_page && old != watch_page) {
        static int nretired_nodes;  // (another thread's single-step may close it again: rt_fault_watch reopens it)
        retired_pages[nretired_nodes++ & 7] = old;
        plat_protect(old, PLAT_PAGE, PLAT_PROT_RW);
    }
    fprintf(stderr, "[watch] node %llx+%llx\n", (unsigned long long)value, (unsigned long long)len);
    return node_page;
}

static void *watch_thread(void *a) {
    (void)a;
    int r = plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE);
    fprintf(stderr, "[watch] page %llx protect -> %d\n", (unsigned long long)watch_page, r);
    if (watch_stepping()) return NULL;
    for (;;) { plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE); usleep(100); }
    return NULL;
}
void watch_arm(void) {
    if (!g_watch_lo || watch_page) return;
    watch_page = g_watch_lo & ~(PLAT_PAGE - 1);
    pthread_t t;
    pthread_create(&t, NULL, watch_thread, NULL);
}

// Points the watchpoint at [lo, hi) (runtime/kernel.c SAVAGEWIND_WATCH_TRAP follows a list node with it).
void watch_retarget(uint64_t lo, uint64_t hi) {
    uint64_t old = watch_page;
    g_watch_lo = lo;
    g_watch_hi = hi;
    fprintf(stderr, "[watch] trap now on %llx+%llx\n", (unsigned long long)lo, (unsigned long long)(hi - lo));
    if (!old) { watch_arm(); return; }
    static int nretired;
    retired_pages[nretired++ & 7] = old;
    watch_page = lo & ~(PLAT_PAGE - 1);
    if (watch_page != old) plat_protect(old, PLAT_PAGE, PLAT_PROT_RW);
}

bool rt_fault_watch(uint64_t fa, uint64_t pc) {
    uint64_t page = fa & ~(PLAT_PAGE - 1);
    bool retired = false;
    for (int i = 0; i < 8; i++) retired |= retired_pages[i] && retired_pages[i] == page;
    if (retired && page != watch_page && page != node_page) {
        plat_protect(page, PLAT_PAGE, PLAT_PROT_RW);
        return true;
    }
    bool on_node_page = node_page && page == node_page;
    if (!on_node_page && (!watch_page || fa < watch_page || fa >= watch_page + PLAT_PAGE)) return false;
    static int log_writes = -1;  // SAVAGEWIND_WATCH_WRITES=<n>: every write (not one line per pc), up to n lines
    if (log_writes < 0) log_writes = getenv("SAVAGEWIND_WATCH_WRITES") ? atoi(getenv("SAVAGEWIND_WATCH_WRITES")) : 0;
    if (log_writes && rt_watch_in_range(fa)) {
        static _Atomic int nlogged;
        if (g_fault_is_write && nlogged++ < log_writes) {
            uint64_t off = 0;
            const char *nm = host_sym(pc, &off);
            bool node = fa >= node_lo && fa < node_hi;
            if (!nm) {  // our own executable: its offset from rt_fault_watch maps to a function with nm/addr2line
                nm = "savagewind";
                off = pc - (uint64_t)(uintptr_t)&rt_fault_watch;
            }
            fprintf(stderr, "[watch] %.6f write %s+%#llx by %s%s%llx (thread %x)\n", plat_now_ns() / 1e9,
                    node ? "node" : "head", (unsigned long long)(fa - (node ? node_lo : g_watch_lo)), nm,
                    !strcmp(nm, "savagewind") ? " rt_fault_watch+" : "+", (unsigned long long)off,
                    kernel_current_thread_handle());
            extern void kernel_log_guest_chain(void);
            kernel_log_guest_chain();
        }
    } else if (fa >= g_watch_lo && fa < g_watch_hi) {
        static uint64_t seen[256];  // one line per host pc (the module offset maps to f_<addr> with nm)
        static int nseen;
        uint64_t off = 0;
        const char *nm = host_sym(pc, &off);
        if (!nm) nm = "?";
        bool found = false;
        for (int i = 0; i < nseen; i++) found |= seen[i] == pc;
        if (!found && nseen < 256) {
            seen[nseen++] = pc;
            fprintf(stderr, "[watch] +%#llx of %llx by %s+%llx\n", (unsigned long long)(fa - g_watch_lo),
                    (unsigned long long)g_watch_lo, nm, (unsigned long long)off);
            extern void kernel_log_guest_chain(void);
            kernel_log_guest_chain();  // (the guest calls that led there: lr and frame records)
        }
    }
    plat_protect(page, PLAT_PAGE, PLAT_PROT_RW);
    return true;
}

void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    fatal_claim();
    uint64_t po = 0, lo = 0;
    const char *ps = host_sym(pc, &po), *ls = host_sym(lr, &lo);
    fprintf(stderr, "\n*** %s accessing %#llx\n    host pc %llx (%s+%llx)\n    host lr %llx (%s)\n", what,
            (unsigned long long)fa, (unsigned long long)pc, ps ? ps : "?", (unsigned long long)po,
            (unsigned long long)lr, ls ? ls : "?");
    fatal_trace();
}

void crash_handler_install(void) { plat_crash_handler_install(); }
