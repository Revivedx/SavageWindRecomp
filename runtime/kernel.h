// Kernel object types shared by kernel.c and the IPC/service layer.
#pragma once
#include <setjmp.h>

#include "game_memory.h"
#include "ksync.h"
#include "rt.h"

#define STACK_BASE 0x7200000000ull
#define STACK_SIZE 0x0040000000ull

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM } KType;
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

struct KThread {
    KObject obj;  // signaled when the thread exits
    Cpu cpu;
    pthread_t host;
    uint64_t entry, tlr, id;
    uint32_t handle;
    int prio, core;
    int base_prio;  // the priority the game set; prio may be better while a better thread waits for its mutex (g_klock)
    bool cancel, in_sync_wait;
    // wait state (protected by g_klock)
    WaitKind wait_kind;
    uint64_t wait_addr, wait_mutex;
    uint32_t wait_tag, wait_result;
    KThread *wnext;
    KThread *snext;        // in WaitSynchronization (g_syncwaiters)
    KCond cond;   // each thread sleeps on its own condition; wakers signal it directly
    // in-place reboot (kernel_stop_threads): thread_main's setjmp point, where the thread unwinds to and ends
    jmp_buf unwind;
    bool started, finished;
    KThread *anext;        // every thread of this boot (g_klock)
    // core scheduling (runtime/kernel.c "cores"): the core it runs on, the one it holds (-1: none) and its turn
    int core_held;
    int core_waiting;  // the core it waits for in core_acquire (-1: none), for the thread dump
    uint64_t core_wait_ns;  // all its waits for a core so far (atomic adds: kernel_frame_split reads it)
    uint64_t core_ticket;
    bool off_cores;  // runs beside the cores, never holding one (kernel_thread_off_cores)
    KCond core_cv;     // waiting for its core (Core.m held): the release that makes it next signals this
    bool core_cv_own;  // ... and it sleeps on core_cv now, not on the core's shared cv
    void *dcache;    // dispatch.c: this thread's table of call targets (cpuopts bit 1024), allocated at its first miss
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);  // HLE owner fills initial contents
    void *owner;
} KSharedMem;

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern KMutex g_klock;
#define kunlock() kmutex_unlock(&g_klock)
void klock(void);  // kmutex_lock(&g_klock) (kernel.c)
extern KThread *g_waitlist;

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
// (debug) an HLE write of [addr, addr+len) into guest memory: reported when it overlaps SAVAGEWIND_WATCH
void kernel_watch_write(const char *what, uint64_t addr, uint64_t len);
// (opt tex_track, runtime/nvn/vulkan/textrack.c: Linux) The renderer keeps some guest pages read-only to see writes to
// textures. The CPU's writes there trap and go through; the OS's own (a file read into guest memory) would fail with
// EFAULT instead, so they go between these two: the read-only pages of [addr, addr + len) are made writable first,
// and none is made read-only until the write is done. Elsewhere nothing (and nothing waits while none is protected).
void guest_os_write_begin(uint64_t addr, uint64_t len);
void guest_os_write_end(void);
// The read-only pages of [addr, addr + len) writable again (their textures are hashed whole at their next check).
void guest_unprotect_range(uint64_t addr, uint64_t len);
extern void (*g_guest_unprotect)(uint64_t addr, uint64_t len);  // (textrack.c sets it once it protects pages)
bool guest_protect_trylock(void);  // (textrack.c, around making pages read-only) false: an OS write is in progress
void guest_protect_unlock(void);
uint32_t kernel_create_event(KEvent **event);  // readable handle for the guest, optional event for the service to signal
KThread *kernel_current_thread(void);
void kernel_thread_off_cores(void);  // the current thread stops taking part in core scheduling (runtime/kernel.c)
void kernel_sleep_until_ns(uint64_t t);  // host code on a guest thread waits until t (plat_now_ns), its core let go
// host work on a guest thread that runs no guest code (the GPU backend: translating command lists, presenting, waiting
// for the GPU), between these two: its core is let go meanwhile, as the console's GPU works beside the CPU cores
void kernel_host_work_begin(void);
// Where the game's threads spent their time since the caller's last call, as text for the log's [perf] and [hitch]
// lines (kernel.c). st: the caller's own, zeroed before the first call; frames: what to divide by.
typedef struct KFrameSplit { uint32_t handle[160]; uint64_t cpu[160], wait[160], pres[3]; int n; } KFrameSplit;
void kernel_frame_thread(void);  // the calling thread presents the frames
void kernel_frame_split(KFrameSplit *st, double frames, char *out, size_t size);
void kernel_host_work_end(void);
void kernel_save_thread(void);       // the calling thread writes the save (services/fs.c)
uint64_t kernel_save_since(void);    // since when it has been at a save (plat_now_ns; 0: it isn't)
// (profiling, runtime/prof_sampler.c) the host threads of the guest threads running now: up to max, with their handles
// and entry points; returns how many
int kernel_running_threads(pthread_t *host, uint32_t *handle, uint64_t *entry, int max);
void kernel_sample_host_thread(void);  // (profiling) the calling host thread is sampled too (handle 0xf000 + n)
// A better thread waits for t's core: t lets it have it (dispatch.c, at indirect calls; g_core_best_wait: per core)
typedef struct { volatile int v; char pad[60]; } __attribute__((aligned(64))) CoreBestWait;  // (one cache line per core)
extern CoreBestWait g_core_best_wait[4];
void kernel_preempt(KThread *t);
uint64_t kernel_heap_size(void);  // bytes from HEAP_BASE set by SetHeapSize
void kernel_memory_setup(int mb, int ram_mb);  // game_memory_mb (0: the game's own 3120 MB); once, at start, before the renderer
void kernel_memory_card(const GameMemoryCard *card);  // the renderer's card, before it uses the sizes: Maximum may not be for it
bool kernel_memory_changed(int mb);  // game_memory_mb isn't what this process started with: it takes another start
bool kernel_memory_notice(int mb);  // with game_memory_mb at mb: More memory for HD textures would help here (textures don't fit)
int kernel_memory_free_mb(void);  // free at this process's start, for GAME_MEMORY_FREE
GameMemoryWhy kernel_memory_maximum_why(void);  // why this PC can't have Maximum (Mods > More memory for HD textures)
uint64_t rt_game_heap_size(void);  // the heap the game asks for (tools/patches.py _game_heap_size)
uint64_t rt_game_heap_grow(uint64_t size);  // a resource heap's size with game_memory_mb (tools/patches.py _game_heap_grow)
uint64_t rt_game_texture_pool(uint64_t size);  // the models' texture pool with game_memory_mb (the same)
uint64_t rt_game_resource_heap(uint32_t size, int which);  // ForResourceS (0) / L (1) / StarterPackMgr (2, 3 at the title), the same
uint64_t rt_game_shrine_room(uint64_t size);  // the buffer shrine packs load into (tools/patches.py _game_shrine_buffer)
