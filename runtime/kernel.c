// A small Horizon kernel: handles, threads, synchronization, memory, and the SVC dispatcher.
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "codemods.h"
#include "benchopt.h"
#include "hle.h"
#include "kernel.h"
#include "platform.h"
#include "prof.h"

// ------------------------------------------------------------------ results
#undef R_OK
#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELLED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_ADDRESS 0xCC01
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define WAITERS_BIT 0x40000000u

KMutex g_klock = KMUTEX_INIT;

// g_klock is taken by every syscall of every guest thread (BOTW's two job workers make thousands a second). Contended,
// a sleeping lock takes ~5-10 us to come back for a section of a microsecond or two: the game's main thread spent ~6% of
// a Kakariko frame blocked here. So ksync.c spins a little first (SAVAGEWIND_KLOCK_SPIN=<tries>, default 64; 0: none).
void klock(void) { kmutex_lock(&g_klock); }
static __thread KThread *t_cur;

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return &t_cur->obj;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    klock();
    uint32_t h = handle_alloc(o);
    kunlock();
    return h;
}

static KThread *g_threads;  // every thread of this boot (g_klock)
static KThread *thread_unlink_if_dead(KThread *t);
static void thread_free(KThread *t, bool join);

// Closes a handle (g_klock held). A finished thread nothing refers to any more is returned, unlinked: the caller frees
// it (thread_free) once it has let go of g_klock.
static KThread *handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return NULL;
    handles[h - 0x100] = NULL;
    o->refs--;
    if (o->type == KOBJ_THREAD && o->refs == 0) return thread_unlink_if_dead((KThread *)o);
    return NULL;
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;

static void wake(KThread *t) { kcond_signal(&t->cond); }

