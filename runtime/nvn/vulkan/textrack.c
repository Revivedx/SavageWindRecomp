// Texture change tracking by page protection (opt tex_track, runtime/benchopt.h): Linux, with the guest heap a dma-buf
// mapped at its addresses (exec.c heap_export: RADV's default, the Steam Deck's).
//
// textures.c checks a static texture 1 frame in 8 by hashing 2048 scattered words of it (fnv_sample), and hashes it
// whole every 120 frames: ~1.4 ms of the render thread at Hyrule Castle on the Deck (fnv_sample ~8% of that thread,
// hash_full ~2%). Here a static texture's whole 4K pages are made read-only (mprotect) when it is hashed whole, and its
// check then only asks whether anything wrote them since. Measured on the Deck with a one-page probe: mprotect on
// the dma-buf heap works, ~1.9 us a call; a write traps (SIGSEGV, SEGV_ACCERR) and goes on once the page is read-write
// again, ~7.5 us; the OS's own write into a read-only page fails with EFAULT.
//
// A run is one texture's protected pages [lo, hi): the whole pages inside its bytes [addr, addr + size). The bytes
// before lo and from hi on share their pages with other memory (the next texture, a buffer written every frame): they
// are not protected but hashed at every check (under 4 KB at each end, read in order), so the check stays exact. A
// texture with no whole page of its own is sampled as before. A run is
//   CLEAN  its pages read-only, nothing written since textures.c last hashed it whole: its check needs no hash
//   DIRTY  written since, or about to be (marked before its pages are made writable): hashed whole at its next check,
//          made CLEAN again just before (protect, then hash: a write after the protect traps again, one before it is
//          in the hash)
//   DEAD   let go (pages read-write); its page entries stay until no fault handler can be reading it (tt_flush)
//   FREE   a slot for another run
// A CLEAN run's pages are read-only; a DIRTY run's are read-write, or read-only until its next open (tt_open). Who
// writes texture memory, and how it is seen:
// - the CPU (game code; the runtime's own copies: readbacks, CopyBufferToBuffer, WriteTexels): the write traps. The crash
//   handler (platform/linux.c) calls tt_fault before rt_fault_watch: the run DIRTY, its pages read-write, and the
//   write goes on. Lock-free and async-signal-safe (atomics and mprotect, errno kept); any thread.
// - the OS (file reads into guest memory, services/fs.c): its write into a read-only page fails with EFAULT, so fs.c
//   brackets it with guest_os_write_begin / _end (kernel.c): the runs in the range are opened first, as a trap would,
//   and a read-write lock keeps any page from being made read-only until the read is done (protecting takes it with
//   trywrlock and never waits: the texture is protected at a later check).
// - the GPU (shaders storing to guest memory: exec.c's gw set): never traps. A texture overlapping a range shaders
//   store to is never protected, and a run under a range newly added to the set is let go at once (sampled as before).
//   A storing shader that writes where gw_note can't tell lets every run go, and none is made until the GPU is done
//   with that submission.
// A run protected again more than TT_REARMS times in a second is let go for good (sampled as before: a trap and a
// whole hash cost more than the sample). Turning the switch off lets every run go at the next present
// (tex_track_frame); so do a reboot (tex_track_reset), the texture let go (release_backend), its image destroyed
// (destroy_image: video memory trim, rescale) and the GPU drawing into it (vk_tex for_render: no longer checked).
// Threads: making, protecting and letting go of runs happens under the renderer's GPU lock. Fault handlers and OS
// writes open runs (the state DIRTY first, then the pages read-write) and are counted in flight (tt_inflight, seq_cst
// on both sides): a run is made read-only only if none is in flight once its CLEAN is stored, and a let-go run's slot
// is freed only while none is, so the run an opener acts on is neither protected again nor replaced under it.
// SAVAGEWIND_TEX_TRACK_VERIFY=1: every check a run lets pass hashes the texture whole anyway and counts those that
// changed (must stay 0; one that did is uploaded as a normal check would).
#include "vk.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../benchopt.h"
#include "../../control_mem.h"
#include "../../kernel.h"
#include "../../platform.h"
#include "../../rt.h"

