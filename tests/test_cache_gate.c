// runtime/nvn/vulkan/cache_gate.h: a copy never overlaps a compile, gets its turn under constant compiles when it holds
// them back, and gives up on one that never ends.
#include "nvn/vulkan/cache_gate.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static CacheGate gate = CACHE_GATE_INIT;
static _Atomic int inside, compiles;
static _Atomic bool copying, stop;

static void *compiler(void *arg) {
    unsigned n = (unsigned)(size_t)arg;
    while (!atomic_load(&stop)) {
        cache_gate_enter(&gate);
        atomic_fetch_add(&inside, 1);
        CHECK(!atomic_load(&copying));
        usleep(200 + (n = n * 1103515245u + 12345u) / 65536 % 800);
        CHECK(!atomic_load(&copying));
        atomic_fetch_sub(&inside, 1);
        atomic_fetch_add(&compiles, 1);
        cache_gate_leave(&gate);
    }
    return NULL;
}

static void copy(void) {
    atomic_store(&copying, true);
    CHECK(!atomic_load(&inside));
    usleep(500);
    CHECK(!atomic_load(&inside));
    atomic_store(&copying, false);
    cache_gate_copied(&gate);
}

static void *copier(void *arg) {  // (a second one, as the saver thread beside setup: it may never find a free moment)
    (void)arg;
    while (!atomic_load(&stop))
        if (cache_gate_copy(&gate, 5, false)) copy();
    return NULL;
}

int main(void) {
    pthread_t th[12], c;
    for (size_t i = 0; i < 12; i++) pthread_create(&th[i], NULL, compiler, (void *)(i + 1));
    pthread_create(&c, NULL, copier, NULL);
    for (int i = 0; i < 300; i++) {
        CHECK(cache_gate_copy(&gate, 5000, true));  // (12 threads compiling without a pause: still its turn)
        copy();
        usleep(1000);
    }
    int n = atomic_load(&compiles);
    CHECK(n > 0);
    for (int i = 0; i < 200 && atomic_load(&compiles) == n; i++) usleep(10000);
    CHECK(atomic_load(&compiles) > n);  // (and they went on)
    atomic_store(&stop, true);
    for (int i = 0; i < 12; i++) pthread_join(th[i], NULL);
    pthread_join(c, NULL);

    cache_gate_enter(&gate);  // a compile the driver never gives back
    CHECK(!cache_gate_copy(&gate, 50, true));
    CHECK(!cache_gate_copy(&gate, 50, false));
    cache_gate_enter(&gate);  // (others aren't left waiting)
    cache_gate_leave(&gate);
    cache_gate_leave(&gate);
    CHECK(cache_gate_copy(&gate, 50, false));
    cache_gate_copied(&gate);
    printf("cache gate: ok (%d compiles)\n", n);
    return 0;
}