void kernel_signal(KObject *o) {
    // caller holds g_klock
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time

uint64_t rt_ticks(void) {
    // 19.2 MHz system tick
    uint64_t ns = plat_now_ns();
    static double scale = -1;
    if (scale < 0) scale = getenv("SAVAGEWIND_TICK_SCALE") ? atof(getenv("SAVAGEWIND_TICK_SCALE")) : 1.0;
    if (scale != 1.0) ns = (uint64_t)(ns * scale);
    return (uint64_t)((__uint128_t)ns * 192 / 10000);
}

static void deadline(struct timespec *ts, int64_t timeout_ns) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ns / 1000000000;
    ts->tv_nsec += timeout_ns % 1000000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

// Sleep on the current thread's condition. Returns false on timeout. Caller holds g_klock.
static KCond g_nothread_cond = KCOND_INIT;
// ------------------------------------------------------------------ cores
// Horizon runs a thread only on the core its affinity mask allows, and two threads of one core never run at the same
// time: the highest priority runnable thread runs, and equal priorities take turns when one yields or blocks. Games
// rely on that: BOTW 1.8.2 shares a sead heap without a lock between threads pinned to one core, and its free list
// broke when those threads ran in parallel here. So each of the four cores is a token a guest thread must hold to
// run guest code. It is let go while the thread blocks or sleeps and handed to the best waiter (lowest priority
// number, then first come); a thread that sees a better one waiting for its core at a syscall gives it up.
// Generated code has no preemption points of its own, so a long stretch without syscalls keeps the core.
// SAVAGEWIND_CORES=0 lets every thread run at once, as before.
// A waiter sleeps on its own condition (KThread.core_cv) and a release wakes only the one that gets the core next; one
// that isn't on the waiting list (more than 64), or that waited while the core_wake_one switch was off, sleeps on the
// core's cv, which every release wakes (nshared: how many do).
typedef struct {
    KMutex m;
    KCond cv;
    KThread *owner;
    KThread *waiting[64];
    int nwaiting;
    int nshared;
    uint64_t next_ticket;
} Core;
static Core g_cores[4] = {
    {KMUTEX_INIT, KCOND_INIT, NULL, {0}, 0, 0, 0},
    {KMUTEX_INIT, KCOND_INIT, NULL, {0}, 0, 0, 0},
    {KMUTEX_INIT, KCOND_INIT, NULL, {0}, 0, 0, 0},
    {KMUTEX_INIT, KCOND_INIT, NULL, {0}, 0, 0, 0},
};
static int g_cores_on = -1;
// The best (lowest) priority among the threads waiting for each core, INT_MAX with none: what dispatch.c checks at every
// indirect call (kernel_preempt). SAVAGEWIND_NO_PREEMPT=1: kept at INT_MAX (preemption at syscalls only, as before).
// One cache line per core, written only when it changes: every indirect call of every guest thread reads its core's
// entry, and one shared line rewritten at each core hand-over missed in their caches.
CoreBestWait g_core_best_wait[4] = {{INT_MAX}, {INT_MAX}, {INT_MAX}, {INT_MAX}};
static int g_no_preempt = -1;
static bool no_preempt(void) {
    if (g_no_preempt < 0) g_no_preempt = getenv("SAVAGEWIND_NO_PREEMPT") != NULL;
    return g_no_preempt;
}
static void core_best_update(Core *k) {  // (k->m held)
    bool off = no_preempt();
    int best = INT_MAX;
    for (int i = 0; i < k->nwaiting && !off; i++)
        if (k->waiting[i]->prio < best) best = k->waiting[i]->prio;
    if (__atomic_load_n(&g_core_best_wait[k - g_cores].v, __ATOMIC_RELAXED) != best)
        __atomic_store_n(&g_core_best_wait[k - g_cores].v, best, __ATOMIC_RELAXED);
    if (k->owner) k->owner->cpu.preempt = best < k->owner->prio;  // (what generated loops check: tools/gen.py jump)
}

static bool cores_on(void) {
    if (g_cores_on < 0) g_cores_on = !(getenv("SAVAGEWIND_CORES") && !strcmp(getenv("SAVAGEWIND_CORES"), "0"));
    return g_cores_on;
}

// Whether o goes before t for a core: a better priority, then first come.
static bool core_before(const KThread *o, const KThread *t) {
    return o->prio < t->prio || (o->prio == t->prio && o->core_ticket < t->core_ticket);
}

// Whether t is the waiter that gets the core next. Caller holds k->m.
static bool core_next(Core *k, KThread *t) {
    for (int i = 0; i < k->nwaiting; i++) {
        KThread *o = k->waiting[i];
        if (o != t && core_before(o, t)) return false;
    }
    return true;
}

// The core is free (or its waiters' order changed): wake the waiter that gets it next, or every waiter (all: a reboot).
// Those on the core's shared cv are all woken, as before. Caller holds k->m.
static void core_wake(Core *k, bool all) {
    if (k->nshared) kcond_broadcast(&k->cv);
    KThread *next = NULL;
    for (int i = 0; i < k->nwaiting; i++) {
        KThread *o = k->waiting[i];
        if (all && o->core_cv_own) kcond_signal(&o->core_cv);
        if (!next || core_before(o, next)) next = o;
    }
    if (!all && next && next->core_cv_own) kcond_signal(&next->core_cv);
}

// Where the game's threads spend a frame, for the log's [perf] and [hitch] lines (kernel_frame_split): each thread's
// waits for its core, and for the thread that presents (kernel_frame_thread) how long it waited for its core and how
// late its frame rate's waits ended. With each thread's exact processor time they tell a frame the game's code made
// slow from one where its threads were kept waiting, by this scheduler or by the system (#1803: 7 ms a frame and
// 40-90 ms hitches that nothing in the log accounted for). The clock is read only by a thread that has to wait.
static _Atomic uint64_t g_pt_core_wait_ns, g_pt_sleep_late_ns, g_pt_sleep_late_max_ns;
static KThread *_Atomic g_frame_thread;
#define IS_PT(t) ((t) == atomic_load_explicit(&g_frame_thread, memory_order_relaxed))
#define NS_ADD(v, x) atomic_fetch_add_explicit(&(v), (x), memory_order_relaxed)

static void core_acquire_(KThread *t);
static void core_acquire(KThread *t) {
    if (!t || !cores_on() || t->core_held >= 0 || t->off_cores) return;
    core_acquire_(t);
}
static void core_acquire_(KThread *t) {
    static int one_core = -1;  // (debug) SAVAGEWIND_ONE_CORE=1: every thread on core 0, one guest thread at a time
    if (one_core < 0) one_core = getenv("SAVAGEWIND_ONE_CORE") != NULL;
    int idx = one_core ? 0 : t->core & 3;
    Core *k = &g_cores[idx];
    kmutex_lock(&k->m);
    t->core_ticket = k->next_ticket++;
    bool one = OPT_ON(CORE_WAKE_ONE);
    if (one && !k->owner && !k->nwaiting) {  // (free, nobody waiting: taken without going on the list)
        k->owner = t;
        t->core_held = idx;
        t->cpu.preempt = 0;  // (nobody waiting)
        kmutex_unlock(&k->m);
        return;
    }
    bool listed = k->nwaiting < 64;
    if (listed) k->waiting[k->nwaiting++] = t;
    core_best_update(k);
    t->core_waiting = idx;
    uint64_t w0 = k->owner || !core_next(k, t) ? plat_now_ns() : 0;  // (only a thread that has to wait reads the clock)
    while ((k->owner || !core_next(k, t)) && !g_rt_unwind) {
        if (one && listed) {
            t->core_cv_own = true;
            kcond_wait(&t->core_cv, &k->m);
        } else {
            k->nshared++;
            kcond_wait(&k->cv, &k->m);
            k->nshared--;
        }
        t->core_cv_own = false;
        one = OPT_ON(CORE_WAKE_ONE);
    }
    t->core_waiting = -1;
    if (w0) {
        uint64_t dt = plat_now_ns() - w0;
        __atomic_fetch_add(&t->core_wait_ns, dt, __ATOMIC_RELAXED);
        if (IS_PT(t)) NS_ADD(g_pt_core_wait_ns, dt);
    }
    for (int i = 0; i < k->nwaiting; i++)
        if (k->waiting[i] == t) { k->waiting[i] = k->waiting[--k->nwaiting]; break; }
    if (!k->owner) k->owner = t;  // (during a reboot the core may stay with another thread: run anyway)
    core_best_update(k);
    t->core_held = k->owner == t ? idx : -1;
    kmutex_unlock(&k->m);
}

static void core_release(KThread *t) {
    if (!t || t->core_held < 0) return;
    Core *k = &g_cores[t->core_held];
    kmutex_lock(&k->m);
    if (k->owner == t) k->owner = NULL;
    t->core_held = -1;
    t->cpu.preempt = 0;
    core_wake(k, false);
    kmutex_unlock(&k->m);
}

// A thread that does a coprocessor's work runs beside the four cores, as on the console: the in-process audio
// renderer (runtime/services/audio.c) is the audio DSP's. Waiting for a core token behind the game's threads, it
// fell tens of milliseconds behind and the sound broke up.
void kernel_thread_off_cores(void) {
    KThread *t = t_cur;
    if (!t) return;
    core_release(t);
    t->off_cores = true;
}

// Host code running on a guest thread (an HLE call) waits until t without holding the thread's core, in slices of
// at most 50 ms so a reboot doesn't wait it out (as svcSleepThread).
void kernel_sleep_until_ns(uint64_t t) {
    KThread *me = t_cur;
    core_release(me);
    for (uint64_t now; !g_rt_unwind && (now = plat_now_ns()) < t;)
        plat_sleep_until_ns(t - now < 50000000 ? t : now + 50000000);
    if (me && IS_PT(me)) {
        uint64_t now = plat_now_ns(), late = now > t ? now - t : 0;
        NS_ADD(g_pt_sleep_late_ns, late);
        if (late > atomic_load_explicit(&g_pt_sleep_late_max_ns, memory_order_relaxed)) atomic_store(&g_pt_sleep_late_max_ns, late);
    }
    core_acquire(me);
}

// The GPU backend's work on a guest thread (runtime/nvn/objects.c: submits, presents, GPU waits). On the console that
// work is the GPU's: the thread that submits returns at once, and one that waits for the GPU gives its core up. Here
// it is host code on the submitting thread, ~10 ms a frame in the open world plus shader compiles: holding the core,
// it kept the game's other threads of that core waiting. It reads guest memory the GPU would read anyway.
static __thread int host_work_depth;
void kernel_host_work_begin(void) {
    if (host_work_depth++ == 0) core_release(t_cur);
}
void kernel_host_work_end(void) {
    if (--host_work_depth == 0) core_acquire(t_cur);
}

// The calling thread presents the game's frames (nvn/objects.c present_pace, at each present)
void kernel_frame_thread(void) {
    if (t_cur && !IS_PT(t_cur)) atomic_store(&g_frame_thread, t_cur);
}

// "processor time 9.10 ms (the busiest: thread 1c 5.20 and 0.31 waiting for its core, ...), 1.42 waiting for cores;
// the presenting thread 0.00 waiting for its core, its frame rate's waits 0.17 late (2.1 at most)": per frame, since the
// caller's last call (st). A thread made since then counts whole; one under a handle an older thread had is left out once.
void kernel_frame_split(KFrameSplit *st, double frames, char *out, size_t size) {
    static KFrameSplit now;  // (callers: the present, one thread)
    uint64_t dc[160], dw[160], cpu_all = 0, wait_all = 0;
    now.n = 0;
    klock();
    for (KThread *t = g_threads; t && now.n < 160; t = t->anext)
        if (t->started && !t->finished) {
            now.handle[now.n] = t->handle, now.cpu[now.n] = plat_thread_cpu_ns(t->host);
            now.wait[now.n++] = __atomic_load_n(&t->core_wait_ns, __ATOMIC_RELAXED);
        }
    kunlock();
    now.pres[0] = atomic_load_explicit(&g_pt_core_wait_ns, memory_order_relaxed);
    now.pres[1] = atomic_load_explicit(&g_pt_sleep_late_ns, memory_order_relaxed);
    now.pres[2] = atomic_exchange(&g_pt_sleep_late_max_ns, 0);
    int top[3] = {-1, -1, -1};
    for (int i = 0; i < now.n; i++) {
        uint64_t c0 = 0, w0 = 0;
        for (int j = 0; j < st->n; j++)
            if (st->handle[j] == now.handle[i]) { c0 = st->cpu[j], w0 = st->wait[j]; break; }
        bool same = now.cpu[i] >= c0 && now.wait[i] >= w0;  // (false: a new thread under an old thread's handle)
        dc[i] = same ? now.cpu[i] - c0 : 0;
        dw[i] = same ? now.wait[i] - w0 : 0;
        cpu_all += dc[i], wait_all += dw[i];
        for (int k = 0, at = i; k < 3; k++)
            if (top[k] < 0 || dc[at] > dc[top[k]]) { int o = top[k]; top[k] = at; if ((at = o) < 0) break; }
    }
    if (frames < 1) frames = 1;
    double per = 1e6 * frames;
    int n = snprintf(out, size, "processor time %.2f ms (the busiest:", (double)cpu_all / per);
    for (int k = 0; k < 3 && top[k] >= 0 && n > 0 && (size_t)n < size; k++)
        n += snprintf(out + n, size - (size_t)n, "%s thread %x %.2f and %.2f waiting for its core", k ? "," : "",
                      now.handle[top[k]], (double)dc[top[k]] / per, (double)dw[top[k]] / per);
    if (n > 0 && (size_t)n < size)
        snprintf(out + n, size - (size_t)n, "), %.2f waiting for cores; the presenting thread %.2f waiting for its core, its "
                 "frame rate's waits %.2f late (%.1f at most)", (double)wait_all / per,
                 (double)(now.pres[0] - st->pres[0]) / per, (double)(now.pres[1] - st->pres[1]) / per, (double)now.pres[2] / 1e6);
    *st = now;
}

// At a syscall: give the core to a better thread waiting for it, if there is one.
static void core_preempt_point(KThread *t) {
    if (!t || t->core_held < 0) return;
    Core *k = &g_cores[t->core_held];
    if (!__atomic_load_n(&k->nwaiting, __ATOMIC_RELAXED)) return;
    kmutex_lock(&k->m);
    bool better = false;
    for (int i = 0; i < k->nwaiting; i++)
        if (k->waiting[i]->prio < t->prio) better = true;
    kmutex_unlock(&k->m);
    if (better) { core_release(t); core_acquire(t); }
}

// Horizon runs a better (lower priority number) thread the moment it can run, taking the core from a worse one.
// Generated code has no preemption points of its own, so the core went over only at the holder's next syscall: in
// BOTW's open world a prio-48 job thread ran ~5 ms of guest code without one once a second, while a prio-44 worker of
// the same core, which the main thread was waiting for, waited for the core (a ~10 ms longer frame every second).
// dispatch.c calls this at every indirect call (a safe point: the guest state is all in Cpu).
void kernel_preempt(KThread *t) {
    if (t->core_held < 0 || __atomic_load_n(&g_core_best_wait[t->core_held].v, __ATOMIC_RELAXED) >= t->prio) return;
    core_release(t);
    core_acquire(t);
}

// The same at a loop's back edge in generated code (tools/gen.py jump), which checks c->preempt. The flag is put right
// again here, so one left set by a priority change doesn't bring every pass of the loop here.
void rt_loop_preempt(Cpu *c) {
    KThread *t = c->thread;
    if (!t || t->core_held < 0) { c->preempt = 0; return; }
    kernel_preempt(t);
    c->preempt = t->core_held >= 0 && __atomic_load_n(&g_core_best_wait[t->core_held].v, __ATOMIC_RELAXED) < t->prio;
}

// svcSleepThread with a time: a function of its own (not inlined) so the profiler's sampler sees a sleeping thread as
// waiting by its stack (tools/swprof.py WAIT_FUNCS), even a sleep that began before the capture did.
static __attribute__((noinline)) void guest_sleep(uint64_t ns) {
    SW_ZONE("guest sleep");
    for (uint64_t end = plat_now_ns() + ns, now; !g_rt_unwind && (now = plat_now_ns()) < end;)
        plat_wait_until_ns(end - now < 50000000 ? end : now + 50000000);  // (not nanosleep: see plat_wait_until_ns)
}

// Whether a thread of priority prio or a better one waits for core k (the yield of a thread of priority prio hands
// the core to such a one only).
static bool core_wanted(int core, int prio) {
    if (!no_preempt()) return __atomic_load_n(&g_core_best_wait[core].v, __ATOMIC_RELAXED) <= prio;
    Core *k = &g_cores[core];
    kmutex_lock(&k->m);
    bool r = false;
    for (int i = 0; i < k->nwaiting && !r; i++) r = k->waiting[i]->prio <= prio;
    kmutex_unlock(&k->m);
    return r;
}

// svcSleepThread(0), (-1) and (-2): let the threads of the same priority waiting for this core go first. All three
// are the same here: a thread runs on the one core its affinity names (no migration), and on the console none of the
// three lets a thread of a worse priority run on the yielding thread's core.
// With nobody of the same or a better priority waiting (yield_fast), the core is kept: no release, no wake-up. A
// release woke every waiter of the core only for them to find the yielding thread back on it; the game's background
// threads of core 2 (151 and 154 at Kakariko, priorities 48 and 49) yield ~180,000 and ~50,000 times a second, half of
// them with a worse thread waiting, and 38% of thread 151's time went into those wake-ups.
static void core_yield(KThread *t) {
    if (!t || t->core_held < 0) { sched_yield(); return; }
    if (OPT_ON(YIELD_FAST) && !core_wanted(t->core_held, t->prio)) return;
    core_release(t);
    core_acquire(t);
}

// A poll (a wait with no time) that found nothing, before the game's first present: a waiter of the same priority gets the
// core. Until it draws, the game's main loop only looks for messages, 200,000 times a second, and never sleeps; the thread
// that loads the game has its priority and its core. It got the core only when the main loop happened to wait for a mutex:
// 0.6 s here, 35 to 120 s on some PCs (#1991). From the first present on the main loop sleeps every frame.
static void core_poll_point(KThread *t) {
    if (t && t->core_held >= 0 && !atomic_load_explicit(&g_frame_thread, memory_order_relaxed)) core_yield(t);
}

// Moves t to another core (svcSetThreadCoreMask). The running thread changes cores at once; another one picks the
// new core up the next time it acquires one.
static void core_move(KThread *t, int core) {
    if (core < 0 || core > 3 || t->core == core) return;
    if (t == t_cur && t->core_held >= 0) {
        core_release(t);
        t->core = core;
        core_acquire(t);
    } else {
        t->core = core;
    }
}

static bool kwait(int64_t timeout_ns, const struct timespec *ts) {
    KCond *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
    KThread *t = t_cur;
    bool held = t && t->core_held >= 0;
    if (held) core_release(t);  // (lock order: g_klock, then a core's m; core_acquire never runs under g_klock)
    bool r;
    if (timeout_ns < 0) {
        kcond_wait(cv, &g_klock);
        r = true;
    } else {
        r = kcond_timedwait(cv, &g_klock, ts);
    }
    if (held) {
        kunlock();
        core_acquire(t);
        klock();
    }
    return r;
}

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
static Region regions[1024];
static int nregions;
static uint64_t heap_size;
static uint64_t tls_next = TLS_BASE;
uint64_t kernel_heap_size(void) { return heap_size; }  // bytes from HEAP_BASE set by SetHeapSize

// The game's memory (game_memory_mb). The game asks SetMemoryHeapSize for 3120 MB at start (main 0x700000071c) and
// gives its root heap that less the 32 MB it keeps for malloc (0x7000c617c0); its resource heap (res::System) takes
// what the root heap has left, so a bigger heap is room for bigger resources (HD texture packs). Both sites read the
// size from here (tools/patches.py _game_heap_size). The renderer sizes its view of the heap by HEAP_MAX, so the size
// is decided once, at start, and kept across "Quit to Start Screen". The map's bigger placement lists add their own part
// (runtime/draw_distance.c rt_placement_heap_extra, #1556, from PR #1407): inside the 208 MB the heap has under its limit,
// as another limit would translate the shaders again, and kept out of what game_memory_mb adds (memory_added).
// The sizes: runtime/game_memory.h.
uint64_t g_heap_max = HEAP_MAX_CONSOLE;
static GameMemory memory = {GAME_HEAP_CONSOLE, HEAP_MAX_CONSOLE, 0, false};
static uint64_t memory_added(void) { return game_memory_added(&memory); }
static GameMemoryCard memory_card;
static bool memory_card_known;
static int memory_ram_mb, memory_free_mb, memory_mb;
static uint64_t memory_space = GUEST_HI_SAID - GUEST_LO;  // (what the game is told its address space is)

static void memory_plan(int mb, uint64_t placement) {
    memory = game_memory_plan(mb, placement);
    g_heap_max = memory.limit;
    memory_space = (memory.maximum ? GUEST_HI : GUEST_HI_SAID) - GUEST_LO;
}

static void memory_say(void) {
    if (!memory_added()) return;
    LOG("[kernel] game memory: %llu MB heap (the game's own: %llu MB), limit %llu MB\n", (unsigned long long)(memory.heap >> 20),
        (unsigned long long)(GAME_HEAP_CONSOLE >> 20), (unsigned long long)(g_heap_max >> 20));
}

GameMemoryWhy kernel_memory_maximum_why(void) {
    return game_memory_maximum_why(memory_ram_mb, memory_free_mb, memory_card_known ? &memory_card : NULL);
}

int kernel_memory_free_mb(void) { return memory_free_mb; }

// Maximum on a PC that can't have it (left in savagewind.ini from another one, or a launch option): On
static void memory_maximum_check(void) {
    GameMemoryWhy why = kernel_memory_maximum_why();
    if (!memory.maximum || why == GAME_MEMORY_FITS) return;
    static const char *const say[] = {[GAME_MEMORY_SYSTEM] = "only on Windows for now", [GAME_MEMORY_CARD] = "only with an NVIDIA card for now",
                                      [GAME_MEMORY_RAM] = "it needs 32 GB of RAM", [GAME_MEMORY_VRAM] = "it needs 8 GB of video memory",
                                      [GAME_MEMORY_DRIVER] = "this graphics driver doesn't give that much memory at once",
                                      [GAME_MEMORY_SPARSE] = "not together with Use less RAM"};
    if (why == GAME_MEMORY_FREE) {
        LOG("[kernel] More memory for HD textures: Maximum needs %d MB of memory free at the start, %d are: On instead\n",
            GAME_MEMORY_MAXIMUM_FREE_MB, memory_free_mb);
        memory_plan(GAME_MEMORY_ON_MB, memory.placement);
        return;
    }
    char vram[48] = "";
    if (memory_card_known) snprintf(vram, sizeof vram, ", %llu MB of video memory", (unsigned long long)memory_card.vram_mb);
    LOG("[kernel] More memory for HD textures: Maximum isn't for this PC (%s; %d MB of RAM%s): On instead\n", say[why], memory_ram_mb, vram);
    memory_plan(GAME_MEMORY_ON_MB, memory.placement);
}

void kernel_memory_setup(int mb, int ram_mb) {
    static bool done;
    if (done) return;
    done = true;
    extern uint64_t rt_placement_heap_extra(void);
    memory_ram_mb = ram_mb, memory_mb = mb;
#ifdef _WIN32
    memory_free_mb = (int)(plat_commit_free() >> 20);
#endif
    memory_plan(mb, rt_placement_heap_extra());
    if (mb >= GAME_MEMORY_MAXIMUM_MB && !memory.maximum) LOG("[kernel] More memory for HD textures: Maximum is only on Windows for now: On instead\n");
    memory_maximum_check();
    if (mb > 0 && !memory_added())
        LOG("[kernel] game memory: %d MB is too little to add to the game's own %llu MB: that stays\n", mb,
            (unsigned long long)(GAME_HEAP_CONSOLE >> 20));
    memory_say();
}

bool kernel_memory_changed(int mb) { return mb != memory_mb; }
bool kernel_memory_notice(int mb) { return game_memory_notice(memory_mb, mb, memory_ram_mb); }

void kernel_memory_card(const GameMemoryCard *card) {
    if (memory_card_known) return;  // (a device made again: the game has its memory)
    memory_card = *card, memory_card_known = true;
    bool was = memory.maximum;
    memory_maximum_check();
    if (was && !memory.maximum) memory_say();
}

uint64_t rt_game_heap_size(void) { return memory.heap; }

// The resource system's FixedHeap and the TexArcWork heap inside it grow by the same amount: a quarter of what
// game_memory_mb adds, at most 688 MB, the pack's own emulator patch's (TexArcWork 192 -> 880 MB; both come out of
// the root heap, so the rest is left to the resource heap). With an HD texture pack the texture archives' first try
// (TextureArchiveWork) fails less often and falls back less (Shrine of Resurrection load with the HD pack and its
// terrain: 24 failed tries instead of 41; the game's own files: 10). At most 256 MB, the game crashed on corrupted
// memory while loading models 12 to 60 minutes into every session with the pack (5 in a row); at the pack's size it
// ran 2.9 hours. The game's own sizes without the setting.
uint64_t rt_game_heap_grow(uint64_t size) {
    return size + game_memory_textures_work(&memory);
}

// The resource manager's ForResourceS (which 0) and ForResourceL (1) heaps, sized from its settings, and
// StarterPackMgr's heap inside ForResourceL (2, 225 MB), where the resident packs load: an HD Pack/TitleBG.pack (363 MB)
// does not fit. ForResourceL and StarterPackMgr grow by a sixth of what game_memory_mb adds, at most 512 MB (the
// pack's own emulator patch: ForResourceL 694 -> 1104 MB), so the rest of ForResourceL keeps its room; ForResourceS
// stays. The game's own sizes without the setting.
// "Quit to Start Screen" makes StarterPackMgr again at 20 MB (3) for Pack/Title.pack alone: the HD pack's (25 MB) did
// not load there, and the title's layout read from it crashed ("access violation: read at 0x38", #1531). It grows in
// the same proportion as the 225 MB one (64 MB at 6144 MB).
static uint64_t shrine_extra(void);
uint64_t rt_game_resource_heap(uint32_t size, int which) {
    uint64_t add = which ? game_memory_resources(&memory) : 0;
    if (which == 3) add = add * size / 0xe100000;
    add &= ~0xFFFFFull;
    if (which == 1) add += shrine_extra();
    static bool logged[4];
    if (add && !logged[which]) {
        static const char *const names[4] = {"ForResourceS", "ForResourceL", "StarterPackMgr", "StarterPackMgr (title)"};
        logged[which] = true;
        LOG("[kernel] game memory: %s %u MB -> %llu MB\n", names[which], size >> 20,
            (unsigned long long)((size + add) >> 20));
    }
    return size + add > 0xFFFFFFFFull ? 0xFFFFFFFFull : size + add;
}

// The GPU memory pool the models' textures load into (500 MB, made at boot): with an HD texture pack models whose
// textures don't fit are left out. It takes two thirds of what game_memory_mb adds, at most 2 GB (the pack's own
// emulator patch: about 2.5 GB at 6 GB). The game's own size without the setting.
// The pool stays at the pack's own patch's size at most, 2032 MB, and at 3500 MB with Maximum.
// With another number in savagewind.ini it is what fits beside the rest of the game, where that is less.
// SAVAGEWIND_TEXTURE_POOL_UNCAPPED=1 with On: as much more as fits beside the rest of the game (about 2.2 GB; all of the
// 2.5 GB it asks for was a crash as the world loaded, #1762).
uint64_t rt_game_texture_pool(uint64_t size) {
    bool uncapped = getenv("SAVAGEWIND_TEXTURE_POOL_UNCAPPED") != NULL;
    uint64_t asked, total = game_memory_pool(&memory, size, uncapped, shrine_extra(), &asked);
    if (total != size) {
        static bool logged;
        if (!logged) LOG("[kernel] game memory: texture pool %llu MB -> %llu MB\n", (unsigned long long)(size >> 20),
                         (unsigned long long)(total >> 20));
        if (!logged && asked != total)
            LOG("[kernel] game memory: the texture pool%s would be %llu MB, %llu MB fit beside the rest of the game\n",
                uncapped ? " with SAVAGEWIND_TEXTURE_POOL_UNCAPPED" : "", (unsigned long long)(asked >> 20), (unsigned long long)(total >> 20));
        logged = true;
    }
    return total;
}
// Shrines and Divine Beasts: DungeonPackMgr reads their Pack/Dungeon*.pack / Remains*.pack into the 30 MB buffer of a
// texture streamer that has no use for it in there. The game's own are 24 MB at most. A mod's that did not fit was never
// read, and the loading screen stayed forever (SWMMPlus #16: an HD pack's shrines at about 60 MB; its Divine Beasts go
// up to 47). The buffer is made at start, from ForResourceL: with such a pack both grow by what the biggest one lacks.
// It must be the game's own memory: a heap anywhere else is not found by the resources in it, and nothing loads.
#define GAME_SHRINE_BUFFER 0x1E00000ull
static uint64_t shrine_extra(void) {
    if (memory.heap <= GAME_HEAP_CONSOLE) return 0;  // (no room without game_memory_mb)
    static uint64_t extra;
    static bool done;
    if (done) return extra;
    done = true;
    uint64_t need = (fs_shrine_pack_max() + 0x200000 + 0xFFFFF) & ~0xFFFFFull;  // (the heap's own blocks, the pack's alignment)
    if (need > 0x10000000ull) need = 0x10000000ull;
    if (need > GAME_SHRINE_BUFFER) {
        extra = need - GAME_SHRINE_BUFFER;
        LOG("[kernel] game memory: shrine packs %llu MB -> %llu MB\n", GAME_SHRINE_BUFFER >> 20, (unsigned long long)(need >> 20));
    }
    return extra;
}
uint64_t rt_game_shrine_room(uint64_t size) { return size + shrine_extra(); }

// The smaller heaps the HD texture pack's own emulator patch also enlarges (UiHeap, HavokMainHeap, PhysicsSystem,
// PhysicsTempDefault / Low, GameDataWork, GameDataHeap, SaveAreaHeap: tools/patches.py _game_heap_pick): the pack's
// sizes with game_memory_mb, the game's own without it.
uint64_t rt_game_heap_pick(uint64_t size, uint64_t more) { return memory_added() ? more : size; }

// FixedHeap itself (rt_game_heap_grow's growth goes to TexArcWork, which it makes inside itself) also makes room for
// GameDataWork's bigger size there (4 -> 12 MB): without it the next heap made in FixedHeap fails at start. It has the
// rest of the pack's room too (its patch: FixedHeap 374 -> 1104 MB, 42 MB more than TexArcWork's growth).
uint64_t rt_game_fixed_heap(uint64_t size) {
    return rt_game_heap_grow(size) + rt_game_heap_pick(0, GAME_MEMORY_FIXED_MORE);
}

// Writable guest data regions (heap, mapped/physical memory, module .data): for debug/runtime memory scans.
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max) {
    int n = 0;
    for (int i = 0; i < nregions && n < max; i++)
        if ((regions[i].perm & 2) && regions[i].type != 0xB && regions[i].type != 0xC) {
            addr[n] = regions[i].addr; size[n] = regions[i].size; n++;
        }
    return n;
}