#ifdef __linux__
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

uint64_t vk_hash_bytes(const void *p, uint64_t n);  // (textures.c: its whole-texture hash)
extern uint64_t g_watch_lo;                         // (dispatch.c: a debug watchpoint protects guest pages itself)

#define TT_PAGE 4096ull
#define TT_RUNS 16384            // runs at once (slot 0 stands for none)
#define TT_REARMS 4              // protected again more often than this in a second: let go for good
#define TT_BIG_MAX (8ull << 20)  // textures over textures.c's whole-hash budget are protected up to this size

enum { RUN_FREE, RUN_CLEAN, RUN_DIRTY, RUN_DEAD };

typedef struct {
    uint32_t state;       // RUN_* (atomic: fault handlers read and set it too)
    uint32_t next;        // (GPU lock, as everything below but lo / hi) the free or let-go list
    uint64_t lo, hi;      // its pages (fault handlers read them: set before the run is published, kept until FREE)
    TexBackend *b;
    uint64_t addr, size;  // the texture bytes it stands for
    uint64_t edge;        // the hash of the bytes on shared pages ([addr, lo), [hi, addr + size)) when last protected
    uint64_t win_ns;      // the second its protections are counted in, and how many
    uint32_t win_n;
} Run;

static int tt_state;                     // 0 not set up, 1 on, -1 not here (logged)
static uint64_t tt_lo, tt_npages;        // the heap the page table covers
static uint32_t *tt_page;                // each heap page's run (0: none); atomic
static Run *tt_runs;
static uint32_t tt_used = 1, tt_free, tt_limbo;  // slots handed out so far, the free list, the let-go list
static uint32_t tt_inflight;             // fault handlers and OS writes reading runs now (atomic)
static int tt_nlive;                     // runs not let go (atomic: OS writes look at it)
static uint64_t tt_bytes;                // ... the bytes they protect
static uint8_t *tt_cut;                  // a bit for each page boundary the heap's mapping was split at: the kernel
static uint64_t tt_ncut, tt_cut_max;     // never merges a dma-buf mapping again (a VMA each, vm.max_map_count)
static uint64_t tt_gpu_hold;             // no run made until the GPU is done with this submission (stores unknown)
static int tt_verify, tt_no_more;        // SAVAGEWIND_TEX_TRACK_VERIFY; mprotect failed: no new runs
// Counts since the start (the [textrack] line and renderer_stats take differences). Traps and OS opens: atomic.
static uint64_t tt_traps, tt_os_opens;
static uint64_t tt_skips, tt_rearms, tt_edged, tt_armed, tt_demoted, tt_gpu_drops, tt_busy, tt_refused, tt_verified,
    tt_verify_bad;

