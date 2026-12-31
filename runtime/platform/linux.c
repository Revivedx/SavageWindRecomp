// Linux host layer (runtime/platform.h). x86-64 and aarch64.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <dirent.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "../gamelib.h"
#include "../platform.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// ---- guest address space
// Everything readable/writable from the start, like macOS: the guest maps at 4K granularity, and untouched pages
// cost nothing (MAP_NORESERVE: the 12 GB window doesn't count against overcommit).
bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }  // (kernels before 4.17: just a hint)
    return true;
}

// Fresh zero pages over the whole window (the old ones are released at once).
long plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, size_t max) { return -1; }  // (not tracked)
int plat_any_written(uint64_t addr, uint64_t size) { return -1; }

bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    return mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                -1, 0) == (void *)(uintptr_t)lo;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

bool plat_committed_range(uint64_t addr, uint64_t end, uint64_t *a, uint64_t *e) {  // (the whole window is backed)
    if (addr >= end) return false;
    *a = addr, *e = end;
    return true;
}

void plat_decommit(uint64_t addr, uint64_t size) {
    uint64_t a = (addr + 0xFFF) & ~0xFFFull, e = (addr + size) & ~0xFFFull;  // (whole pages inside the range only)
    if (e > a) madvise((void *)(uintptr_t)a, e - a, MADV_DONTNEED);  // (private anonymous memory: freed, reads as zero)
}

uint64_t plat_thread_cpu_ns(pthread_t th) {
    clockid_t c;
    struct timespec ts;
    if (pthread_getcpuclockid(th, &c) || clock_gettime(c, &ts)) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

uint64_t plat_memory_free(void) {
    char line[128];
    unsigned long long kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "MemAvailable: %llu", &kb) == 1) break;
    if (f) fclose(f);
    return kb << 10;
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

void plat_wait_until_ns(uint64_t t) { plat_sleep_until_ns(t); }  // (clock_nanosleep doesn't spin)

int plat_cpu_count(void) {
    cpu_set_t s;
    if (sched_getaffinity(0, sizeof s, &s) == 0 && CPU_COUNT(&s) > 0) return CPU_COUNT(&s);
    return SDL_GetNumLogicalCPUCores();
}

// The lowest logical processor of cpu's core (its SMT siblings) that the process may run on.
static int core_first(int cpu, const cpu_set_t *all) {
    char path[96], list[256];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    FILE *f = fopen(path, "r");
    if (!f) return cpu;
    bool got = fgets(list, sizeof list, f) != NULL;
    fclose(f);
    int first = cpu;
    for (char *p = list; got && *p && *p != '\n';) {  // "0,8" or "0-1"
        char *end;
        long a = strtol(p, &end, 10), b = a;
        if (end == p) break;
        if (*end == '-') b = strtol(end + 1, &end, 10);
        for (long i = a; i <= b && i < CPU_SETSIZE; i++)
            if (i < first && CPU_ISSET((int)i, all)) first = (int)i;
        p = *end == ',' ? end + 1 : end;
    }
    return first;
}

int plat_core_count(void) {
    cpu_set_t all;
    if (sched_getaffinity(0, sizeof all, &all)) return 0;
    int cores = 0;
    for (int c = 0; c < CPU_SETSIZE; c++)
        if (CPU_ISSET(c, &all) && core_first(c, &all) == c) cores++;
    return cores;
}

// SAVAGEWIND_ONE_PER_CORE=1: one logical processor per physical core, as on Windows (runtime/platform/windows.c): the
// first of each core's SMT siblings within the process's affinity, set on every thread the process has so far (later
// ones inherit it).
void plat_cpu_placement(void) {
    cpu_set_t all, one;
    if (sched_getaffinity(0, sizeof all, &all)) return;
    CPU_ZERO(&one);
    int logical = CPU_COUNT(&all), cores = 0;
    for (int c = 0; c < CPU_SETSIZE; c++)
        if (CPU_ISSET(c, &all) && core_first(c, &all) == c) CPU_SET(c, &one), cores++;
    const char *x = getenv("SAVAGEWIND_ONE_PER_CORE");
    bool on = cores && x && atoi(x) != 0;
    fprintf(stderr, "[cpu] %d cores, %d logical processors: %s\n", cores, logical,
            on ? "one logical processor per core" : "all logical processors");
    if (!on || cores == logical) return;
    DIR *d = opendir("/proc/self/task");
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.') sched_setaffinity((pid_t)atoi(e->d_name), sizeof one, &one);
    if (d) closedir(d);
}

// Real-time scheduling where the user may have it (rtkit / limits.conf), else just a higher priority: keeps the
// vsync thread on time while the guest threads load every core.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -10);  // (per thread on Linux; fails quietly without CAP_SYS_NICE)
}