static void region_add_impl(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm, bool commit) {
    if (nregions == 1024) FATAL("too many regions\n");
    if (commit) plat_commit(addr, size);  // back it before the OS writes there (Windows: file reads into the region)
    int i = nregions++;
    while (i > 0 && regions[i - 1].addr > addr) { regions[i] = regions[i - 1]; i--; }
    regions[i] = (Region){addr, size, type, perm};
}

static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) {
    region_add_impl(addr, size, type, perm, true);
}

static bool region_remove(uint64_t addr) {  // (false: no region starts there)
    for (int i = 0; i < nregions; i++) {
        if (regions[i].addr == addr) {
            memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof(Region));
            nregions--;
            return true;
        }
    }
    return false;
}

static void query_memory(uint64_t addr, uint64_t out) {
    uint64_t prev_end = 0;
    uint64_t info[5] = {0};  // addr, size, type|attr<<32, perm|ipc<<32, device|pad<<32
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            info[0] = r->addr;
            info[1] = r->size;
            info[2] = r->type;
            info[3] = r->perm;
            memcpy((void *)out, info, 0x28);
            return;
        }
        if (addr < r->addr) {
            info[0] = prev_end;
            info[1] = r->addr - prev_end;
            memcpy((void *)out, info, 0x28);
            return;
        }
        prev_end = r->addr + r->size;
    }
    info[0] = prev_end;
    info[1] = (1ull << 39) - prev_end;
    if (addr >= 1ull << 39) {  // past the address space: what is left of 64 bits, so that a walk wraps around to 0
        info[0] = 1ull << 39;
        info[1] = 0 - (1ull << 39);
        info[2] = 0x10;
    }
    memcpy((void *)out, info, 0x28);
}

