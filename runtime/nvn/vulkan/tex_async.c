// Block-linear texture levels put in rows (tegra_deswizzle) by a few helper threads while the render thread goes on
// recording: the staging memory is only read by the GPU, so it has to be complete when the submission leaves, not when
// the copy is recorded. The idea is TotK Recomp's (MIT, valentderah/totk-pc-recomp).
//
// The render thread queues levels (tex_async_deswizzle) and waits for all of them (tex_async_drain, doing its share)
//   - before a submission that reads the staging memory (exec.c vk_submit_extra);
//   - before it writes guest memory itself, and at the end of each command list, from where on the game may write the
//     texels again (the places that wait for the motion vector thread: exec.c guest_copy_flush, backend_execute).
// SAVAGEWIND_TEX_ASYNC=<threads>, 0: none, every level on the render thread. By default 0 with fewer than 4 logical
// processors, 1 with 4 or 5, 2 with 6 or 7, 3 from 8.
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "../../perfcount.h"
#include "../../platform.h"
#include "../../prof.h"
#include "../../rt.h"
#include "../tegra.h"
#include "tex_async.h"

#define JOBS 256            // (power of two)
#define MIN_BYTES (16 << 10)  // smaller ones cost less than waking a thread

#if defined(__x86_64__)
#define RELAX() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define RELAX() __asm__ volatile("yield")
#else
#define RELAX() ((void)0)
#endif

typedef struct {
    const uint8_t *src;
    uint8_t *dst;
    uint32_t wb, hb, d, bpb, bh, bd;
} TexJob;
static TexJob jobs[JOBS];
static _Atomic uint32_t head, next, done;  // queued (render thread), taken, finished; they only grow
static _Atomic uint32_t drained;           // everything before it is finished
static int nthreads = -1;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;

static bool run_one(void) {
    uint32_t i = atomic_load(&next);
    do {
        if (i == atomic_load(&head)) return false;
    } while (!atomic_compare_exchange_weak(&next, &i, i + 1));
    TexJob j = jobs[i & (JOBS - 1)];
    tegra_deswizzle(j.src, j.dst, j.wb, j.hb, j.d, j.bpb, j.bh, j.bd);
    atomic_fetch_add_explicit(&done, 1, memory_order_release);
    return true;
}

static void *worker(void *arg) {
    (void)arg;
    prof_thread_name("texture rows");
    for (;;) {
        if (run_one()) continue;
        pthread_mutex_lock(&mu);
        while (atomic_load(&next) == atomic_load(&head)) pthread_cond_wait(&cv, &mu);
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

static void start(void) {
    const char *e = getenv("SAVAGEWIND_TEX_ASYNC");
    int cpus = plat_cpu_count(), want = e ? atoi(e) : cpus < 4 ? 0 : cpus < 6 ? 1 : cpus < 8 ? 2 : 3;
    if (want > 8) want = 8;
    nthreads = 0;
    for (int i = 0; i < want; i++) {
        pthread_t th;
        if (pthread_create(&th, NULL, worker, NULL)) break;
        pthread_detach(th);
        nthreads++;
    }
    LOG("[vk] texture rows: %d helper threads\n", nthreads);
}

bool tex_async_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb,
                         uint32_t bh_log2, uint32_t bd_log2) {
    if (nthreads < 0) start();
    if (!nthreads || (uint64_t)wb * hb * d * bpb < MIN_BYTES) return false;
    uint32_t h = atomic_load_explicit(&head, memory_order_relaxed);
    if (h - drained >= JOBS) tex_async_drain();
    jobs[h & (JOBS - 1)] = (TexJob){src, dst, wb, hb, d, bpb, bh_log2, bd_log2};
    pthread_mutex_lock(&mu);  // (held: a worker can't miss it between its check and its wait)
    atomic_store(&head, h + 1);
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    return true;
}

// (Also called by the game's thread, for the copies back of a fence it waited for (exec.c readbacks_apply), while the
// render thread may be queueing: head is read again each time. Against the head it had at first, a level queued and
// finished meanwhile took done past it, and the wait never ended.)
void tex_async_drain(void) {
    uint32_t h = atomic_load_explicit(&head, memory_order_relaxed);
    if (drained == h) return;
    SW_ZONE("texture rows wait");
    uint64_t t0 = plat_now_ns();
    while (run_one()) {}
    while (atomic_load_explicit(&done, memory_order_acquire) != (h = atomic_load(&head))) RELAX();
    drained = h;
    perfcount_add(PC_TEX_ROWS_NS, plat_now_ns() - t0);
}
