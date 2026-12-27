// Texture rows by helper threads (runtime/nvn/vulkan/tex_async.c): tex_async_drain from two threads. The render thread
// queues levels and waits for them; the game's thread waits too, for the copies back of a fence (exec.c
// readbacks_apply). A level queued and finished during that second wait once left it waiting for ever.
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include "../runtime/nvn/vulkan/tex_async.c"

// what tex_async.c needs of the runtime
_Atomic uint64_t g_perfcount[PC_COUNT];
uint32_t g_prof_gen;
int g_prof_on;
uint64_t rt_log_bytes;
void rt_log_capped(void) { }
uint32_t prof_register(ProfSite *s) { (void)s; return 0; }
void prof_put_gen(uint32_t gen, uint32_t kind, uint32_t site, uint64_t t0, uint64_t t1, uint64_t val) {
    (void)gen, (void)kind, (void)site, (void)t0, (void)t1, (void)val;
}
void prof_thread_name(const char *name) { (void)name; }
int plat_cpu_count(void) { return 8; }
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void tegra_deswizzle(const uint8_t *src, uint8_t *dst, uint32_t wb, uint32_t hb, uint32_t d, uint32_t bpb, uint32_t bh_log2,
                     uint32_t bd_log2) {
    (void)bh_log2, (void)bd_log2;
    memcpy(dst, src, (size_t)wb * hb * d * bpb);
}

static uint8_t src[MIN_BYTES], dst[6][MIN_BYTES];
static _Atomic int stop;
static _Atomic uint64_t waits;

static void *game_thread(void *arg) {
    (void)arg;
    while (!stop) {
        tex_async_drain();
        waits++;
        for (int i = 0; i < 500; i++) RELAX();
    }
    return NULL;
}

int main(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, game_thread, NULL)) return 1;
    uint64_t t0 = plat_now_ns(), seen_at = t0, seen = 0, rounds = 0;
    for (uint64_t now = t0; now - t0 < 4000000000ull; now = plat_now_ns()) {
        memset(src, (int)rounds, sizeof src);
        for (int k = 0; k < 6; k++)
            if (!tex_async_deswizzle(src, dst[k], 128, sizeof src / 512, 1, 4, 0, 0)) { printf("FAIL: not queued\n"); return 1; }
        tex_async_drain();
        for (int k = 0; k < 6; k++)
            if (memcmp(dst[k], src, sizeof src)) { printf("FAIL: a level is not whole after the wait\n"); return 1; }
        rounds++;
        if (waits != seen) seen = waits, seen_at = now;
        else if (now - seen_at > 1000000000ull) {
            printf("FAIL: the second thread has waited for 1 s (after %llu waits)\n", (unsigned long long)seen);
            return 1;
        }
    }
    stop = 1;
    pthread_join(t, NULL);
    printf("tex_async: %llu rounds, %llu waits on a second thread: ok\n", (unsigned long long)rounds, (unsigned long long)waits);
    return 0;
}