// The same for the code at pc: a code mod for an earlier version of the game sees that one's main module, an empty one
// between rtld and the game's, instead of the game's own (runtime/codemods.c)
static void query_memory_from(uint64_t pc, uint64_t addr, uint64_t out) {
    uint64_t at, size;
    if (!codemods_old_main(pc, &at, &size)) { query_memory(addr, out); return; }
    const Module *m = &g_modules[0];
    uint64_t data = at + size - 0x1000, ro = data - 0x1000;
    uint64_t info[5] = {0};
    if (addr >= at && addr < ro) info[0] = at, info[1] = ro - at, info[2] = 3, info[3] = 5;
    else if (addr >= ro && addr < data) info[0] = ro, info[1] = 0x1000, info[2] = 3, info[3] = 1;
    else if (addr >= data && addr < at + size) info[0] = data, info[1] = 0x1000, info[2] = 4, info[3] = 3;
    else if (addr >= at + size && addr < m->base) info[0] = at + size, info[1] = m->base - info[0];
    else if (addr >= m->base && addr < m->base + m->size) info[0] = m->base, info[1] = m->size, info[2] = 0x10;
    else { query_memory(addr, out); return; }
    memcpy((void *)out, info, 0x28);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;

// ------------------------------------------------------------------ in-place reboot
// Recompiled guest code can't be killed from outside, so a reboot (runtime/main.c) sets g_rt_unwind, wakes every
// waiting thread, and each guest thread longjmps back to thread_main at its next safe point: rt_svc (entry and
// exit), an HLE call (runtime/dispatch.c), or a kernel wait (which returns early while g_rt_unwind is set). The
// frames dropped are recompiled code (its state lives in guest memory, which is wiped next) and HLE functions;
// none of those hold a host lock across a call into the guest, so nothing stays locked. svcExitThread ends a
// thread the same way.
volatile int g_rt_unwind;
static pthread_t g_host_threads[4];  // (profiling) host threads the sampler takes too: handles 0xf000 + i
static int g_nhost_threads;
void kernel_sample_host_thread(void) {
    klock();
    if (g_nhost_threads < 4) g_host_threads[g_nhost_threads++] = pthread_self();
    kunlock();
}
int kernel_running_threads(pthread_t *host, uint32_t *handle, uint64_t *entry, int max) {
    int n = 0;
    klock();
    for (KThread *t = g_threads; t && n < max; t = t->anext)
        if (t->started && !t->finished) host[n] = t->host, handle[n] = t->handle, entry[n] = t->entry, n++;
    for (int i = 0; i < g_nhost_threads && n < max; i++) host[n] = g_host_threads[i], handle[n] = 0xf000 + i, entry[n] = 0, n++;
    kunlock();
    return n;
}

void rt_unwind_point(void) {
    if (__builtin_expect(g_rt_unwind, 0) && t_cur) longjmp(t_cur->unwind, 1);
}

static void *thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
    if (t->id == 1) plat_thread_elevate();
    {
        char pn[32];
        snprintf(pn, sizeof pn, "guest-%x", t->handle);
        prof_thread_name(pn);
    }
    crash_handler_install();
    rt_set_fpcr(0);
    core_acquire(t);
    if (!setjmp(t->unwind)) guest_call(&t->cpu, t->entry);
    core_release(t);
    klock();
    t->finished = true;
    kernel_signal(&t->obj);
    // (the game already closed its handle: nothing can refer to this thread any more, free it as it ends)
    KThread *dead = t->obj.refs == 0 ? thread_unlink_if_dead(t) : NULL;
    kunlock();
    t_cur = NULL;
    if (dead) {
        pthread_detach(pthread_self());
        thread_free(dead, false);
    }
    return NULL;
}

// A finished guest thread: its KThread, its host thread (a joinable thread keeps its OS handle until joined) and its
// TLS slot are freed once the game has closed the thread's handle. Not during a reboot (kernel_stop_threads joins and
// kernel_reset frees every thread then). Unlinks it from g_threads (g_klock held); the caller then calls thread_free.
static bool g_no_reap;
static uint64_t tls_free[1024];
static int ntls_free;

static KThread *thread_unlink_if_dead(KThread *t) {
    if (!t->finished || !t->started || g_no_reap) return NULL;
    for (KThread **p = &g_threads; *p; p = &(*p)->anext)
        if (*p == t) { *p = t->anext; return t; }
    return NULL;
}

static void thread_free(KThread *t, bool join) {
    if (join) pthread_join(t->host, NULL);
    klock();
    if (ntls_free < 1024) tls_free[ntls_free++] = t->tlr;
    kunlock();
    kcond_destroy(&t->cond);
    kcond_destroy(&t->core_cv);
    free(t->dcache);
    free(t);
}

static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    kcond_init(&t->cond);
    kcond_init(&t->core_cv);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = t->base_prio = prio;
    t->core = core < 0 ? 0 : core & 3;  // (-2: the process's default core, 0)
    t->core_held = t->core_waiting = -1;
    t->id = next_thread_id++;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    t->cpu.excl_addr = ~0ull;
    klock();
    if (ntls_free) {  // a finished thread's slot, cleared as a new thread expects it
        t->tlr = tls_free[--ntls_free];
        memset((void *)(uintptr_t)t->tlr, 0, 0x200);
    } else {
        if (tls_next + 0x200 > TLS_BASE + TLS_SIZE - 0x1000) FATAL("out of thread-local storage (%d threads)\n", (int)((tls_next - TLS_BASE) / 0x200));
        t->tlr = tls_next;
        tls_next += 0x200;
    }
    t->cpu.tpidrro = t->tlr;
    t->cpu.thread = t;
    t->anext = g_threads;
    g_threads = t;
    kunlock();
    return t;
}

static void thread_start(KThread *t) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
#ifndef _WIN32
    pthread_attr_setstacksize(&attr, 256ull << 20);  // guest recursion runs on the host stack
#else
    // (the same 256 MB, as the program's default stack reservation: Makefile, --stack. winpthreads hands a stack size to
    // Windows as memory to commit up front, and 43 threads committed 11 GB that no thread ever touched - half of the
    // process's commit charge, which a PC must cover with RAM + page file. Reserved, a stack commits as it grows.)