void plat_thread_elevate(void) {}
void plat_thread_background(void) { setpriority(PRIO_PROCESS, (id_t)gettid(), 5); }

// ---- process
// stdout / stderr go to savagewind.log in the data folder (runtime/paths.h; rt_paths_init runs later, so the same rule
// is applied here). Processes started by this one (the start screen re-executing itself for the game) append to the
// same log. Started from a terminal (how players set SAVAGEWIND_* switches for a test) the log is shown there too:
// before, the terminal had it instead of the file, and players attached an older savagewind.log (#527). The file is
// written directly, so a crash's last lines are in it; a thread copies what it gets to the terminal, whose descriptor
// stays open across the re-exec (SAVAGEWIND_LOG_ECHO_FD). In a development tree (an extracted/ folder here) stderr
// stays where it goes.
static char g_log_path[1024];
static off_t g_echo_from;  // (where this process's part of the log starts)

static void *log_echo_thread(void *arg) {
    int out = (int)(intptr_t)arg, in = open(g_log_path, O_RDONLY);
    if (in < 0) return NULL;
    lseek(in, g_echo_from, SEEK_SET);  // (this process's part: the start screen's part was shown by it)
    char buf[8192];
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        if (n > 0) { if (write(out, buf, (size_t)n) < 0) break; continue; }
        usleep(100000);
    }
    close(in);
    return NULL;
}

// A launcher that starts this with --prepare (runtime/main.c) reads its progress lines from stdout: stdout stays where
// it is, and only stderr goes to the log. plat_init runs before main() looks at its arguments.
static bool prepare_asked(void) {
    char args[4096];
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) return false;
    size_t n = fread(args, 1, sizeof args - 1, f);
    fclose(f);
    args[n] = 0;
    for (size_t i = 0; i < n; i += strlen(args + i) + 1)
        if (!strcmp(args + i, "--prepare")) return true;
    return false;
}

static void log_to_file(void) {
    char dir[900];
    const char *env = getenv("SAVAGEWIND_DATA_ROOT"), *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    struct stat st;
    if (env && *env) snprintf(dir, sizeof dir, "%s", env);
    else if (stat("extracted", &st) == 0 && S_ISDIR(st.st_mode)) return;  // dev mode: wherever stderr goes already
    else if (xdg && *xdg == '/') snprintf(dir, sizeof dir, "%s/savagewind", xdg);
    else snprintf(dir, sizeof dir, "%s/.local/share/savagewind", home && *home ? home : "/tmp");
    for (char *c = dir + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(dir, 0755); *c = '/'; }
    mkdir(dir, 0755);
    snprintf(g_log_path, sizeof g_log_path, "%s/savagewind.log", dir);
    bool append = getenv("SAVAGEWIND_LOG_APPEND") != NULL;
    if (!append) {  // the last run's log stays as savagewind.prev.log: opening again after a failed setup kept nothing of it
        char prev[1100];
        snprintf(prev, sizeof prev, "%s/savagewind.prev.log", dir);
        rename(g_log_path, prev);
    }
    const char *e = getenv("SAVAGEWIND_LOG_ECHO_FD");
    bool quiet = getenv("SAVAGEWIND_LOG_QUIET") != NULL;  // (savagewind <command>: its own output only, runtime/cli.h)
    int echo = !quiet && e && isatty(atoi(e)) ? atoi(e) : -1;
    if (echo < 0 && !quiet && isatty(STDERR_FILENO) && (echo = dup(STDERR_FILENO)) >= 0) {  // (no close-on-exec: kept by the game)
        char fd[16];
        snprintf(fd, sizeof fd, "%d", echo);
        setenv("SAVAGEWIND_LOG_ECHO_FD", fd, 1);
        dprintf(echo, "[log] written to %s and shown here\n", g_log_path);
    }
    if (!freopen(g_log_path, append ? "a" : "w", stderr)) { g_log_path[0] = 0; return; }
    setvbuf(stderr, NULL, _IONBF, 0);  // (reopened, stderr was buffered: lines lost at the re-exec, or in a crash)
    if (!prepare_asked()) dup2(STDERR_FILENO, STDOUT_FILENO);
    setenv("SAVAGEWIND_LOG_APPEND", "1", 1);
    g_echo_from = lseek(STDERR_FILENO, 0, SEEK_END);
    pthread_t t;
    if (echo >= 0 && pthread_create(&t, NULL, log_echo_thread, (void *)(intptr_t)echo) == 0) pthread_detach(t);
}

// The recompiled game code is built for a target this CPU runs (runtime/gamelib.h): say so instead of crashing with an
// illegal instruction on a CPU too old for any.
static void require_cpu(void) {
    const char *need = gamelib_cpu_problem();
    if (!need) return;
    fprintf(stderr, "FATAL: Savage Wind needs %s.\n", need);
    exit(1);
}