// ---- openers: fault handlers and OS writes, any thread, no lock (counted in tt_inflight around it)
// The run DIRTY first, then its pages read-write: a write the open lets through comes after the mark, so a check that
// finds the run CLEAN has missed none. tt_protect stores CLEAN, then makes the pages read-only only if no opener is in
// flight (else it stores DIRTY again; seq_cst on both sides): an opener it doesn't see reads that CLEAN and marks the
// run again before its mprotect. A DIRTY run's pages may be read-only still (another opener between its mark and its
// mprotect; one that came and went between a protection's CLEAN and its mprotect): made read-write all the same, so no
// write keeps trapping and no file read fails. DEAD (read-write already) and FREE are left alone. false: the pages could
// not be made writable.
static bool tt_open(uint32_t id, uint64_t *count) {
    Run *r = &tt_runs[id];
    uint32_t s = __atomic_load_n(&r->state, __ATOMIC_SEQ_CST);
    if (s == RUN_CLEAN) __atomic_compare_exchange_n(&r->state, &s, RUN_DIRTY, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (s != RUN_CLEAN && s != RUN_DIRTY) return true;  // (s: CLEAN when this marked it, else what it found)
    if (mprotect((void *)(uintptr_t)r->lo, r->hi - r->lo, PROT_READ | PROT_WRITE)) return false;
    __atomic_fetch_add(count, 1, __ATOMIC_RELAXED);
    return true;
}

static __thread uint64_t t_fault_at __attribute__((tls_model("initial-exec")));
static __thread uint64_t t_fault_ns __attribute__((tls_model("initial-exec")));
static __thread int t_fault_n __attribute__((tls_model("initial-exec")));

// plat_write_trap: the crash handler's SIGSEGV with SEGV_ACCERR, a write at fa (signal context). Retried, a write to a
// run's pages goes through once they are open; a fault from before its run was let go finds the page read-write (and
// maybe its entry cleared). The same place faulting more than 8 times within a millisecond is not such a write (a
// page something else made read-only, a jump into the heap): false, a crash report as before.
static bool tt_fault(uint64_t fa) {
    uint64_t i = (fa - tt_lo) / TT_PAGE;
    if (fa < tt_lo || i >= tt_npages) return false;
    int saved = errno;
    uint64_t now = plat_now_ns();  // (clock_gettime: async-signal-safe)
    if (fa != t_fault_at || now - t_fault_ns > 1000000) t_fault_at = fa, t_fault_n = 0;
    t_fault_ns = now;
    bool ok = ++t_fault_n <= 8;
    if (ok) {
        __atomic_fetch_add(&tt_inflight, 1, __ATOMIC_SEQ_CST);
        uint32_t id = __atomic_load_n(&tt_page[i], __ATOMIC_SEQ_CST);
        if (id && !(ok = tt_open(id, &tt_traps))) {
            static const char m[] = "[textrack] a protected texture page could not be made writable again\n";
            if (write(2, m, sizeof m - 1) < 0) {}
        }
        __atomic_fetch_sub(&tt_inflight, 1, __ATOMIC_SEQ_CST);
    }
    errno = saved;
    return ok;
}

// g_guest_unprotect (kernel.c guest_unprotect_range: an OS write about to land in [addr, addr + len))
static void tt_unprotect(uint64_t addr, uint64_t len) {
    if (!len || !__atomic_load_n(&tt_nlive, __ATOMIC_RELAXED)) return;  // (under the read lock: every run made is seen)
    uint64_t end = tt_lo + tt_npages * TT_PAGE, a = addr < tt_lo ? tt_lo : addr, e = addr + len < addr ? end : addr + len;
    if (e > end) e = end;
    if (a >= e) return;
    __atomic_fetch_add(&tt_inflight, 1, __ATOMIC_SEQ_CST);
    uint32_t last = 0;
    for (uint64_t i = (a - tt_lo) / TT_PAGE, n = (e - tt_lo + TT_PAGE - 1) / TT_PAGE; i < n; i++) {
        uint32_t id = __atomic_load_n(&tt_page[i], __ATOMIC_SEQ_CST);
        if (id && id != last) tt_open(id, &tt_os_opens), last = id;
    }
    __atomic_fetch_sub(&tt_inflight, 1, __ATOMIC_SEQ_CST);
}

// ---- runs (GPU lock)
static bool tt_setup(void) {
    if (tt_state) return tt_state > 0;
    if (!g_mem_direct_lo) return false;  // (the heap not mapped yet, or imported: asked again later)
    const char *why = NULL;
    if (sysconf(_SC_PAGESIZE) != (long)TT_PAGE) why = "pages are not 4 KB";
    else if (g_watch_lo) why = "a watchpoint protects pages (SAVAGEWIND_WATCH_TRAP)";
    else if (!plat_write_trap_ready()) why = "SIGSEGV is not the runtime's handler";
    if (!why) {
        tt_lo = g_mem_direct_lo;
        tt_npages = (g_mem_direct_hi - g_mem_direct_lo) / TT_PAGE;
        size_t pt = tt_npages * sizeof *tt_page;
        void *p = mmap(NULL, pt + tt_npages / 8 + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        tt_runs = calloc(TT_RUNS, sizeof *tt_runs);
        if (p == MAP_FAILED || !tt_runs) why = "no memory for its tables";
        else tt_page = p, tt_cut = (uint8_t *)p + pt;
    }
    if (why) {
        tt_state = -1;
        LOG("[textrack] off: %s\n", why);
        return false;
    }
    long mmc = 65530;  // (the kernel's default)
    FILE *f = fopen("/proc/sys/vm/max_map_count", "r");
    if (f) {
        if (fscanf(f, "%ld", &mmc) != 1) mmc = 65530;
        fclose(f);
    }
    tt_cut_max = mmc >= (1l << 17) ? 32768 : (uint64_t)mmc / 4;  // (most of the mappings left to everything else)
    tt_verify = getenv("SAVAGEWIND_TEX_TRACK_VERIFY") && atoi(getenv("SAVAGEWIND_TEX_TRACK_VERIFY")) > 0;
    __atomic_store_n(&g_guest_unprotect, tt_unprotect, __ATOMIC_RELEASE);
    __atomic_store_n(&plat_write_trap, tt_fault, __ATOMIC_RELEASE);
    tt_state = 1;
    LOG("[textrack] on: heap %llx-%llx, %d runs at most, the mapping split at %llu places at most (vm.max_map_count %ld)%s\n",
        (unsigned long long)tt_lo, (unsigned long long)(tt_lo + tt_npages * TT_PAGE), TT_RUNS - 1,
        (unsigned long long)tt_cut_max, mmc, tt_verify ? ", every check it saves verified" : "");
    return true;
}

// Let-go runs' entries cleared and their slots freed, only while no opener is in flight (one running may still act on
// a run it found CLEAN before it was let go). One that starts after finds the run DEAD (its pages read-write already),
// the entry cleared, or a new run in the slot (its range set before its state, its state before its entries).
static void tt_flush(void) {
    if (!tt_limbo) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&tt_inflight, __ATOMIC_SEQ_CST)) return;
    while (tt_limbo) {
        uint32_t id = tt_limbo;
        Run *r = &tt_runs[id];
        tt_limbo = r->next;
        for (uint64_t i = (r->lo - tt_lo) / TT_PAGE, n = (r->hi - tt_lo) / TT_PAGE; i < n; i++)
            if (__atomic_load_n(&tt_page[i], __ATOMIC_RELAXED) == id) __atomic_store_n(&tt_page[i], 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&r->state, RUN_FREE, __ATOMIC_SEQ_CST);
        r->next = tt_free;
        tt_free = id;
    }
}