#endif
    pthread_t host;
    pthread_create(&host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    // (both at once for what walks g_threads under g_klock: a thread marked started before pthread_create had written
    // its host handle had kernel_frame_split read the CPU clock of thread 0)
    klock();
    t->host = host, t->started = true;
    kunlock();
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    uint64_t stack = STACK_BASE + STACK_SIZE - ((stack_size + 0xFFFF) & ~0xFFFFull);
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->handle = kernel_new_handle(&t->obj);
    return t;
}

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3; t->cpu.x[4] = x4;
    thread_start(t);  // the host main thread goes on to run the window event loop
}

uint32_t kernel_current_thread_handle(void) { return t_cur ? t_cur->handle : 0; }
Cpu *kernel_current_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
KThread *kernel_current_thread(void) { return t_cur; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads sleep on the global cond and are handed ownership.

static uint32_t *u32p(uint64_t a) { return (uint32_t *)(uintptr_t)a; }

// Try to take mutex `m` for `tag`, or mark it contended. Returns true if acquired. Uses CAS so a
// concurrent user-space unlock (owner storing 0) is never overwritten.
static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else {
            if ((v & WAITERS_BIT) ||
                __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return false;
        }
    }
}

// Pick a thread waiting on mutex `addr` and give it ownership. Caller holds g_klock.
// Priority inheritance, as Horizon does for its mutexes: a thread holding a mutex runs at the best priority of the
// threads waiting for it (and that passes on along a chain of mutex waits). BOTW's main thread waits once a second for
// a mutex a job thread of priority 48 holds; the job thread then waited for its core behind threads the main thread
// is better than. SAVAGEWIND_NO_PRIO_INHERIT=1: off. (g_klock held for all of these.)
static bool prio_inherit_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_NO_PRIO_INHERIT") == NULL;
    return on;
}

static void prio_set(KThread *t, int p) {
    if (t->prio == p) return;
    t->prio = p;
    if (!cores_on() || t->off_cores) return;
    Core *k = &g_cores[t->core & 3];  // (waiting for its core or holding it: the waiters' order and the best wait change)
    kmutex_lock(&k->m);
    core_best_update(k);
    if (!k->owner) core_wake(k, false);  // (held: its release wakes the next in the new order)
    kmutex_unlock(&k->m);
}

static uint32_t mutex_owner(uint64_t addr) { return __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST) & ~WAITERS_BIT; }

// The priority t should run at: its own, or the best of the threads waiting for a mutex it holds.
static void prio_refresh(KThread *t) {
    int p = t->base_prio;
    if (prio_inherit_on())
        for (KThread *w = g_waitlist; w; w = w->wnext)
            if (w->wait_kind == WAIT_MUTEX && w->prio < p && mutex_owner(w->wait_addr) == t->handle) p = w->prio;
    prio_set(t, p);
}

// waiter starts waiting for the mutex at addr: its owner (and the owner of a mutex that one waits for...) runs at least
// at waiter's priority.
static void prio_boost_owner(KThread *waiter, uint64_t addr) {
    if (!prio_inherit_on()) return;
    for (int depth = 0; depth < 8; depth++) {
        KObject *o = handle_get(mutex_owner(addr));
        if (!o || o->type != KOBJ_THREAD) return;
        KThread *owner = (KThread *)o;
        if (owner == waiter || owner->prio <= waiter->prio) return;
        prio_set(owner, waiter->prio);
        if (owner->wait_kind != WAIT_MUTEX) return;
        addr = owner->wait_addr;
    }
}

static void mutex_release(uint64_t addr) {
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || t->prio < next->prio) next = t;
            count++;
        }
    }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        if (prio_inherit_on() && t_cur && t_cur->prio != t_cur->base_prio) prio_refresh(t_cur);
        return;
    }
    __atomic_store_n(u32p(addr), next->handle | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    if (prio_inherit_on()) {
        prio_refresh(next);  // (the other waiters now wait for it)
        if (t_cur && t_cur != next) prio_refresh(t_cur);  // (the one letting go: back to its own, or another mutex's)
    }
    wake(next);
}

KThread *g_waitlist;

static void waitlist_add(KThread *t) { t->wnext = g_waitlist; g_waitlist = t; }
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// Block until wait_kind is cleared by a waker, timeout, or cancel. Caller holds g_klock.
static uint32_t block_current(int64_t timeout_ns) {
    KThread *t = t_cur;
    struct timespec ts;
    WaitKind kind = t->wait_kind;
    extern bool nvn_timeline(void);
    uint64_t tl_t0 = nvn_timeline() ? plat_now_ns() : 0, tl_addr = t->wait_addr;
    SW_ZONE("kernel wait");  // (the profiler: a guest thread blocked on a mutex, condvar, address or handle)
    if (timeout_ns >= 0) deadline(&ts, timeout_ns);
    waitlist_add(t);
    while (t->wait_kind != WAIT_NONE) {
        if (g_rt_unwind) {  // reboot: give up the wait (the thread unwinds when its svc returns)
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_CANCELLED;
            break;
        }
        if (t->cancel) {
            t->cancel = false;
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_CANCELLED;
            break;
        }
        if (!kwait(timeout_ns, &ts)) {
            // The timeout can fire while a waker already ran: a thread it woke (or handed a mutex) did not time
            // out, and a condvar waiter that a signal moved to its mutex waits for that without a timeout, as on
            // the console. Timing out anyway, a condvar waiter would go on to take the mutex it was just given
            // (svc_wait_process_wide_key) and wait for itself.
            if (t->wait_kind == WAIT_NONE) break;
            if (kind == WAIT_CONDVAR && t->wait_kind == WAIT_MUTEX) {
                timeout_ns = -1;
                continue;
            }
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            break;
        }
    }
    waitlist_remove(t);
    if (tl_t0 && plat_now_ns() - tl_t0 > 200000)
        LOG("[tl] %.3f %x block %.3f ms (kind %d addr %llx lr %llx)\n", plat_now_ns() / 1e6, t->handle,
            (plat_now_ns() - tl_t0) / 1e6, kind, (unsigned long long)tl_addr, (unsigned long long)t->cpu.x[30]);
    return t->wait_result;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    klock();
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (v != (owner | WAITERS_BIT)) {
        kunlock();
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    prio_boost_owner(t, addr);
    uint32_t r = block_current(-1);
    kunlock();
    return r == R_CANCELLED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    klock();
    mutex_release(addr);
    kunlock();
    return R_OK;
}

// A save that never ends (#1899: "Saving..." for good, the game running, every later save and picture behind it). The
// thread that writes the save (services/fs.c names it) sleeps between saves on the condition of its queue: the one it has
// waited on longest. Away from it for long, it is stuck in a save, and the window's thread writes the game's threads to
// the log (nvn/vulkan/device.c hang_watch).
static KThread *_Atomic g_save_thread;
static uint64_t g_save_idle, g_save_idle_ns;     // the condition, and its longest wait (the save thread's own)
static _Atomic uint64_t g_save_since;            // when it was woken from it (0: it waits there, or not known yet)
RT_ON_RESET(save_thread_reset) {
    atomic_store(&g_save_thread, NULL);
    g_save_idle = g_save_idle_ns = 0;
    atomic_store(&g_save_since, 0);
}
void kernel_save_thread(void) {
    if (t_cur && atomic_load_explicit(&g_save_thread, memory_order_relaxed) != t_cur) {
        save_thread_reset();
        atomic_store(&g_save_thread, t_cur);
    }
}
uint64_t kernel_save_since(void) { return atomic_load_explicit(&g_save_since, memory_order_relaxed); }

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    klock();
    KThread *t = t_cur;
    // The key says "a thread waits" before the mutex is let go, as the real kernel orders it: a signaller takes
    // the mutex in user mode the moment it is free and skips svcSignalProcessWideKey when the key reads 0. Released
    // first, the wakeup could be lost and both sides wait for good (BOTW 1.8.2's job queues hung that way).
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    mutex_release(mutex);
    bool saver = t == atomic_load_explicit(&g_save_thread, memory_order_relaxed);
    uint64_t w0 = saver ? plat_now_ns() : 0;
    if (saver && key == g_save_idle) atomic_store(&g_save_since, 0);
    uint32_t r = block_current(timeout);
    if (saver) {
        uint64_t now = plat_now_ns();
        if (now - w0 > g_save_idle_ns && now - w0 >= 1000000000ull) g_save_idle = key, g_save_idle_ns = now - w0;
    }
    // A wait that timed out returns without the mutex, as on the console: user mode takes it again (BOTW 1.8.2's
    // InternalConditionVariableImplByHorizon::TimedWait calls Enter on 0xea01, sdk 0x71001492bc). Taken here too,
    // the thread then waited for the mutex it held, and every thread after it (the game's audio thread, waiting
    // for the in-process audio renderer's event).
    if (r != R_OK && r != R_TIMEOUT) {
        // cancelled: still must reacquire the mutex
        if (!mutex_acquire_or_mark(mutex, tag)) {
            t->wait_kind = WAIT_MUTEX;
            t->wait_addr = mutex;
            prio_boost_owner(t, mutex);
            block_current(-1);
        }
    }
    kunlock();
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    klock();
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        if (best == atomic_load_explicit(&g_save_thread, memory_order_relaxed) && key == g_save_idle) atomic_store(&g_save_since, plat_now_ns());
        // the woken thread must reacquire its mutex
        uint64_t m = best->wait_mutex;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(m, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = m;
            prio_boost_owner(best, m);
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    kunlock();
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2 };
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    klock();
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {
        wait = cur < value;
        if (wait) __atomic_store_n(u32p(addr), (uint32_t)(cur - 1), __ATOMIC_SEQ_CST);
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else { kunlock(); return R_INVALID_ENUM; }
    if (!wait) { kunlock(); return R_INVALID_STATE; }
    if (timeout == 0) { kunlock(); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    kunlock();
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {
    int woken = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (count > 0 && woken >= count) break;
        if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) {
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_OK;
            wake(t);
            woken++;
        }
    }
    return woken;
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    klock();
    uint32_t r = R_OK;
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
        if (cur != value) r = R_INVALID_STATE;
        else { __atomic_store_n(u32p(addr), (uint32_t)(cur + 1), __ATOMIC_SEQ_CST); arbiter_wake(addr, count); }
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
        if (cur != value) r = R_INVALID_STATE;
        else { __atomic_store_n(u32p(addr), (uint32_t)nv, __ATOMIC_SEQ_CST); arbiter_wake(addr, count); }
    } else {
        r = R_INVALID_ENUM;
    }
    kunlock();
    return r;
}

