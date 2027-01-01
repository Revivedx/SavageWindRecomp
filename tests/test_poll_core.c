// The game's main loop looks for messages without ever sleeping until it draws its first frame, on the core of the thread
// that loads the game and at its priority (#1991): that thread gets the core at a poll that finds nothing, not only
// when the main loop happens to block. After the first present, and to a thread of a worse priority, a poll gives nothing.
#include "../runtime/kernel.c"

int g_opt[OPT_COUNT], g_prof_on;
uint32_t g_prof_gen;
int plat_cpu_count(void) { return 1; }
int plat_core_count(void) { return 1; }
uint64_t plat_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
void rt_fatal(const char *fmt, ...) { fputs(fmt, stderr); exit(1); }

static atomic_bool loaded;
static void *loader(void *p) {
    t_cur = p;
    core_acquire(t_cur);
    atomic_store(&loaded, true);
    core_release(t_cur);
    return NULL;
}

// Polls of the main loop until the loading thread had the core, -1: never in 20000
static int polls(int main_prio, int loader_prio, bool presented) {
    static KThread a, b;
    memset(&a, 0, sizeof a), memset(&b, 0, sizeof b);
    a.prio = main_prio, b.prio = loader_prio, a.core_held = b.core_held = a.core_waiting = b.core_waiting = -1;
    kcond_init(&a.core_cv), kcond_init(&b.core_cv);
    atomic_store(&loaded, false);
    atomic_store(&g_frame_thread, NULL);
    t_cur = &a;
    if (presented) kernel_frame_thread();
    core_acquire(&a);
    uint32_t h = kernel_create_event(NULL);
    uint64_t handle = h;
    pthread_t th;
    pthread_create(&th, NULL, loader, &b);
    while (!__atomic_load_n(&g_cores[0].nwaiting, __ATOMIC_ACQUIRE)) usleep(1000);
    int n = -1;
    for (int i = 1; i <= 20000 && n < 0; i++) {
        Cpu c = {0};
        c.x[1] = (uint64_t)(uintptr_t)&handle, c.x[2] = 1, c.x[3] = 0;
        rt_svc(&c, 0x18, 0);
        if ((uint32_t)c.x[0] != R_TIMEOUT) exit(2);
        if (atomic_load(&loaded)) n = i;
    }
    core_release(&a);
    pthread_join(th, NULL);
    return n;
}

int main(void) {
    for (int i = 0; i < OPT_COUNT; i++) g_opt[i] = 1;
    int same = polls(44, 44, false), after = polls(44, 44, true), worse = polls(44, 45, false);
    printf("polls until the loading thread had the core: %d; after the first present %d, a worse priority %d\n", same, after, worse);
    if (same != 1 || after != -1 || worse != -1) { puts("FAIL"); return 1; }
    puts("poll core: PASS");
    return 0;
}