static uint32_t tt_slot(void) {  // a FREE slot (0: none)
    if (!tt_free) tt_flush();
    if (tt_free) {
        uint32_t id = tt_free;
        tt_free = tt_runs[id].next;
        return id;
    }
    return tt_used < TT_RUNS ? tt_used++ : 0;
}

// Its pages read-write, then DEAD, then on the let-go list. Written since its last check, its texture is hashed whole
// at its next one (the sample it goes back to is of older memory). A run whose pages stay read-only is kept as it is
// (orphaned): a write there still reaches tt_open, which tries again (and says so if it can't).
static void tt_let_go(uint32_t id) {
    Run *r = &tt_runs[id];
    TexBackend *b = r->b;
    if (b) b->track = 0;
    r->b = NULL;
    int tries = 0;
    while (mprotect((void *)(uintptr_t)r->lo, r->hi - r->lo, PROT_READ | PROT_WRITE) && ++tries < 3) {}
    if (tries == 3) {
        LOG("[textrack] %llx+%llx could not be made read-write again (%s): left to its next write\n", (unsigned long long)r->lo,
            (unsigned long long)(r->hi - r->lo), strerror(errno));
        return;
    }
    if (__atomic_exchange_n(&r->state, RUN_DEAD, __ATOMIC_SEQ_CST) != RUN_CLEAN && b) b->sample_hash ^= 1;
    __atomic_sub_fetch(&tt_nlive, 1, __ATOMIC_RELAXED);
    tt_bytes -= r->hi - r->lo;
    r->next = tt_limbo;
    tt_limbo = id;
}