// ------------------------------------------------------------------ wait synchronization
static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    klock();
    struct timespec ts;
    if (timeout > 0) deadline(&ts, timeout);
    KThread *t = t_cur;
    uint32_t *hs = (uint32_t *)(uintptr_t)handles_ptr;
    uint32_t r;
    if (ENV("SAVAGEWIND_VSYNC_BT")) {  // (debug) who waits for the display's vsync event: the game's frame loop
        extern uint32_t vi_vsync_handle(void);
        static int shown;
        for (int i = 0; i < count && shown < 2; i++)
            if (hs[i] && hs[i] == vi_vsync_handle()) {
                shown++;
                LOG("[vsync-bt] wait on vsync (%d handles, timeout %lld) lr %llx:\n", count, (long long)timeout,
                    (unsigned long long)(t ? t->cpu.x[30] : 0));
                plat_print_backtrace();
            }
    }
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(hs[i]);
            if (!o) {
                static int reported;  // (a game that polls an unknown handle repeats this every frame)
                if (reported++ < 4)
                    LOG("[kernel] WaitSynchronization on invalid handle %x (%d of %d) lr %llx\n", hs[i], i, count,
                        (unsigned long long)(t ? t->cpu.x[30] : 0));
                r = R_INVALID_HANDLE;
                goto out;
            }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (t->cancel) { t->cancel = false; r = R_CANCELLED; goto out; }
        if (g_rt_unwind) { r = R_CANCELLED; goto out; }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }
        t->in_sync_wait = true;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        extern bool nvn_timeline(void);
        uint64_t tl_t0 = nvn_timeline() ? plat_now_ns() : 0;
        bool ok;
        {
            SW_ZONE("kernel wait (handles)");
            ok = kwait(timeout < 0 ? -1 : timeout, &ts);
        }
        if (tl_t0 && plat_now_ns() - tl_t0 > 200000)
            LOG("[tl] %.3f %x waitsync %.3f ms (handle %x lr %llx)\n", plat_now_ns() / 1e6, t->handle,
                (plat_now_ns() - tl_t0) / 1e6, hs[0], (unsigned long long)t->cpu.x[30]);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok) { r = R_TIMEOUT; goto out; }
    }
out:
    kunlock();
    return r;
}

// WaitSynchronization as the game calls it. (Not in svc_impl: another branch there and its profile no longer fits, `make
// check-hot-profile`)
static __attribute__((noinline)) uint32_t wait_or_poll(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    uint32_t r = svc_wait_synchronization(handles_ptr, count, timeout, index);
    if (!timeout && r == R_TIMEOUT) core_poll_point(t_cur);
    return r;
}

// ------------------------------------------------------------------ debug output
static void debug_string(uint64_t p, uint64_t len) {
    fprintf(stderr, "[guest] %.*s", (int)len, (const char *)(uintptr_t)p);
    if (len && ((const char *)(uintptr_t)p)[len - 1] != '\n') fputc('\n', stderr);
}

// ------------------------------------------------------------------ SVC dispatch
static int trace_svc = -1;

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static _Atomic uint64_t svc_wait_ns[32][0x80], svc_calls[32][0x80];
static int prof_svc = -1;

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc);
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    rt_unwind_point();
    // ArbitrateUnlock and SignalProcessWideKey give the core up after they let go, not before: a thread that yielded
    // first kept its waiters waiting until it got its core back (the game's audio thread held the audio renderer's
    // mutex up to 40 ms that way).
    bool release = imm == 0x1B || imm == 0x1D;
    if (!release) core_preempt_point(t_cur);
    svc_entry(c, imm, pc);
    if (release) core_preempt_point(t_cur);
    rt_unwind_point();
}

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc) {
    if (prof_svc < 0) prof_svc = ENV("SAVAGEWIND_PROF_SVC") != NULL;
    if (prof_svc && imm < 0x80) {
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
        uint32_t h0 = imm == 0x18 && a2 ? *(uint32_t *)(uintptr_t)a1 : 0;
        uint64_t t0 = plat_now_ns();
        svc_impl(c, imm, pc);
        uint64_t dt = plat_now_ns() - t0;
        static _Atomic int nslow;
        if (((t_cur && t_cur->id == 80 && (imm == 0x18 || imm == 0x34)) || (dt > 10000000 && imm != 0x0b && imm != 0x1c)) && nslow < 20000) {
            nslow++;
            LOG("[slow] t%llu svc%02x %llums a=%llx,%llx,%llx,%llx h0=%x lr=%llx\n", (unsigned long long)(t_cur ? t_cur->id : 0), imm,
                (unsigned long long)(dt / 1000000), (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, h0, (unsigned long long)lr);
        }
        unsigned tid = t_cur ? (unsigned)(t_cur->id & 31) : 31;
        svc_wait_ns[tid][imm] += dt;
        svc_calls[tid][imm]++;
        static _Atomic uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 2000000000ull) {
            last = now;
            for (int t = 0; t < 32; t++) {
                int any = 0;
                for (int i = 0; i < 0x80; i++)
                    if (svc_calls[t][i]) {
                        if (!any) { LOG("[svcprof] t%d", t); any = 1; }
                        LOG(" %02x:%llu/%llums", i, (unsigned long long)svc_calls[t][i], (unsigned long long)(svc_wait_ns[t][i] / 1000000));
                        svc_calls[t][i] = 0; svc_wait_ns[t][i] = 0;
                    }
                if (any) LOG("\n");
            }
        }
        return;
    }
    if (trace_svc < 0) trace_svc = getenv("SAVAGEWIND_TRACE_SVC") != NULL;
    if (!trace_svc) return svc_impl(c, imm, pc);
    uint64_t in[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    svc_impl(c, imm, pc);
    LOG("[svc] %02x(%llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx\n", imm, in[0], in[1], in[2], in[3], c->x[0],
        c->x[1], c->x[2], pc);
}

void backend_heap_set(uint64_t size);  // renderer: the game set its heap's size (runtime/nvn)
void backend_heap_sparse(void);     // ... on Windows, before that memory is there: whether the GPU can use it in parts
void backend_heap_committed(void);  // ... and its memory is there, the game without its address yet (Windows)

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {  // SetHeapSize
        uint64_t size = x[1];
        LOG("[kernel] SetHeapSize request %llu MB (limit %llu MB)\n",
            (unsigned long long)(size >> 20), (unsigned long long)(HEAP_MAX >> 20));
        if (size > HEAP_MAX) {
            LOG("[kernel] SetHeapSize rejected\n");
            x[0] = R_OUT_OF_RESOURCE;
            break;
        }
        heap_size = size;
        backend_heap_set(size);  // (the renderer may back the heap with GPU memory: Linux, exec.c)
        region_remove(HEAP_BASE);
        if (size) {
            #ifdef _WIN32
            backend_heap_sparse();
            bool eager = !plat_guest_sparse_heap_enabled();

            LOG("[kernel] guest heap backing: %s commit (sparse opt-in %s)\n",
                eager ? "eager" : "lazy",
                eager ? "off" : "on");
            #else
            bool eager = true;
            #endif
            region_add_impl(HEAP_BASE, size, 5, 3, eager);
            #ifdef _WIN32
            backend_heap_committed();
            #endif
        }
        LOG("[kernel] SetHeapSize accepted: %llu MB at %llx\n",
            (unsigned long long)(size >> 20), (unsigned long long)HEAP_BASE);
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        kernel_watch_write("MapMemory", x[0], x[2]);
        memcpy((void *)x[0], (void *)x[1], x[2]);
        region_add(x[0], x[2], 0xB, 3);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        kernel_watch_write("UnmapMemory", x[1], x[2]);
        memcpy((void *)x[1], (void *)x[0], x[2]);
        if (region_remove(x[0])) plat_decommit(x[0], x[2]);  // (gone for the game: its pages go back to the OS, not kept committed at every address it maps)
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(out_info, _, addr)
        query_memory_from(pc, x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: LOG("ExitProcess\n"); exit(0);
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core)
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)(int32_t)x[5]);
        t->handle = kernel_new_handle(&t->obj);
        LOG("[kernel] CreateThread entry=%llx stack=%llx prio=%d core %d -> %x\n", x[1], x[3], (int)x[4], (int)(int32_t)x[5],
            t->handle);
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        thread_start((KThread *)o);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread: back to thread_main, which signals the thread object
    case 0x0B: {  // SleepThread (in slices of at most 50 ms: a reboot doesn't wait out a long sleep)
        int64_t ns = (int64_t)x[0];
        if (ns <= 0) { core_yield(t_cur); break; }
        core_release(t_cur);
        guest_sleep((uint64_t)ns);
        core_acquire(t_cur);
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority
        KObject *o = handle_get((uint32_t)x[0]);
        if (o) {
            klock();
            ((KThread *)o)->base_prio = (int)x[1];
            prio_refresh((KThread *)o);
            kunlock();
        }
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle)
        KObject *o = handle_get((uint32_t)x[2]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->core : 0;
        x[2] = 0xF;
        break;
    }
    case 0x0F: {  // SetThreadCoreMask(handle, ideal core, affinity mask)
        KObject *o = handle_get((uint32_t)x[0] == 0xFFFF8000u ? kernel_current_thread_handle() : (uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        int32_t ideal = (int32_t)x[1];
        uint64_t mask = x[2] & 0xF;
        int core = ideal >= 0 ? ideal : -1;
        if (ENV("SAVAGEWIND_LOG_CORES"))
            LOG("[kernel] SetThreadCoreMask %x: ideal %d mask %llx (prio %d)\n", ((KThread *)o)->handle, ideal,
                (unsigned long long)mask, ((KThread *)o)->prio);
        if (core < 0 && mask && !(mask & (mask - 1))) core = __builtin_ctzll(mask);  // pinned to one core
        if (core >= 0) core_move((KThread *)o, core);
        x[0] = R_OK;
        break;
    }
    case 0x10: x[0] = t_cur->core; break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal
        klock();
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o) x[0] = R_INVALID_HANDLE;
        else {
            KObject *ev = o->type == KOBJ_EVENT ? o : NULL;
            if (!ev) x[0] = R_INVALID_HANDLE;
            else {
                if (imm == 0x11) kernel_signal(ev);
                else if (imm == 0x17 && !ev->signaled) { x[0] = R_INVALID_STATE; kunlock(); break; }
                else ev->signaled = false;
                x[0] = R_OK;
            }
        }
        kunlock();
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        kernel_watch_write("MapSharedMemory", x[1], x[2]);
        memset((void *)x[1], 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest's mapping
        region_add(x[1], x[2], 6, 3);
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm)
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        klock();
        KThread *dead = handle_close((uint32_t)x[0]);
        kunlock();
        if (dead) thread_free(dead, true);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout)
        int32_t idx = -1;
        x[0] = wait_or_poll(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint32_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization
        klock();
        KObject *o = handle_get((uint32_t)x[0]);
        if (o && o->type == KOBJ_THREAD) {
            ((KThread *)o)->cancel = true;
            wake((KThread *)o);
            x[0] = R_OK;
        } else x[0] = R_INVALID_HANDLE;
        kunlock();
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;
    case 0x1F: {  // ConnectToNamedPort(_, name)
        uint32_t h = ipc_connect_named_port((const char *)(uintptr_t)x[1]);
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: x[0] = ipc_handle_request(c, (uint32_t)x[0]); break;  // SendSyncRequest
    case 0x22: {  // SendSyncRequestWithUserBuffer(buf, size, handle)
        uint64_t saved = c->tpidrro;
        c->tpidrro = x[0];
        x[0] = ipc_handle_request(c, (uint32_t)x[2]);
        c->tpidrro = saved;
        break;
    }
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? ((KThread *)o)->id : 0;
        break;
    }
    case 0x26:  // Break
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", x[0]); x[0] = R_OK; break; }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", x[0], x[1], x[2], pc);
    case 0x27: debug_string(x[0], x[1]); x[0] = R_OK; break;
    case 0x29: {  // GetInfo(_, id0, handle, id1)
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t r = R_OK;
        switch (id0) {
        case 0: v = 0xF; break;
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = HEAP_MAX; break;
        case 6: case 21: v = 0xCD500000ull + (HEAP_MAX - HEAP_MAX_CONSOLE); break;  // application memory (3.2 GB,
                                                                                      // as on hardware; + game_memory_mb)
        case 7: case 22: v = heap_size + 0x4000000; break;
        case 8: v = 0; break;
        case 9: v = 0; break;
        case 11: v = ((uint64_t)arc4random() << 32) | arc4random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = memory_space; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        case 16: case 17: v = 0; break;
        case 18: v = g_program_id; break;  // ProgramId (main.npdm)
        // UserExceptionContextAddress: a zeroed page at the top of the TLS region. BOTW 1.8.2's
        // nn::os::SetDyingMessageRegion stores its dying-message pointer at +0x1c0 there.
        case 20: v = TLS_BASE + TLS_SIZE - 0x1000; break;
        case 65001: v = 0xFFFF8001u; break;  // MesosphereCurrentProcess (Atmosphere's: code mods ask it for a handle)
        case 28: v = 0; break;  // AliasRegionExtraSize (HOS 18+; BOTW 1.8.2's SDK asks): none
        default: r = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, x[3]);
        }
        x[0] = r;
        x[1] = v;
        break;
    }
    case 0x2C:  // MapPhysicalMemory(addr, size)
        LOG("[kernel] MapPhysicalMemory %llx+%llx\n", (unsigned long long)x[0], (unsigned long long)x[1]);
        memset((void *)x[0], 0, x[1]);
        region_add(x[0], x[1], 0x7, 3);
        x[0] = R_OK;
        break;
    case 0x2D:  // UnmapPhysicalMemory
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    // Code mods write to code through a second mapping of it. Here it is a copy, whose changes runtime/codemods.c carries
    // over (and reads the hooks from).
    case 0x73: x[0] = R_OK; break;  // SetProcessMemoryPermission
    case 0x74:  // MapProcessMemory(dst, process, src, size)
        region_add(x[0], x[3], 3, 3);
        memcpy((void *)x[0], (void *)x[2], x[3]);
        codemods_map(x[0], x[2], x[3]);
        x[0] = R_OK;
        break;
    case 0x75:  // UnmapProcessMemory(dst, process, src, size)
        codemods_unmap(x[0]);
        if (region_remove(x[0])) plat_decommit(x[0], x[3]);
        x[0] = R_OK;
        break;
    case 0x45: {  // CreateEvent -> w1 writable, w2 readable
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        x[0] = R_OK;
        x[1] = kernel_new_handle(ev);
        x[2] = kernel_new_handle(ev);
        if (ENV("SAVAGEWIND_PROF_SVC")) LOG("[evt] guest w=%llx r=%llx lr=%llx\n", (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[30]);
        break;
    }
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx)\n", imm, pc, x[0], x[1], x[2]);
    }
}