// malloc's memory on 2 MB pages. glibc grows the heap of each thread's arena a page at a time, so the kernel never gets
// to back it with a huge page, even where transparent huge pages are on for everything (SteamOS): on a Steam Deck
// some 500 MB of the runtime's own memory (the translation thread's caches, the Vulkan driver's command buffers) sat on
// 4 KB pages, with 60,000 data-TLB misses a frame on the render thread. With glibc.malloc.hugetlb=1 the heaps grow
// 2 MB at a time. Measured there at Hyrule Castle, native resolution, two starts each way: the render thread 37.4 ->
// 35.4 million cycles a frame (-5.3%), the recorder thread 16.2 -> 15.8 (-2.6%), 73.8 -> 75.6 frames a second; 1,370
// of the process's 1,500 MB are then on huge pages (365 of 1,350 before), 150 MB more resident.
// glibc reads the tunable when the process starts, so this sets it and starts the program again in place, once (the
// second start finds it set). SAVAGEWIND_MALLOC_HUGE=0: not.
static void malloc_huge(void) {
    const char *off = getenv("SAVAGEWIND_MALLOC_HUGE"), *t = getenv("GLIBC_TUNABLES");
    if ((off && !strcmp(off, "0")) || (t && strstr(t, "glibc.malloc.hugetlb"))) return;
    char buf[1024];
    if (snprintf(buf, sizeof buf, "%s%sglibc.malloc.hugetlb=1", t ? t : "", t && *t ? ":" : "") >= (int)sizeof buf) return;
    if (setenv("GLIBC_TUNABLES", buf, 1) != 0) return;
    plat_exec(NULL);  // (returns only when it failed: on with the memory as it was)
}

void plat_init(void) {
    malloc_huge();
    log_to_file();
    require_cpu();
}

// (inside an AppImage: the binary in its mount, which stays mounted while this process lives - re-exec included)
const char *plat_log_path(void) { return g_log_path; }

bool plat_same_program_running(void) { return false; }  // (asked for what only NVIDIA's Windows driver was seen to do)

bool plat_exe_path(char *buf, size_t size) {
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    return true;
}

// Our own command line, from /proc/self/cmdline (NUL-separated).
static char **self_argv(void) {
    static char buf[32768];
    static char *argv[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return NULL;
    buf[n] = 0;
    int k = 0;
    for (char *p = buf; p < buf + n && k < 255; p += strlen(p) + 1) argv[k++] = p;
    argv[k] = NULL;
    return argv;
}

void plat_exec(char *const argv[]) {
    if (argv) { execvp(argv[0], argv); return; }
    char path[4096];
    char **av = self_argv();
    if (av && plat_exe_path(path, sizeof path)) execv(path, av);
}

void plat_exec_wait(char *const argv[]) { plat_exec(argv); }  // (exec keeps the exit status)

// ---- diagnostics
// Exported symbols only (the Makefile links with -rdynamic); frames in the generated code are left to the caller,
// which maps them to guest functions (runtime/dispatch.c). Static runtime functions come out as the nearest guest
// function, so backtrace lines also give the offset in the executable (addr2line -fe savagewind <offset>).
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_sname) return NULL;
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

// Fatal error without a terminal: say so in a message box rather than vanishing (the details are in the log).
void plat_fatal_notice(void) {
    if (!g_log_path[0] || getenv("SAVAGEWIND_PREPARE_PROGRESS")) return;  // (--prepare's shaders: nobody to press OK)
    fflush(stderr);
    char text[2000];
    // (the GPU out of memory, vk.h VK_CHECK: the reason a player can act on, #117; no usable GPU, device.c
    // pick_device: its line names each GPU found and what its driver lacks)
    bool oom = false;
    static char gpu[700], damaged[700];
    gpu[0] = damaged[0] = 0;
    FILE *f = fopen(g_log_path, "rb");
    if (f) {
        static char tail[8192];
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, sz > (long)sizeof tail - 1 ? sz - (long)sizeof tail + 1 : 0, SEEK_SET);
        tail[fread(tail, 1, sizeof tail - 1, f)] = 0;
        fclose(f);
        oom = strstr(tail, "FATAL: the GPU ran out of memory") != NULL;
        const char *bad = strstr(tail, "FATAL: your game files have a damaged copy");  // (fs_damaged_note, a bad dump)
        const char *checked = strstr(tail, "FATAL: A game file is damaged:");
        if (checked) bad = checked;
        if (bad) {
            bad += 7;
            size_t n = strcspn(bad, "\n");
            snprintf(damaged, sizeof damaged, "\n\nIt stopped because %.*s", (int)(n < 600 ? n : 600), bad);
        }
        const char *g = bad ? NULL : strstr(tail, "FATAL: no usable GPU.");
        if (g) {
            size_t n = strcspn(g, "\n");
            snprintf(gpu, sizeof gpu, "\n\n%.*s", (int)(n < 600 ? n : 600), g);
        }
    }
    snprintf(text, sizeof text, "Savage Wind stopped because of an error.%s%s%s%s\n\nDetails: %s", damaged, gpu,
             gpu[0] ? "\n\nSavage Wind needs a graphics driver with Vulkan 1.3, or with Vulkan 1.2 and these extensions: VK_KHR_dynamic_rendering, VK_KHR_synchronization2, VK_EXT_extended_dynamic_state and VK_EXT_extended_dynamic_state2. Update Mesa or the "
                      "driver for the graphics card named above. If its newest driver still lacks them, that card cannot "
                      "run Savage Wind."
                    : "",
             oom ? "\n\nThe graphics card ran out of memory. Integrated graphics share the PC's RAM, and Savage Wind keeps "
                   "the game's 3 GB of memory available to the GPU: with integrated graphics it needs 16 GB of RAM. Close "
                   "other programs and lower Video > Shadow resolution and the upscaler quality."
                 : "",
             g_log_path);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Savage Wind", text, NULL);
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