static uint64_t tt_let_go_all(void) {  // (how many)
    uint64_t n = 0;
    for (uint32_t id = 1; id < tt_used; id++) {
        uint32_t s = __atomic_load_n(&tt_runs[id].state, __ATOMIC_ACQUIRE);
        if ((s == RUN_CLEAN || s == RUN_DIRTY) && tt_runs[id].b) tt_let_go(id), n++;
    }
    return n;
}

// CLEAN, then read-only: 1. 0: busy, left DIRTY and tried at a later check: the OS is writing into guest memory now, or
// an opener is in flight (one that read the state before this CLEAN could make the pages writable after the mprotect,
// the run CLEAN). -1: mprotect failed (made read-write again, a failed call may have done part of the range; no new
// runs from now on).
static int tt_protect(Run *r) {
    if (!guest_protect_trylock()) { tt_busy++; return 0; }
    __atomic_store_n(&r->state, RUN_CLEAN, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&tt_inflight, __ATOMIC_SEQ_CST)) {  // (after the store: one not seen here reads that CLEAN)
        __atomic_store_n(&r->state, RUN_DIRTY, __ATOMIC_SEQ_CST);
        guest_protect_unlock();
        tt_busy++;
        return 0;
    }
    bool ok = mprotect((void *)(uintptr_t)r->lo, r->hi - r->lo, PROT_READ) == 0;
    if (!ok) {
        int err = errno;
        mprotect((void *)(uintptr_t)r->lo, r->hi - r->lo, PROT_READ | PROT_WRITE);
        __atomic_store_n(&r->state, RUN_DIRTY, __ATOMIC_SEQ_CST);
        if (!tt_no_more) LOG("[textrack] mprotect %llx+%llx failed (%s): no more textures protected\n", (unsigned long long)r->lo,
                             (unsigned long long)(r->hi - r->lo), strerror(err));
        tt_no_more = 1;
    }
    guest_protect_unlock();
    return ok ? 1 : -1;
}

static uint64_t tt_edges(const Run *r) {  // the texture's bytes on pages it shares (before lo, from hi)
    uint64_t h = 0, end = r->addr + r->size;
    if (r->lo > r->addr) h = vk_hash_bytes((const void *)(uintptr_t)r->addr, r->lo - r->addr);
    if (end > r->hi) h = h * 0x9E3779B97F4A7C15ull ^ vk_hash_bytes((const void *)(uintptr_t)r->hi, end - r->hi);
    return h;
}

static inline bool cut_has(uint64_t i) { return tt_cut[i >> 3] >> (i & 7) & 1; }

int tex_track_check(TexBackend *b, uint64_t addr, uint64_t size) {
    uint32_t id = b->track;
    if (!id) return TT_SAMPLE;
    Run *r = &tt_runs[id];
    if (r->addr != addr || r->size != size) {  // (another texture's view of that memory: sampled, protected anew later)
        tt_let_go(id);
        return TT_SAMPLE;
    }
    if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != RUN_CLEAN) return TT_FULL;  // (written: tex_track_full next)
    if (tt_edges(r) != r->edge) {
        tt_edged++;
        return TT_FULL;
    }
    if (tt_verify) {
        tt_verified++;
        if (vk_hash_bytes((const void *)(uintptr_t)addr, size) != b->data_hash) {
            if (tt_verify_bad++ < 16)
                LOG("[textrack] verify: %llx+%llx (%ux%u fmt %d) changed with no trap, no end page changed\n",
                    (unsigned long long)addr, (unsigned long long)size, b->width, b->height, b->format);
            return TT_FULL;
        }
    }
    tt_skips++;
    return TT_SKIP;
}