// Reboot, step 1: stop every guest thread (see rt_unwind_point) and join it. `idle` keeps the window responsive.
void kernel_stop_threads(void (*idle)(void)) {
    klock();
    g_no_reap = true;  // (the threads are joined and freed below and in kernel_reset)
    kunlock();
    g_rt_unwind = 1;
    uint64_t t0 = plat_now_ns(), logged = t0;
    for (;;) {
        int live = 0;
        klock();
        for (KThread *t = g_threads; t; t = t->anext)
            if (t->started && !t->finished) { live++; wake(t); }
        kcond_broadcast(&g_nothread_cond);
        kunlock();
        for (int i = 0; i < 4; i++) {  // threads waiting for a core run on to their next safe point
            kmutex_lock(&g_cores[i].m);
            core_wake(&g_cores[i], true);
            kmutex_unlock(&g_cores[i].m);
        }
        if (!live) break;
        uint64_t now = plat_now_ns();
        if (now - logged > 3000000000ull) {  // (a thread that never reaches a safe point: who and where)
            logged = now;
            LOG("[reboot] still waiting for %d guest threads after %llums:\n", live, (unsigned long long)((now - t0) / 1000000));
            for (KThread *t = g_threads; t; t = t->anext)
                if (t->started && !t->finished)
                    LOG("[reboot]   thread %llu (entry %llx) pc %llx lr %llx wait %d sync %d\n", (unsigned long long)t->id,
                        (unsigned long long)t->entry, (unsigned long long)t->cpu.pc, (unsigned long long)t->cpu.x[30],
                        t->wait_kind, t->in_sync_wait);
        }
        if (idle) idle();
        usleep(2000);
    }
    int n = 0;
    for (KThread *t = g_threads; t; t = t->anext)
        if (t->started) { pthread_join(t->host, NULL); n++; }
    LOG("[reboot] %d guest threads stopped in %llums\n", n, (unsigned long long)((plat_now_ns() - t0) / 1000000));
}

// Reboot, step 2 (threads stopped): a fresh kernel. Kernel objects are leaked rather than freed: host statics
// can still point at some (vi.c's vsync event, signalled by its host timer thread).
void kernel_reset(void) {
    klock();
    for (KThread *t = g_threads, *next; t; t = next) {
        next = t->anext;
        kcond_destroy(&t->cond);
        kcond_destroy(&t->core_cv);
        free(t);
    }
    g_threads = NULL;
    g_waitlist = NULL;
    g_syncwaiters = NULL;
    memset(handles, 0, sizeof handles);
    nregions = 0;
    heap_size = 0;
    tls_next = TLS_BASE;
    ntls_free = 0;
    g_no_reap = false;
    next_thread_id = 0x50;
    for (int i = 0; i < 4; i++) {
        g_cores[i].owner = NULL;
        g_cores[i].nwaiting = 0;
        g_cores[i].nshared = 0;
    }
    atomic_store(&g_frame_thread, NULL);
    g_rt_unwind = 0;
    kunlock();
}

// (debug) SAVAGEWIND_THREAD_DUMP_AT=<seconds>[,<seconds>...]: at those times after start-up, print every guest
// thread's wait state and its guest call chain, walked through the AArch64 frame records (x29 -> {fp, lr}) in
// guest memory. For hangs: map the return addresses to functions with tools/ghidra/gq.py.
static bool guest_mapped(uint64_t a, uint64_t n) {
    for (int i = 0; i < nregions; i++)
        if (a >= regions[i].addr && a + n <= regions[i].addr + regions[i].size) return true;
    return false;
}

// The current guest thread's lr and frame-record chain as of its last call boundary (dispatch.c, SAVAGEWIND_WATCH:
// who called the memcpy that wrote a watched range).
void kernel_log_guest_chain(void) {
    KThread *t = t_cur;
    if (!t) return;
    fprintf(stderr, "[watch]   guest lr %llx chain", (unsigned long long)t->cpu.x[30]);
    uint64_t fp = t->cpu.x[29];
    for (int i = 0; i < 10 && fp && !(fp & 7) && guest_mapped(fp, 16); i++) {
        const uint64_t *rec = (const uint64_t *)(uintptr_t)fp;
        if (!rec[1]) break;
        fprintf(stderr, " %llx", (unsigned long long)rec[1]);
        if (rec[0] <= fp) break;
        fp = rec[0];
    }
    fprintf(stderr, "\n");
}