void plat_print_backtrace(void) {
    void *bt[64];
    int n = backtrace(bt, 64);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s && ours) fprintf(stderr, "  #%-2d %016llx %s+%llx (savagewind+%llx)\n", i, (unsigned long long)pc, s,
                               (unsigned long long)off, (unsigned long long)moff);
        else if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s)\n", i, (unsigned long long)pc, s, (unsigned long long)off, mod);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
#if defined(__aarch64__)
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
#else
    // x86-64 has no link register: report the return address on top of the stack (valid at function entry)
    uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP], sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], lr = 0;
    if (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull)) lr = *(uint64_t *)(uintptr_t)sp;
#endif
    bool (*trap)(uint64_t) = __atomic_load_n(&plat_write_trap, __ATOMIC_ACQUIRE);  // (opt tex_track: texture pages)
#if defined(__x86_64__)
    bool write = (uc->uc_mcontext.gregs[REG_ERR] & 0x12) == 2;  // (page-fault error code: bit 1 write, 4 instruction fetch)
#else
    bool write = true;  // (not looked up here: the hook gives up on a fault that keeps coming back)
#endif
    if (trap && sig == SIGSEGV && si->si_code == SEGV_ACCERR && write && trap(fa)) return;
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

bool (*plat_write_trap)(uint64_t addr);

bool plat_write_trap_ready(void) {
    struct sigaction cur;
    return sigaction(SIGSEGV, NULL, &cur) == 0 && (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == crash_handler;
}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

// ---- child processes
#include <ftw.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log, bool background) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log_path ? log_path : "/dev/null",
                                     O_WRONLY | O_CREAT | (append_log ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;  // (its own process group: plat_proc_kill ends what it starts, e.g. a compiler's own child)
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    // The child's environment without LD_PRELOAD: Steam sets it to its x86 overlay libraries, which an aarch64 swgen or
    // compiler cannot load, and ld.so then prints "wrong ELF class" into the output the launcher shows as the error
    // (#413). None of these children (the generator, the compilers) needs the overlay.
    size_t n = 0;
    while (environ[n]) n++;
    char **env = malloc((n + 1) * sizeof *env);
    size_t k = 0;
    for (size_t i = 0; env && i < n; i++)
        if (strncmp(environ[i], "LD_PRELOAD=", 11)) env[k++] = environ[i];
    if (env) env[k] = NULL;
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, env ? env : environ);
    free(env);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    if (!rc && background) setpriority(PRIO_PGRP, (id_t)pid, 5);
    return rc ? 0 : (PlatProc)pid;
}

// Another program on its own (platform.h): its own session (it stays when this process and its group end), stdin and
// output to /dev/null
bool plat_start_program(const char *const argv[]) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
#ifdef POSIX_SPAWN_SETSID
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
#else
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
#endif
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0;
}

void plat_proc_kill(PlatProc p) {
    kill(-(pid_t)p, SIGKILL);
    waitpid((pid_t)p, NULL, 0);
}

int plat_proc_wait(PlatProc p, bool block) {
    int st = 0;
    pid_t r = waitpid((pid_t)p, &st, block ? 0 : WNOHANG);
    if (r == 0) return -1;
    if (r < 0) return 255;
    return WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + (WTERMSIG(st) & 127) : 255;  // (as a shell: 137 = killed)
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }

bool plat_file_flush(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

// End the process at once, skipping the library teardown: as on Windows, the GPU driver's threads crashed in exit()
// while the game's threads still submitted work.
int plat_exit_status;
void plat_terminate(void) { _exit(plat_exit_status); }

bool plat_guest_sparse_heap_enabled(void) { return false; }

void plat_accessibility_shortcuts(bool allow) { (void)allow; }  // (Windows only)