// Right before textures.c hashes b's texture [addr, addr + size) whole: its whole pages made read-only first (written
// since: again), so the hash is of memory any later write shows in. Or its run let go, if it may not have one.
void tex_track_full(TexBackend *b, const NvnTexture *t, uint64_t addr, uint64_t size) {
    uint32_t id = b->track;
    if (id && (!OPT_ON(TEX_TRACK) || b->dynamic || tt_runs[id].addr != addr || tt_runs[id].size != size)) {
        tt_let_go(id);
        id = 0;
    }
    if (id) {
        Run *r = &tt_runs[id];
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != RUN_CLEAN) {
            uint64_t now = plat_now_ns();
            if (now - r->win_ns >= 1000000000ull) r->win_ns = now, r->win_n = 0;
            if (r->win_n >= TT_REARMS) {  // (written about every check: sampled from now on)
                b->track_off = true;
                tt_demoted++;
                tt_let_go(id);
                return;
            }
            int p = tt_protect(r);
            if (p < 0) { b->track_off = true; tt_let_go(id); }
            if (p <= 0) return;  // (busy: DIRTY, hashed whole again at its next check)
            r->win_n++;
            tt_rearms++;
        }
        r->edge = tt_edges(r);  // (after the protect: an end page written from now on differs at the next check)
        return;
    }
    if (!OPT_ON(TEX_TRACK) || b->dynamic || b->track_off || t->finalized || tt_no_more || g_watch_lo || !tt_setup()) return;
    uint64_t lo = (addr + TT_PAGE - 1) & ~(TT_PAGE - 1), hi = (addr + size) & ~(TT_PAGE - 1), end = tt_lo + tt_npages * TT_PAGE;
    if (hi <= lo || addr < tt_lo || addr + size > end || addr + size > g_mem_direct_hi || vk_gpu_stores_to(addr, addr + size)) {
        b->track_off = true;  // (no whole page of its own, outside the heap, or shaders store there: sampled as before)
        tt_refused++;
        return;
    }
    if (tt_gpu_hold) {  // (a shader stored where gw_note couldn't tell: nothing protected until the GPU has done it)
        if (vk_completed_seq() < tt_gpu_hold) return;
        tt_gpu_hold = 0;
    }
    uint64_t i0 = (lo - tt_lo) / TT_PAGE, i1 = (hi - tt_lo) / TT_PAGE;
    tt_flush();  // (let-go runs' entries cleared where it can)
    for (uint64_t i = i0; i < i1; i++) {
        uint32_t o = __atomic_load_n(&tt_page[i], __ATOMIC_RELAXED);
        if (!o) continue;
        uint32_t s = __atomic_load_n(&tt_runs[o].state, __ATOMIC_ACQUIRE);
        if (s == RUN_CLEAN || s == RUN_DIRTY) b->track_off = true;  // (another texture's run has its pages)
        tt_refused++;                                                // (a let-go one's entries: at a later check)
        return;
    }
    int cuts = !cut_has(i0) + !cut_has(i1);
    if (tt_ncut + cuts > tt_cut_max) {
        if (!tt_no_more) LOG("[textrack] the heap's mapping is split at %llu places: no more textures protected\n", (unsigned long long)tt_ncut);
        tt_no_more = 1;
        return;
    }
    if (!(id = tt_slot())) { tt_refused++; return; }
    Run *r = &tt_runs[id];
    r->lo = lo, r->hi = hi, r->b = b, r->addr = addr, r->size = size, r->win_ns = plat_now_ns(), r->win_n = 0;
    __atomic_store_n(&r->state, RUN_DIRTY, __ATOMIC_SEQ_CST);  // (published read-write: an opener only reopens it)
    for (uint64_t i = i0; i < i1; i++) __atomic_store_n(&tt_page[i], id, __ATOMIC_RELEASE);  // (tt_protect's CLEAN: seq_cst)
    b->track = id;
    __atomic_add_fetch(&tt_nlive, 1, __ATOMIC_RELAXED);
    tt_bytes += hi - lo;
    if (tt_protect(r) <= 0) {
        tt_let_go(id);
        return;
    }
    tt_cut[i0 >> 3] |= (uint8_t)(1u << (i0 & 7));
    tt_cut[i1 >> 3] |= (uint8_t)(1u << (i1 & 7));
    tt_ncut += cuts;
    tt_armed++;
    r->edge = tt_edges(r);
}