static void dump_threads_locked(void);
static void dump_threads(void) {
    klock();
    dump_threads_locked();
}
// The same from a thread that must not block on the kernel lock (the window's: a hung game may hold it): the threads
// when the lock is free within a second, else a line that says so (the holder is then the hang).
void kernel_dump_threads_try(void) {
    for (int i = 0; i < 100; i++) {
        if (kmutex_trylock(&g_klock)) { dump_threads_locked(); return; }
        plat_sleep_until_ns(plat_now_ns() + 10000000ull);
    }
    LOG("[threads] the kernel lock stayed taken for a second: not dumped\n");
}
static void dump_threads_locked(void) {
    static const char *const kinds[] = {"-", "mutex", "condvar", "arbiter"};
    for (KThread *t = g_threads; t; t = t->anext) {
        char cs[40] = "";  // the core token (runtime/kernel.c "cores"): held, or waited for
        if (t->core_held >= 0) snprintf(cs, sizeof cs, " holds core %d", t->core_held);
        else if (t->core_waiting >= 0) snprintf(cs, sizeof cs, " waits for core %d", t->core_waiting);
        LOG("[threads] handle %x id %llx prio %d core %d %s wait %s %llx%s lr %llx%s\n", t->handle,
            (unsigned long long)t->id, t->prio, t->core, t->finished ? "finished" : t->started ? "running" : "created",
            kinds[t->wait_kind & 3], (unsigned long long)t->wait_addr, t->in_sync_wait ? " (WaitSynchronization)" : "",
            (unsigned long long)t->cpu.x[30], cs);
        if (t->started && !t->finished) {  // where its host thread is now (Windows): the guest function it runs
            extern int sampler_thread_where(pthread_t host, char *out, size_t n);
            char where[512];
            if (sampler_thread_where(t->host, where, sizeof where) > 0) LOG("[threads]   host %s\n", where);
        }
        if (t->wait_kind == WAIT_MUTEX || t->wait_kind == WAIT_CONDVAR) {  // the mutex word: its owner's handle
            uint64_t m = t->wait_kind == WAIT_MUTEX ? t->wait_addr : t->wait_mutex;
            LOG("[threads]   mutex %llx = %x\n", (unsigned long long)m, guest_mapped(m, 4) ? *u32p(m) : 0);
        }
        if (t->started && !t->finished && t->wait_kind == WAIT_NONE && !t->in_sync_wait) {
            // not in a kernel wait: the registers as of the last call boundary (a leaf loop keeps them in host registers)
            LOG("[threads]   regs");
            for (int r = 0; r < 31; r++) LOG(" x%d=%llx", r, (unsigned long long)t->cpu.x[r]);
            LOG("\n");
        }
        LOG("[threads]   chain");
        uint64_t fp = t->cpu.x[29];
        for (int i = 0; i < 24 && fp && !(fp & 7) && guest_mapped(fp, 16); i++) {
            const uint64_t *rec = (const uint64_t *)(uintptr_t)fp;
            if (!rec[1]) break;
            LOG(" %llx", (unsigned long long)rec[1]);
            if (rec[0] <= fp) break;  // frame records move up the stack
            fp = rec[0];
        }
        LOG("\n");
    }
    kunlock();
}

void kernel_dump_threads(void) { dump_threads(); }  // (hle/framepace.c: a loading screen that never ends)

static void *thread_dump_timer(void *arg) {
    const char *p = arg;
    double start = plat_now_ns() / 1e9;
    while (*p) {
        double at = strtod(p, (char **)&p);
        while (*p == ',') p++;
        for (double now; (now = plat_now_ns() / 1e9 - start) < at;) {
            struct timespec ts = {0, 100000000};
            nanosleep(&ts, NULL);
        }
        LOG("[threads] --- %.0f s\n", at);
        dump_threads();
    }
    return NULL;
}

// (debug) SAVAGEWIND_WATCH=<addr>:<len> (hex, len up to 64): report when those guest bytes change, polled every
// millisecond, and when an HLE copy (kernel_watch_write) writes over them. For memory corruption: a change with
// no HLE report next to it came from guest code; SAVAGEWIND_TRACE_SVC around it shows what the guest was doing.
// SAVAGEWIND_WATCH_DEREF=<off>:<len> (hex) also watches len bytes at the pointer stored at watch_addr + off (for a
// list head: the first node), following it whenever that pointer changes.
static uint64_t watch_addr, watch_len, deref_off, deref_len;
static _Atomic uint64_t deref_addr;

void kernel_watch_write(const char *what, uint64_t addr, uint64_t len) {
    uint64_t d = deref_addr;
    if ((watch_len && addr < watch_addr + watch_len && watch_addr < addr + len) ||
        (d && deref_len && addr < d + deref_len && d < addr + len))
        LOG("[watch] %s writes %llx+%llx over a watched range (thread %x)\n", what, (unsigned long long)addr,
            (unsigned long long)len, t_cur ? t_cur->handle : 0);
}

// (opt tex_track) The OS's writes into guest memory and the pages the renderer keeps read-only (kernel.h). A read-write
// lock: OS writes share it (uncontended, two atomics a file read), the renderer holds it alone only while it makes
// pages read-only, and only if it gets it at once (trywrlock: else that texture waits for its next check).
void (*g_guest_unprotect)(uint64_t addr, uint64_t len);
#ifdef __linux__
static pthread_rwlock_t os_write_lock = PTHREAD_RWLOCK_INITIALIZER;
void guest_os_write_begin(uint64_t addr, uint64_t len) {
    pthread_rwlock_rdlock(&os_write_lock);
    guest_unprotect_range(addr, len);
}
void guest_os_write_end(void) { pthread_rwlock_unlock(&os_write_lock); }
bool guest_protect_trylock(void) { return pthread_rwlock_trywrlock(&os_write_lock) == 0; }
void guest_protect_unlock(void) { pthread_rwlock_unlock(&os_write_lock); }
#else
void guest_os_write_begin(uint64_t addr, uint64_t len) { (void)addr, (void)len; }
void guest_os_write_end(void) {}
bool guest_protect_trylock(void) { return false; }
void guest_protect_unlock(void) {}
#endif
void guest_unprotect_range(uint64_t addr, uint64_t len) {
    void (*f)(uint64_t, uint64_t) = __atomic_load_n(&g_guest_unprotect, __ATOMIC_ACQUIRE);
    if (f) f(addr, len);
}

// Logs the bytes at [addr, addr+len) when they differ from prev (len up to 64); returns whether they did.
static bool watch_sample(const char *tag, uint64_t addr, uint64_t len, uint8_t *prev, bool *have, double t) {
    uint8_t cur[64];
    if (!guest_mapped(addr, len)) return false;
    memcpy(cur, (const void *)(uintptr_t)addr, len);
    if (*have && !memcmp(cur, prev, len)) return false;
    LOG("[watch] %.3f s %s %llx:", t, tag, (unsigned long long)addr);
    for (uint64_t i = 0; i + 8 <= len; i += 8) LOG(" %016llx", (unsigned long long)*(uint64_t *)(cur + i));
    LOG("\n");
    memcpy(prev, cur, len);
    *have = true;
    return true;
}

static void *watch_poll(void *arg) {
    (void)arg;
    uint8_t prev[64], dprev[64];
    bool have = false, dhave = false;
    double start = plat_now_ns() / 1e9;
    for (;;) {
        double t = plat_now_ns() / 1e9 - start;
        static bool head_trapped;  // SAVAGEWIND_WATCH_TRAP without a DEREF: the page trap sits on the head itself
        if (!head_trapped && !deref_len && getenv("SAVAGEWIND_WATCH_TRAP") && guest_mapped(watch_addr, watch_len)) {
            extern void watch_retarget(uint64_t lo, uint64_t hi);  // runtime/dispatch.c
            head_trapped = true;
            watch_retarget(watch_addr, watch_addr + watch_len);
        }
        watch_sample("head", watch_addr, watch_len, prev, &have, t);
        if (deref_len && guest_mapped(watch_addr + deref_off, 8)) {
            uint64_t d = *(const uint64_t *)(uintptr_t)(watch_addr + deref_off);
            static int trap = -1;  // SAVAGEWIND_WATCH_TRAP=1: name the functions touching the node's links instead
            if (trap < 0) trap = getenv("SAVAGEWIND_WATCH_TRAP") != NULL;
            if (d != deref_addr) {
                deref_addr = d;
                dhave = false;
                extern void watch_retarget(uint64_t lo, uint64_t hi);  // runtime/dispatch.c
                if (trap && d && d != watch_addr) watch_retarget(d, d + 16);
            }
            if (d && !trap) watch_sample("node", d, deref_len, dprev, &dhave, t);
        }
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

void kernel_init(void) {
    static bool watch_started;
    const char *w = getenv("SAVAGEWIND_WATCH");
    if (!watch_started && w) {
        watch_started = true;
        watch_addr = strtoull(w, (char **)&w, 16);
        watch_len = *w == ':' ? strtoull(w + 1, NULL, 16) : 8;
        if (watch_len > 64) watch_len = 64;
        const char *dw = getenv("SAVAGEWIND_WATCH_DEREF");
        if (dw) {
            deref_off = strtoull(dw, (char **)&dw, 16);
            deref_len = *dw == ':' ? strtoull(dw + 1, NULL, 16) : 0x20;
            if (deref_len > 64) deref_len = 64;
        }
        LOG("[watch] %llx+%llx (and the %llx bytes at [+%llx])\n", (unsigned long long)watch_addr,
            (unsigned long long)watch_len, (unsigned long long)deref_len, (unsigned long long)deref_off);
        pthread_t th;
        pthread_create(&th, NULL, watch_poll, NULL);
    }
    static bool dump_started;
    if (!dump_started && getenv("SAVAGEWIND_THREAD_DUMP_AT")) {
        dump_started = true;
        pthread_t th;
        pthread_create(&th, NULL, thread_dump_timer, (void *)getenv("SAVAGEWIND_THREAD_DUMP_AT"));
    }
    // Reserve the heap, alias, stack, and TLS regions.
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    for (int i = 0; i < g_nmodules; i++) {
        Module *m = &g_modules[i];
        region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
        region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
        region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
    }
    uint64_t rtld = codemods_rtld();
    if (rtld) {  // what code mods expect of the address space: rtld before main, nothing free where the runtime keeps things
        region_add_impl(rtld, 0x1000, 3, 5, false);
        region_add_impl(rtld + 0x1000, 0x1000, 3, 1, false);
        region_add_impl(rtld + 0x2000, 0x1000, 4, 3, false);
        region_add_impl(HLE_BASE, HLE_SIZE, 0x10, 0, false);
        region_add_impl(HLE_HEAP, HLE_HEAP_SIZE, 0x10, 0, false);
    }
}

// HLE services signal the object directly. Only the readable handle goes to the game. A writable
// handle here would occupy a slot until reboot even after the game closed its end.
uint32_t kernel_create_event(KEvent **event) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    uint32_t r = kernel_new_handle(ev);
    if (event) *event = ev;
    if (ENV("SAVAGEWIND_PROF_SVC")) { const char *s = plat_symbol((uint64_t)(uintptr_t)__builtin_return_address(0), NULL); LOG("[evt] hle r=%x from %s\n", r, s ? s : "?"); }
    return r;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
