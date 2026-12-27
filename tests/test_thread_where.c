// The thread dump's host stacks (runtime/sampler.c sampler_thread_where) over threads that come and go: a new thread can
// get an ended one's handle value, and its stack must not be looked up by that (#1841: the game crashed in the dump).
#include <stdio.h>

#ifndef _WIN32
int main(void) { return printf("test_thread_where: Windows only\n"), 0; }
#else
#include "../runtime/sampler.c"

bool dispatch_host_fn(uintptr_t pc, uint64_t *guest, uintptr_t *off) { return (void)pc, (void)guest, (void)off, false; }
int kernel_running_threads(pthread_t *host, uint32_t *handle, uint64_t *entry, int max) { return (void)host, (void)handle, (void)entry, (void)max, 0; }
uint64_t renderer_present_count(void) { return 0; }
uint64_t plat_now_ns(void) { return 0; }
void plat_sleep_until_ns(uint64_t t) { (void)t; }
uint64_t rt_log_bytes;
void rt_log_capped(void) {}

static atomic_int stop;
static void *wait_main(void *arg) {
    while (atomic_load(&stop) != (int)(intptr_t)arg) Sleep(1);
    return NULL;
}

int main(void) {
    HANDLE seen[4096];
    int nseen = 0, again = 0;
    char where[512];
    for (int i = 1; i <= 400; i++) {
        pthread_t a;
        if (pthread_create(&a, NULL, wait_main, (void *)(intptr_t)i)) return printf("no thread\n"), 1;
        HANDLE h = (HANDLE)pthread_gethandle(a);
        for (int k = 0; k < nseen; k++) if (seen[k] == h) { again++; break; }
        seen[nseen++] = h;
        Sleep(1);
        if (sampler_thread_where(a, where, sizeof where) < 2) return printf("thread %d: no stack (%s)\n", i, where), 1;
        atomic_store(&stop, i);
        pthread_join(a, NULL);
    }
    if (!again) return printf("no handle value came again: nothing tested\n"), 1;
    printf("test_thread_where: OK (%d of 400 threads had an ended one's handle value)\n", again);
    return 0;
}
#endif