// One too big for textures.c's whole-hash budget (never refreshed by it): hashed whole anyway every 8 frames at most,
// to be protected, up to TT_BIG_MAX.
bool tex_track_wants(TexBackend *b, const NvnTexture *t, uint64_t size) {
    static uint64_t last;
    uint64_t f = vk_frame_counter();
    if (b->track || b->track_off || b->dynamic || t->finalized || size > TT_BIG_MAX || tt_state < 0 || tt_no_more ||
        f - last < 8)
        return false;
    last = f;
    return true;
}

void tex_track_drop(TexBackend *b) {
    if (b->track) tt_let_go(b->track);
}

// The runs with whole pages in [lo, hi) let go for good: shaders store there from now on (their end pages are hashed at
// every check anyway).
void tex_track_gpu_range(uint64_t lo, uint64_t hi) {
    if (tt_state <= 0 || !__atomic_load_n(&tt_nlive, __ATOMIC_RELAXED)) return;
    uint64_t end = tt_lo + tt_npages * TT_PAGE;
    if (lo < tt_lo) lo = tt_lo;
    if (hi > end) hi = end;
    if (lo >= hi) return;
    for (uint64_t i = (lo - tt_lo) / TT_PAGE, n = (hi - tt_lo + TT_PAGE - 1) / TT_PAGE; i < n; i++) {
        uint32_t id = __atomic_load_n(&tt_page[i], __ATOMIC_RELAXED);
        uint32_t s = id ? __atomic_load_n(&tt_runs[id].state, __ATOMIC_ACQUIRE) : RUN_FREE;
        if ((s == RUN_CLEAN || s == RUN_DIRTY) && tt_runs[id].b) {
            tt_runs[id].b->track_off = true;
            tt_gpu_drops++;
            tt_let_go(id);
        }
    }
}

void tex_track_gpu_unknown(void) {  // (the hold also before anything is protected: the switch may come on meanwhile)
    tt_gpu_hold = vk_pending_seq();
    if (__atomic_load_n(&tt_nlive, __ATOMIC_RELAXED)) tt_gpu_drops += tt_let_go_all();
}

void tex_track_reset(void) {
    if (tt_state <= 0) return;
    tt_let_go_all();
    for (int i = 0; tt_limbo && i < 100000; i++) {  // (the game's threads are stopped: no opener for long)
        tt_flush();
        if (tt_limbo) sched_yield();
    }
    memset(tt_cut, 0, tt_npages / 8 + 1);  // (the heap is mapped anew: one mapping again)
    tt_ncut = 0;
    tt_gpu_hold = 0;
    tt_no_more = 0;
}

void tex_track_frame(void) {
    if (tt_state == 0) return;
    if (__atomic_load_n(&tt_nlive, __ATOMIC_RELAXED)) {
        static unsigned n;
        const char *why = g_watch_lo ? "a watchpoint protects pages now (SAVAGEWIND_WATCH_TRAP)"
                          : !(++n & 255) && !plat_write_trap_ready() ? "SIGSEGV is no longer the runtime's handler" : NULL;
        if (!OPT_ON(TEX_TRACK) || why) tt_let_go_all();
        if (why && tt_state > 0) {  // (their traps would go elsewhere)
            tt_state = -1;
            LOG("[textrack] off: %s\n", why);
        }
    }
    tt_flush();
    static uint64_t t0, l_skips, l_rearms, l_edged, l_armed, l_demoted, l_gpu, l_busy, l_refused, l_traps, l_os, l_verified, l_bad;
    uint64_t now = plat_now_ns();
    if (!t0) t0 = now;
    if (now - t0 < 4000000000ull) return;
    double secs = (now - t0) / 1e9;
    t0 = now;
    uint64_t traps = __atomic_load_n(&tt_traps, __ATOMIC_RELAXED), os = __atomic_load_n(&tt_os_opens, __ATOMIC_RELAXED);
    if (tt_skips != l_skips || tt_armed != l_armed || traps != l_traps || tt_nlive) {
        char v[96] = "";
        if (tt_verify)
            snprintf(v, sizeof v, "; verify: %llu checked, %llu changed", (unsigned long long)(tt_verified - l_verified),
                     (unsigned long long)(tt_verify_bad - l_bad));
        LOG("[textrack] %.0f s: %d textures protected (%.1f MB, mapping split at %llu places); checks: %llu needed no hash, "
            "%llu hashed whole after a write, %llu after an end page changed; %llu protected anew; traps %llu (%.1f a s), "
            "opened for file reads %llu; let go: %llu written too often, %llu under shader stores; refused %llu, busy %llu%s\n",
            secs, __atomic_load_n(&tt_nlive, __ATOMIC_RELAXED), tt_bytes / 1048576.0, (unsigned long long)tt_ncut,
            (unsigned long long)(tt_skips - l_skips), (unsigned long long)(tt_rearms - l_rearms),
            (unsigned long long)(tt_edged - l_edged), (unsigned long long)(tt_armed - l_armed),
            (unsigned long long)(traps - l_traps), (traps - l_traps) / secs, (unsigned long long)(os - l_os),
            (unsigned long long)(tt_demoted - l_demoted), (unsigned long long)(tt_gpu_drops - l_gpu),
            (unsigned long long)(tt_refused - l_refused), (unsigned long long)(tt_busy - l_busy), v);
    }
    l_skips = tt_skips, l_rearms = tt_rearms, l_edged = tt_edged, l_armed = tt_armed, l_demoted = tt_demoted;
    l_gpu = tt_gpu_drops, l_busy = tt_busy, l_refused = tt_refused, l_traps = traps, l_os = os, l_verified = tt_verified;
    l_bad = tt_verify_bad;
}

void tex_track_stats(char *out, size_t n) {
    static uint64_t l_skips, l_rearms, l_traps;
    uint64_t traps = __atomic_load_n(&tt_traps, __ATOMIC_RELAXED);
    int live = __atomic_load_n(&tt_nlive, __ATOMIC_RELAXED);
    if (n > 1 && (live || tt_skips != l_skips || traps != l_traps))
        snprintf(out, n, ", tex track %d (no hash %llu, after writes %llu, traps %llu)", live,
                 (unsigned long long)(tt_skips - l_skips), (unsigned long long)(tt_rearms - l_rearms),
                 (unsigned long long)(traps - l_traps));
    l_skips = tt_skips, l_rearms = tt_rearms, l_traps = traps;
}

#else  // (Windows: the switch does nothing)
int tex_track_check(TexBackend *b, uint64_t addr, uint64_t size) { (void)b, (void)addr, (void)size; return TT_SAMPLE; }
void tex_track_full(TexBackend *b, const NvnTexture *t, uint64_t addr, uint64_t size) { (void)b, (void)t, (void)addr, (void)size; }
bool tex_track_wants(TexBackend *b, const NvnTexture *t, uint64_t size) { (void)b, (void)t, (void)size; return false; }
void tex_track_drop(TexBackend *b) { (void)b; }
void tex_track_frame(void) {}
void tex_track_gpu_range(uint64_t lo, uint64_t hi) { (void)lo, (void)hi; }
void tex_track_gpu_unknown(void) {}
void tex_track_reset(void) {}
void tex_track_stats(char *out, size_t n) { (void)out, (void)n; }
#endif
