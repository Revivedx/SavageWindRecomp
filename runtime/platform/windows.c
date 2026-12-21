// Windows host layer (runtime/platform.h).
#include <windows.h>
#include <wingdi.h>
#include <wchar.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <shellapi.h>
#include <intrin.h>
#include <timeapi.h>
#include <objbase.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <dxgi.h>
#include <io.h>

#include "../gamelib.h"
#include "../platform.h"
#include "../settings.h"

// Hybrid laptops: the dedicated GPU. NVIDIA's Optimus driver can hide its GPU from a program it runs on the
// integrated one (an RTX 3050 laptop ran on its Intel GPU whatever the Windows and NVIDIA settings said, #415); AMD's
// switchable graphics read the second export. The executable's own exports, read when it starts. The GPU setting
// (SAVAGEWIND_GPU, Options) still picks another one.
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

// ---- guest address space
// The window is reserved up front and committed per region (plat_commit from the loader / kernel). Anything
// the guest touches outside a committed region is committed on its first access by the exception handler
// below, so the window behaves like macOS's all-RW reservation. The OS itself (ReadFile into a guest buffer)
// does not fault: such buffers must be inside committed regions.
static uint64_t g_lo, g_hi;
#define COMMIT_CHUNK 0x10000ull
static bool sparse_heap_enabled;
static bool sparse_heap_configured;

static bool guest_page_allows_access(DWORD protect, ULONG_PTR access) {
    if (protect & PAGE_GUARD) return false;
    protect &= 0xFF;
    if (access == 1)
        return protect == PAGE_READWRITE || protect == PAGE_WRITECOPY ||
               protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
    if (access == 8)
        return protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
               protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
    return protect == PAGE_READONLY || protect == PAGE_READWRITE || protect == PAGE_WRITECOPY ||
           protect == PAGE_EXECUTE_READ || protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
}

bool plat_guest_sparse_heap_enabled(void) {
    return sparse_heap_configured && sparse_heap_enabled;
}

void plat_guest_sparse_heap_configure(bool auto_on) {
    const char *override = getenv("SAVAGEWIND_VK_SPARSE_HEAP");
    if (override)
        sparse_heap_enabled = !strcmp(override, "1");
    else
        sparse_heap_enabled = g_settings.sparse_heap == SPARSE_HEAP_ON ||
                              (g_settings.sparse_heap == SPARSE_HEAP_AUTO && auto_on);
    sparse_heap_configured = true;
}

static bool lazy_commit(uint64_t a, ULONG_PTR access) {
    if (a < g_lo || a >= g_hi) return false;
    MEMORY_BASIC_INFORMATION mi;
    bool handled = false;
    if (VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi)) {
        if (mi.State == MEM_RESERVE) {
            uint64_t base = a & ~(COMMIT_CHUNK - 1);
            if (VirtualAlloc((void *)(uintptr_t)base, COMMIT_CHUNK, MEM_COMMIT, PAGE_READWRITE)) {
                handled = true;
            } else if (VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) && mi.State == MEM_COMMIT) {
                handled = guest_page_allows_access(mi.Protect, access);
            }
        } else if (mi.State == MEM_COMMIT) {
            handled = guest_page_allows_access(mi.Protect, access);
        }
    }
    return handled;
}

static bool g_report_crashes;
// (debug) the data watchpoint (runtime/dispatch.c) in single-step mode: after the faulting instruction runs on an
// open page, the trap flag brings us back here to close the page again, so no access slips through.
static __thread uint64_t t_reclose_page, t_written;

static LONG CALLBACK vectored_handler(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode == EXCEPTION_SINGLE_STEP && t_reclose_page) {
        uint64_t close = t_reclose_page;
        if (t_written) {  // the value the write left (logged by runtime/dispatch.c's watchpoint)
            uint64_t v = *(volatile uint64_t *)(uintptr_t)t_written;
            fprintf(stderr, "[watch]   -> %016llx\n", (unsigned long long)v);
            extern uint64_t rt_watch_after_write(uint64_t addr, uint64_t value);
            uint64_t moved = rt_watch_after_write(t_written, v);
            DWORD o;
            if (moved && moved != close) VirtualProtect((void *)(uintptr_t)moved, PLAT_PAGE, PAGE_NOACCESS, &o);
            t_written = 0;
        }
        DWORD old;
        VirtualProtect((void *)(uintptr_t)close, PLAT_PAGE, PAGE_NOACCESS, &old);
        t_reclose_page = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t fa = er->ExceptionInformation[1];
    if (lazy_commit(fa, er->ExceptionInformation[0])) return EXCEPTION_CONTINUE_EXECUTION;
    g_fault_is_write = er->ExceptionInformation[0] == 1;
    if (g_report_crashes && rt_fault_watch(fa, ep->ContextRecord->Rip)) {
        extern uint64_t rt_watch_step_page(uint64_t fa);  // runtime/dispatch.c: the page to close again, or 0
        uint64_t page = rt_watch_step_page(fa);
        if (page) {
            extern bool rt_watch_in_range(uint64_t fa);
            t_reclose_page = page;
            t_written = g_fault_is_write && rt_watch_in_range(fa) ? (fa & ~7ull) : 0;
            ep->ContextRecord->EFlags |= 0x100;  // TF: single-step the faulting instruction
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// MEM_WRITE_WATCH: Windows keeps which pages were written (plat_written_pages; the Vulkan backend refreshes its copy of
// the heap's geometry from it). SAVAGEWIND_NO_WRITE_WATCH=1, or a system that refuses it: a plain reservation.
static bool g_write_watch;

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = NULL;
    if (!getenv("SAVAGEWIND_NO_WRITE_WATCH")) {
        p = VirtualAlloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (p && p != (void *)(uintptr_t)lo) VirtualFree(p, 0, MEM_RELEASE), p = NULL;
        g_write_watch = p != NULL;
    }
    if (!p) p = VirtualAlloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE, PAGE_READWRITE);
    if (p != (void *)(uintptr_t)lo) return false;
    g_lo = lo;
    g_hi = hi;
    AddVectoredExceptionHandler(1, vectored_handler);
    return true;
}

long plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, size_t max) {
    if (!g_write_watch || addr < g_lo || addr + size > g_hi || !max) return -1;
    ULONG_PTR n = max;
    DWORD gran;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)(uintptr_t)addr, size, (void **)pages, &n, &gran) != 0) return -1;
    return n >= max ? -1 : (long)n;  // (a full list may have left pages out)
}

int plat_any_written(uint64_t addr, uint64_t size) {
    if (!g_write_watch || addr < g_lo || addr + size > g_hi) return -1;
    void *page;
    ULONG_PTR n = 1;
    DWORD gran;
    if (GetWriteWatch(0, (void *)(uintptr_t)addr, size, &page, &n, &gran) != 0) return -1;
    return n != 0;
}

// Decommit everything: the range stays reserved, and pages come back zeroed when committed again (lazily).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    return VirtualFree((void *)(uintptr_t)lo, hi - lo, MEM_DECOMMIT) != 0;
}

void plat_commit(uint64_t addr, uint64_t size) {
    if (!size) return;
    uint64_t a = addr & ~0xFFFull, e = (addr + size + 0xFFF) & ~0xFFFull;
    if (!VirtualAlloc((void *)(uintptr_t)a, e - a, MEM_COMMIT, PAGE_READWRITE))
        fprintf(stderr, "[plat] commit %llx+%llx failed (%lu)\n", (unsigned long long)addr,
                (unsigned long long)size, GetLastError());
}

bool plat_guest_commit_sparse_range(uint64_t addr, uint64_t size) {
    if (!size || addr < g_lo || addr >= g_hi || size > g_hi - addr) return false;
    uint64_t begin = addr & ~(COMMIT_CHUNK - 1);
    uint64_t end = (addr + size + COMMIT_CHUNK - 1) & ~(COMMIT_CHUNK - 1);
    if (end > g_hi) end = g_hi;
    bool needs_commit = false;
    for (uint64_t at = begin; at < end;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)(uintptr_t)at, &mi, sizeof mi) || !mi.RegionSize) return false;
        if (mi.State != MEM_COMMIT) needs_commit = true;
        uint64_t next = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
        at = next < end ? next : end;
    }
    if (!needs_commit) return true;
    if (!VirtualAlloc((void *)(uintptr_t)begin, end - begin, MEM_COMMIT, PAGE_READWRITE)) {
        fprintf(stderr, "[plat] sparse guest commit %llx+%llx failed (%lu)\n",
                (unsigned long long)addr, (unsigned long long)size, GetLastError());
        return false;
    }
    return true;
}

bool plat_committed_range(uint64_t addr, uint64_t end, uint64_t *a, uint64_t *e) {
    MEMORY_BASIC_INFORMATION mi;
    while (addr < end && VirtualQuery((void *)(uintptr_t)addr, &mi, sizeof mi)) {
        uint64_t re = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            *a = addr, *e = re < end ? re : end;
            return true;
        }
        addr = re;
    }
    return false;
}

void plat_decommit(uint64_t addr, uint64_t size) {
    uint64_t a = (addr + 0xFFF) & ~0xFFFull, e = (addr + size) & ~0xFFFull;  // (whole pages inside the range only)
    if (e > a && a >= g_lo && e <= g_hi) VirtualFree((void *)(uintptr_t)a, e - a, MEM_DECOMMIT);
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    DWORD p = prot == PLAT_PROT_NONE ? PAGE_NOACCESS : prot == PLAT_PROT_READ ? PAGE_READONLY : PAGE_READWRITE, old;
    if (addr >= g_lo && addr < g_hi) plat_commit(addr, size);
    return VirtualProtect((void *)(uintptr_t)addr, size, p, &old) ? 0 : -1;
}

// ---- time
static LARGE_INTEGER qpf;

uint64_t plat_now_ns(void) {
    if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((unsigned __int128)t.QuadPart * 1000000000u / (uint64_t)qpf.QuadPart);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif

// (one timer per thread, closed when the thread ends: guest threads come and go, a death reload creates new ones)
static pthread_key_t timer_key;
static pthread_once_t timer_once = PTHREAD_ONCE_INIT;
static void timer_close(void *h) { CloseHandle((HANDLE)h); }
static void timer_key_init(void) { pthread_key_create(&timer_key, timer_close); }

static HANDLE thread_timer(void) {
    static __thread HANDLE timer;
    if (!timer) {
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
        if (timer) {
            pthread_once(&timer_once, timer_key_init);
            pthread_setspecific(timer_key, timer);
        }
    }
    return timer;
}

void plat_sleep_until_ns(uint64_t t) {
    HANDLE timer = thread_timer();
    for (;;) {
        uint64_t now = plat_now_ns();
        if (now >= t) return;
        uint64_t left = t - now;
        if (left < 200000) { YieldProcessor(); continue; }  // last 0.2 ms: spin (timer slack)
        LARGE_INTEGER due = {.QuadPart = -(LONGLONG)((left - 100000) / 100)};  // relative, 100 ns units
        if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { Sleep(1); continue; }
        WaitForSingleObject(timer, INFINITE);
    }
}

// The same timer, without the spin: back about 0.5 ms late at worst. (MinGW's nanosleep counts whole milliseconds:
// under 1 ms it returns at once, so a loop around it spins, and 1.9 ms sleeps 1 ms.)
void plat_wait_until_ns(uint64_t t) {
    HANDLE timer = thread_timer();
    for (uint64_t now; (now = plat_now_ns()) < t;) {
        LARGE_INTEGER due = {.QuadPart = -(LONGLONG)((t - now + 99) / 100)};
        if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { Sleep(1); continue; }
        WaitForSingleObject(timer, INFINITE);
    }
}

// (cycles into ns by the time stamp counter's rate, measured once over the first second from plat_init and kept: a
// rate measured anew at each call would move a thread's total back and forth. 0 until then)
static uint64_t g_cpu_tsc0, g_cpu_ns0;
uint64_t plat_thread_cpu_ns(pthread_t th) {
    static _Atomic uint64_t ns_per_2_32_cycles;
    uint64_t rate = atomic_load_explicit(&ns_per_2_32_cycles, memory_order_relaxed);
    if (!rate) {
        uint64_t ns = plat_now_ns(), tsc = __rdtsc();
        if (!g_cpu_tsc0 || ns < g_cpu_ns0 + 1000000000ull || tsc <= g_cpu_tsc0) return 0;
        rate = (uint64_t)((double)(ns - g_cpu_ns0) / (double)(tsc - g_cpu_tsc0) * 4294967296.0);
        atomic_store_explicit(&ns_per_2_32_cycles, rate, memory_order_relaxed);
    }
    HANDLE h = pthread_gethandle(th);
    ULONG64 cycles;
    if (!h || !QueryThreadCycleTime(h, &cycles)) return 0;
    return (uint64_t)(((unsigned __int128)cycles * rate) >> 32);
}

void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
}

// Cores of two kinds (Intel 12th Gen and later, Core Ultra: P- and E-cores): different efficiency classes or, where
// Windows gives every core the same class, cores with two logical processors (Hyper-Threading) beside cores with one.
// An Intel laptop processor with 12 cores and 16 logical processors was taken for a plain one there (#891) and run on
// one logical processor per core, the E-cores included, which is what hybrid processors are kept from.
static bool cores_mixed(BYTE min_eff, BYTE max_eff, int min_lp, int max_lp) {
    return min_eff != max_eff || (min_lp == 1 && max_lp >= 2);
}

// Whether the processor is hybrid (cores_mixed). Asked once.
static bool cpu_hybrid(void) {
    static int hybrid = -1;
    if (hybrid >= 0) return hybrid;
    hybrid = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    char *buf = len ? malloc(len) : NULL;
    BYTE min_eff = 255, max_eff = 0;
    int min_lp = 64, max_lp = 0, cores = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (void *)buf, &len))
        for (DWORD o = 0; o < len;) {
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (void *)(buf + o);
            int lp = __builtin_popcountll((unsigned long long)e->Processor.GroupMask[0].Mask);
            if (e->Processor.EfficiencyClass < min_eff) min_eff = e->Processor.EfficiencyClass;
            if (e->Processor.EfficiencyClass > max_eff) max_eff = e->Processor.EfficiencyClass;
            if (lp < min_lp) min_lp = lp;
            if (lp > max_lp) max_lp = lp;
            cores++;
            o += e->Size;
        }
    free(buf);
    hybrid = cores > 0 && cores_mixed(min_eff, max_eff, min_lp, max_lp);
    return hybrid;
}

// Above normal on hybrid processors only, where it keeps the latency-critical threads (the game's main thread, the
// render thread, the recorder) on P-cores (#650). Elsewhere it starved the game's other threads: with SMT and one
// logical processor per core (plat_cpu_placement), Ryzen 7 7800X3D / 5700X3D players got frames of 0.3-1.2 s,
// also standing still, which SAVAGEWIND_ONE_PER_CORE=0 removed (#883). SAVAGEWIND_THREAD_ELEVATE=1/0: always / never.
void plat_thread_elevate(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_THREAD_ELEVATE") ? atoi(getenv("SAVAGEWIND_THREAD_ELEVATE")) != 0 : cpu_hybrid();
    if (on) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}

void plat_thread_background(void) { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }

// ---- process
// Release builds are GUI-subsystem executables (no console window): stdout / stderr go to savagewind.log next to the
// exe, and a fatal error shows a message box (plat_fatal_notice) instead of vanishing. Processes started by this one
// (the start screen re-executing itself for the game) append to the same log.
static char g_log_path[MAX_PATH];

static void log_to_file_without_console(void) {
    // (test: SAVAGEWIND_LOG_FILE=<file> - the log to that file whatever stderr is; a development build started by
    // another program, such as SWMM+, otherwise logs to a console of its own)
    const char *forced = getenv("SAVAGEWIND_LOG_FILE");
    if (forced && !*forced) forced = NULL;
    // (stderr that goes somewhere: a console, a pipe or a file. Started by SWMM+, a window without either, the
    //  handle it passes on can be the NUL device or none that works, and the log was lost: then the file, as when
    //  SWMM+ starts the game at all)
    HANDLE eh = GetStdHandle(STD_ERROR_HANDLE);
    DWORD type = eh && eh != INVALID_HANDLE_VALUE ? GetFileType(eh) : FILE_TYPE_UNKNOWN, mode;
    bool to_stderr = type == FILE_TYPE_PIPE || type == FILE_TYPE_DISK || (type == FILE_TYPE_CHAR && GetConsoleMode(eh, &mode));
    const char *swmm = getenv("SWMM_LAUNCHED");
    if (swmm && !strcmp(swmm, "1")) to_stderr = false;
    if (!forced && to_stderr) return;
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (!n || n >= sizeof exe) return;
    char *slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(g_log_path, sizeof g_log_path, "%ssavagewind.log", exe);
    if (forced) snprintf(g_log_path, sizeof g_log_path, "%s", forced);
    bool append = getenv("SAVAGEWIND_LOG_APPEND") != NULL;
    if (!append) {  // the last run's log stays as savagewind.prev.log: opening again after a failed setup kept nothing of it
        char prev[MAX_PATH + 16];
        snprintf(prev, sizeof prev, "%ssavagewind.prev.log", exe);
        MoveFileExA(g_log_path, prev, MOVEFILE_REPLACE_EXISTING);
    }
    if (!freopen(g_log_path, append ? "ab" : "wb", stderr)) { g_log_path[0] = 0; return; }
    setvbuf(stderr, NULL, _IONBF, 0);
    _dup2(_fileno(stderr), _fileno(stdout));
    _putenv("SAVAGEWIND_LOG_APPEND=1");
}

// The recompiled game code is built for a target this CPU runs (runtime/gamelib.h): say so instead of crashing with an
// illegal instruction on a CPU too old for any.
static void require_cpu(void) {
    const char *need = gamelib_cpu_problem();
    if (!need) return;
    char text[256];
    snprintf(text, sizeof text, "Savage Wind needs %s.", need);
    MessageBoxA(NULL, text, "Savage Wind", MB_ICONERROR | MB_OK);
    ExitProcess(1);
}

// What the error box says under "no usable GPU" (the line above it names each GPU found and what its driver lacks).
static const char *plat_gpu_need_text(void) {
    return "Savage Wind needs a graphics driver with Vulkan 1.3, or with Vulkan 1.2 and these extensions: VK_KHR_dynamic_rendering, VK_KHR_synchronization2, VK_EXT_extended_dynamic_state and VK_EXT_extended_dynamic_state2. Install the latest driver "
           "for the graphics card named above. If its latest driver still lacks them, that card cannot run Savage Wind.";
}

// Fatal error (rt_fatal_trace): the last FATAL / exception line of the log in a message box, when there is no console.
void plat_fatal_notice(void) {
    plat_accessibility_shortcuts(true);  // (the shortcuts as they were: the process ends)
    if (!g_log_path[0]) return;
    fflush(stderr);
    char text[1600] = "Savage Wind stopped because of an error.";
    FILE *f = fopen(g_log_path, "rb");
    if (f) {
        static char tail[16384];
        fseek(f, 0, SEEK_END);
        long sz = ftell(f), from = sz > (long)sizeof tail - 1 ? sz - (long)sizeof tail + 1 : 0;
        fseek(f, from, SEEK_SET);
        size_t got = fread(tail, 1, sizeof tail - 1, f);
        tail[got] = 0;
        fclose(f);
        char *line = NULL;
        for (char *p = tail; (p = strstr(p, "FATAL: ")) != NULL; p++)
            if (strncmp(p, "FATAL: another fault on thread ", sizeof("FATAL: another fault on thread ") - 1)) line = p;
        if (!line) for (char *p = tail; (p = strstr(p, "*** ")) != NULL; p++) line = p;
        if (line) {
            char *end = strchr(line, '\n');
            if (end) *end = 0;
            snprintf(text, sizeof text, "Savage Wind stopped because of an error:\n\n%.600s", line);
            if (strstr(line, "device lost")) {
                size_t l = strlen(text);
                snprintf(text + l, sizeof text - l, "\n\nThe graphics driver reset the GPU. Usually a frame took it too long "
                         "(Windows resets a GPU after 2 seconds) or it ran out of video memory. Lower Video > Upscaler "
                         "quality and Shadow resolution, close other programs and update the driver; on a laptop, run "
                         "Savage Wind on the dedicated GPU.");
            } else if (strstr(line, "GPU ran out of memory")) {  // (vk.h VK_CHECK: out of device or host memory, #117)
                size_t l = strlen(text);
                snprintf(text + l, sizeof text - l, "\n\nThe graphics card ran out of memory. Integrated graphics share the "
                         "PC's RAM, and Savage Wind keeps the game's 3 GB of memory available to the GPU: with integrated "
                         "graphics it needs 16 GB of RAM. Close other programs and lower Video > Shadow resolution and the "
                         "upscaler quality; with a dedicated GPU, update its driver.");
            } else if (strstr(line, "no usable GPU")) {  // (device.c pick_device: the line names each GPU and what it lacks)
                size_t l = strlen(text);
                snprintf(text + l, sizeof text - l, "\n\n%s", plat_gpu_need_text());
            } else if (strstr(line, "vkCreateInstance") || strstr(line, "no Vulkan device")) {  // (no driver at all)
                size_t l = strlen(text);
                snprintf(text + l, sizeof text - l, "\n\nNo Vulkan graphics driver was found. Install the latest driver "
                         "for your GPU from NVIDIA, AMD or Intel: the one Windows installs by itself often has no Vulkan. "
                         "Savage Wind needs Vulkan 1.3, or 1.2 with the extensions the FAQ lists.");
            } else if (strstr(line, "SetProp() failed") || strstr(line, "create window") || strstr(line, "create Helper Window")) {  // (device.c create_window, #1502)
                size_t l = strlen(text);
                snprintf(text + l, sizeof text - l, "\n\nWindows has no room left for another window. This is a limit "
                         "shared by all open programs, not your RAM. Close some programs, or sign out of Windows and "
                         "back in, and start Savage Wind again.");
            } else if (strstr(line, "Vulkan") || strstr(line, "VK_") || strstr(line, "vk")) {  // (any other driver error)
                size_t l = strlen(text);
                snprintf(text + l, sizeof text - l, "\n\nThe graphics driver reported an error. Updating the driver for "
                         "your GPU may help; if it keeps happening, please report it with the log below.");
            }
        }
    }
    size_t l = strlen(text);
    snprintf(text + l, sizeof text - l, "\n\nDetails: %s", g_log_path);
    MessageBoxA(NULL, text, "Savage Wind", MB_ICONERROR | MB_OK);
}

void plat_init(void) {
    g_cpu_tsc0 = __rdtsc(), g_cpu_ns0 = plat_now_ns();
    log_to_file_without_console();
    require_cpu();
    _fmode = _O_BINARY;  // fopen/open default to binary (the runtime's "r"/"w" files are binary or LF text)
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    // Opt out of EcoQoS and of Windows 11 ignoring the timer resolution while the window is occluded, before asking
    // for 1 ms: a request made earlier stays ignored (Sleep(1) took 15.6 ms in hidden test runs).
    PROCESS_POWER_THROTTLING_STATE pt = {
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
        .StateMask = 0,
    };
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
    timeBeginPeriod(1);  // 1 ms Sleep / condition-variable timeouts (default 15.6 ms)
}

// One logical processor per physical core for the whole process: the game's main thread and the render thread then
// never share a core with another busy thread of the game. With fewer cores than the game's busy threads (main, two job
// workers, render, recorder, audio, file loading) they queue for one instead: by default with SMT and 4 or more
// physical cores (plat_one_per_core_default). SAVAGEWIND_ONE_PER_CORE=1: always, 0: never. Called when the game
// starts, so what the start screen runs (the game code build) keeps every logical processor. On hybrid architectures
// (Intel 12th+ Gen, Core Ultra, heterogeneous P/E cores) keeping all logical processors avoids starving P-core SMT
// execution slots and forcing critical threads onto low-clock E-cores. Under Wine / Proton the Linux kernel schedules
// the threads, and there the Steam Deck measured one processor per core as a loss (platform.h): the default keeps
// every logical processor, as the Linux build does.
void plat_cpu_placement(void) {
    DWORD_PTR all, sys, one = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &all, &sys)) return;
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    bool wine = ntdll && GetProcAddress(ntdll, "wine_get_version") != NULL;
    int logical = __builtin_popcountll((unsigned long long)all), cores = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    char *buf = len ? malloc(len) : NULL;
    BYTE min_eff = 255, max_eff = 0;
    int min_lp = 64, max_lp = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (void *)buf, &len))
        for (DWORD o = 0; o < len;) {
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (void *)(buf + o);
            DWORD_PTR m = e->Processor.GroupMask[0].Group == 0 ? e->Processor.GroupMask[0].Mask & all : 0;
            if (m) {
                cores++;
                one |= m & -m;  // (the core's first logical processor)
                BYTE eff = e->Processor.EfficiencyClass;
                if (eff < min_eff) min_eff = eff;
                if (eff > max_eff) max_eff = eff;
                int lp = __builtin_popcountll((unsigned long long)e->Processor.GroupMask[0].Mask);  // (the core's own)
                if (lp < min_lp) min_lp = lp;
                if (lp > max_lp) max_lp = lp;
            }
            o += e->Size;
        }
    free(buf);
    bool hybrid = cores > 0 && cores_mixed(min_eff, max_eff, min_lp, max_lp);
    const char *x = getenv("SAVAGEWIND_ONE_PER_CORE");
    bool on = one && (x ? atoi(x) != 0 : !wine && !hybrid && plat_one_per_core_default(cores, logical));
    fprintf(stderr, "[cpu] %d cores%s, %d logical processors: %s%s\n", cores,
            hybrid ? " (hybrid P/E)" : "", logical,
            on ? "one logical processor per core" : "all logical processors",
            wine && !x ? " (Wine)" : hybrid && !x ? " (hybrid architecture)" : "");
    if (on) SetProcessAffinityMask(GetCurrentProcess(), one);
}

int plat_core_count(void) { return 0; }  // (not asked for here: the spin defaults stay as they were)

int plat_cpu_count(void) {
    DWORD_PTR proc, sys;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc) return __builtin_popcountll((unsigned long long)proc);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
}

const char *plat_log_path(void) { return g_log_path; }

bool plat_exe_path(char *buf, size_t size) {
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)size);
    return n > 0 && n < size;
}

// Quote one argument the way CommandLineToArgvW / the CRT parse it back.
static void append_arg(char *out, size_t cap, const char *a) {
    size_t n = strlen(out);
    bool q = !*a || strpbrk(a, " \t\"") != NULL;
    if (n && n + 1 < cap) out[n++] = ' ';
    if (q && n + 1 < cap) out[n++] = '"';
    for (const char *p = a; *p; p++) {
        int bs = 0;
        while (*p == '\\') { bs++; p++; }
        int reps = !*p ? (q ? 2 * bs : bs) : *p == '"' ? 2 * bs + 1 : bs;
        for (int i = 0; i < reps && n + 1 < cap; i++) out[n++] = '\\';
        if (!*p) break;
        if (n + 1 < cap) out[n++] = *p;
    }
    if (q && n + 1 < cap) out[n++] = '"';
    out[n] = 0;
}

// No exec() on Windows: start the new process with the same console / standard handles, then exit. wait: stay until
// it ends and exit with its status, as exec keeps it on POSIX (plat_exec_wait).
static void exec_self(char *const argv[], bool wait) {
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    BOOL ok;
    fflush(stdout);
    fflush(stderr);
    if (!argv) {
        ok = CreateProcessW(NULL, GetCommandLineW(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    } else {
        static char cmd[32768];
        cmd[0] = 0;
        for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
        static wchar_t wcmd[32768];
        MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
        ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    }
    if (!ok) return;
    CloseHandle(pi.hThread);
    DWORD status = 0;
    if (wait && WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &status);
    CloseHandle(pi.hProcess);
    ExitProcess(status);
}

void plat_exec(char *const argv[]) { exec_self(argv, false); }

// (start-up restarts only, before anything is open: the guest range taken by chance, the saved launch options. The
// exit status was always 0 there, so a command line command or a launcher saw success for a failure, now and then.)
void plat_exec_wait(char *const argv[]) { exec_self(argv, true); }

// ---- diagnostics
// DLL frames are named module+offset; frames in our own executable are left to the caller, which maps
// them to guest functions (runtime/dispatch.c) - mingw builds carry DWARF, not PDB symbols.
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    static __thread char name[MAX_PATH];
    HMODULE m;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)pc, &m))
        return NULL;
    if (m == GetModuleHandleA(NULL)) return NULL;
    char path[MAX_PATH];
    if (!GetModuleFileNameA(m, path, sizeof path)) return NULL;
    const char *b = strrchr(path, '\\');
    snprintf(name, sizeof name, "%s", b ? b + 1 : path);
    if (offset) *offset = pc - (uint64_t)(uintptr_t)m;
    return name;
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

static void print_frame(int i, uint64_t pc) {
    uint64_t off = 0;
    const char *s = plat_symbol(pc, &off);
    if (!s) s = rt_host_fn_name(pc, &off);
    if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, s, (unsigned long long)off);
    else fprintf(stderr, "  #%-2d %016llx savagewind+%llx\n", i, (unsigned long long)pc,
                 (unsigned long long)(pc - (uint64_t)(uintptr_t)GetModuleHandleA(NULL)));
}

static const CONTEXT *g_bad_call;  // (unhandled_filter) a call to an address in no module

void plat_print_backtrace(void) {
    void *bt[64];
    USHORT n = RtlCaptureStackBackTrace(0, 64, bt, NULL);
    for (int i = 0; i < n; i++) print_frame(i, (uint64_t)(uintptr_t)bt[i]);
    if (!g_bad_call) return;
    // The walk above ends at that address, which has no unwind data: from its return address on, on top of the stack,
    // it is the function that made the call and its callers (#1735: only amdvlk64.dll was known, not what called it)
    CONTEXT c = *g_bad_call;
    ULONG_PTR lo, hi;
    GetCurrentThreadStackLimits(&lo, &hi);
    fprintf(stderr, "called from:\n");
    for (int i = n; i < n + 48 && c.Rsp >= lo && c.Rsp + 8 <= hi; i++) {
        if (i == n) c.Rip = *(uint64_t *)(uintptr_t)c.Rsp, c.Rsp += 8;
        DWORD64 base, frame;
        void *data;
        PRUNTIME_FUNCTION f = c.Rip ? RtlLookupFunctionEntry(c.Rip, &base, NULL) : NULL;
        if (!f) break;
        print_frame(i, c.Rip);
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, NULL);
    }
}

static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    uint64_t fa = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        MEMORY_BASIC_INFORMATION mi = {0};
        const char *access = er->ExceptionInformation[0] == 0 ? "read" :
                             er->ExceptionInformation[0] == 1 ? "write" :
                             er->ExceptionInformation[0] == 8 ? "execute" : "unknown";
        if (VirtualQuery((void *)(uintptr_t)fa, &mi, sizeof mi))
            fprintf(stderr, "[plat] access violation: %s at %#llx, allocation %#llx+%#llx, state %#lx, protection %#lx\n",
                    access, (unsigned long long)fa, (unsigned long long)(uintptr_t)mi.AllocationBase,
                    (unsigned long long)mi.RegionSize, (unsigned long)mi.State, (unsigned long)mi.Protect);
        else
            fprintf(stderr, "[plat] access violation: %s at %#llx, VirtualQuery failed (%lu)\n",
                    access, (unsigned long long)fa, GetLastError());
    }
    char what[48];
    snprintf(what, sizeof what, "exception %08lx", er->ExceptionCode);
    // x64 has no link register: report the return address on top of the stack (valid at function entry).
    uint64_t lr = 0;
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery((void *)(uintptr_t)ep->ContextRecord->Rsp, &mi, sizeof mi) && mi.State == MEM_COMMIT)
        lr = *(uint64_t *)(uintptr_t)ep->ContextRecord->Rsp;
    HMODULE m;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)ep->ContextRecord->Rip, &m))
        g_bad_call = ep->ContextRecord;
    rt_fault_report(what, fa, ep->ContextRecord->Rip, lr);
}

// abort() not from FATAL (an uncaught C++ exception, a library's own check): the process ended in ucrtbase with code
// c0000409 and nothing in the log (#1405). Where it was called from, as for any other crash.
static void on_abort(int sig) {
    (void)sig;
    signal(SIGABRT, SIG_DFL);
    extern _Noreturn void rt_fatal_trace(void);
    fprintf(stderr, "FATAL: abort() called (a C++ exception, out of memory or a library's own check)\n");
}

void plat_crash_handler_install(void) {
    ULONG guarantee = 64 << 10;  // room for the report after a stack overflow
    SetThreadStackGuarantee(&guarantee);
    if (g_report_crashes) return;
    g_report_crashes = true;
    SetUnhandledExceptionFilter(unhandled_filter);
    signal(SIGABRT, on_abort);
}

// ---- POSIX shims (win_compat.h)
static ssize_t prw(int fd, void *buf, size_t n, off_t off, bool write) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    size_t done = 0;
    DWORD max = 0x4000000;  // (64 MB a request)
    while (done < n) {
        OVERLAPPED ov = {0};
        uint64_t o = (uint64_t)off + done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD chunk = n - done > max ? max : (DWORD)(n - done), got = 0;
        BOOL ok = write ? WriteFile(h, (const char *)buf + done, chunk, &got, &ov)
                        : ReadFile(h, (char *)buf + done, chunk, &got, &ov);
        if (!ok) {
            DWORD e = GetLastError();
            if (e == ERROR_HANDLE_EOF) break;
            // A big request some drives and drivers turn down for its size alone (an external or network drive: not
            // enough system resources for one read of a whole pack, #1301): the same bytes in smaller pieces
            if ((e == ERROR_NO_SYSTEM_RESOURCES || e == ERROR_WORKING_SET_QUOTA || e == ERROR_NOT_ENOUGH_MEMORY ||
                 e == ERROR_NOT_ENOUGH_QUOTA) && chunk > 0x100000) {
                max = chunk / 4 > 0x100000 ? chunk / 4 : 0x100000;
                continue;
            }
            fprintf(stderr, "[plat] %s of %lu bytes at %llu failed: Windows error %lu\n", write ? "write" : "read",
                (unsigned long)chunk, (unsigned long long)o, (unsigned long)e);
            errno = EIO;
            return done ? (ssize_t)done : -1;
        }
        if (!got) break;
        done += got;
    }
    return (ssize_t)done;
}
ssize_t pread(int fd, void *buf, size_t n, off_t off) { return prw(fd, buf, n, off, false); }
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) { return prw(fd, (void *)buf, n, off, true); }

// ---- child processes
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    static __thread char cmd[32768];
    cmd[0] = 0;
    for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
    static __thread wchar_t wcmd[32768], wlog[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
    MultiByteToWideChar(CP_UTF8, 0, log_path ? log_path : "NUL", -1, wlog, MAX_PATH);
    SECURITY_ATTRIBUTES sa = {.nLength = sizeof sa, .bInheritHandle = TRUE};
    HANDLE log = CreateFileW(wlog, append_log ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, append_log ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) return 0;
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = NULL, .hStdOutput = log,
                       .hStdError = log};
    PROCESS_INFORMATION pi;
    // CreateProcess doesn't resolve relative paths written with '/' (e.g. a helper under tools/): pass the program
    // as a full path, like posix_spawn takes it as given
    static __thread wchar_t wprog[MAX_PATH], wfull[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, argv[0], -1, wprog, MAX_PATH);
    for (wchar_t *p = wprog; *p; p++) if (*p == L'/') *p = L'\\';
    const wchar_t *app = GetFullPathNameW(wprog, MAX_PATH, wfull, NULL) ? wfull : NULL;
    // The game code generator (swgen.exe, PyInstaller) without Control Flow Guard, whatever its header says: its code
    // generator longjmps out of the code it generated, which CFG ends the process for. Clearing the header bit
    // (tools/pe_no_cfg.py) isn't enough on some Windows 11 builds (#113); this is what Exploit protection's per-program
    // "CFG: off" does, for this process only. Without the attribute (older Windows), started as before.
    const char *base = strrchr(argv[0], '\\') > strrchr(argv[0], '/') ? strrchr(argv[0], '\\') : strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    BOOL ok = FALSE;
    if (!_stricmp(base, "swgen.exe")) {
        static __thread uint8_t attrs[256];
        LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)attrs;
        SIZE_T size = sizeof attrs;
        DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF;
        if (InitializeProcThreadAttributeList(list, 1, 0, &size)) {
            STARTUPINFOEXW six = {.StartupInfo = si, .lpAttributeList = list};
            six.StartupInfo.cb = sizeof six;
            if (UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &policy, sizeof policy, NULL, NULL))
                ok = CreateProcessW(app, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                    NULL, NULL, &six.StartupInfo, &pi);
            DeleteProcThreadAttributeList(list);
        }
    }
    if (!ok) ok = CreateProcessW(app, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi);
    if (!ok) fprintf(stderr, "[plat] could not start %s (error %lu)\n", argv[0], GetLastError());
    CloseHandle(log);
    if (!ok) return 0;
    // every child in one job that ends with this process (a compiler's own children too: no leftovers on quit)
    static HANDLE job;
    if (!job && (job = CreateJobObjectW(NULL, NULL))) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return (PlatProc)pi.hProcess;
}

// Another program on its own (platform.h): not in plat_spawn's kill-on-close job (out of any job this process is in,
// when that job allows it), no handles inherited, its own folder as its working folder, allowed to come to the front
bool plat_start_program(const char *const argv[]) {
    static char cmd[32768];
    cmd[0] = 0;
    for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
    static wchar_t wcmd[32768], wprog[MAX_PATH], wfull[MAX_PATH], wdir[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
    MultiByteToWideChar(CP_UTF8, 0, argv[0], -1, wprog, MAX_PATH);
    for (wchar_t *p = wprog; *p; p++) if (*p == L'/') *p = L'\\';
    const wchar_t *app = GetFullPathNameW(wprog, MAX_PATH, wfull, NULL) ? wfull : wprog;
    wcscpy(wdir, app);
    wchar_t *slash = wcsrchr(wdir, L'\\');
    if (slash) *slash = 0;
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    AllowSetForegroundWindow(ASFW_ANY);
    BOOL ok = CreateProcessW(app, wcmd, NULL, NULL, FALSE, CREATE_NEW_PROCESS_GROUP | CREATE_BREAKAWAY_FROM_JOB, NULL,
                             slash ? wdir : NULL, &si, &pi);
    if (!ok)  // (in a job that allows no breakaway: started in it, as before)
        ok = CreateProcessW(app, wcmd, NULL, NULL, FALSE, CREATE_NEW_PROCESS_GROUP, NULL, slash ? wdir : NULL, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void plat_proc_kill(PlatProc p) {  // (what it started ends with this process: the job above)
    TerminateProcess((HANDLE)p, 255);
    WaitForSingleObject((HANDLE)p, INFINITE);
    CloseHandle((HANDLE)p);
}

int plat_proc_wait(PlatProc p, bool block) {
    HANDLE h = (HANDLE)p;
    DWORD w = WaitForSingleObject(h, block ? INFINITE : 0);
    if (w == WAIT_TIMEOUT) return -1;
    if (w != WAIT_OBJECT_0) return 255;  // (not a process we can wait for: ended as far as the caller is concerned)
    DWORD code = 255;
    GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return code > 255 ? 255 : (int)code;  // (a crash's NTSTATUS, e.g. 0xC0000409, is not "still running" (-1))
}

// ---- HDR display peak from the Windows HDR calibration ICC profile
// The app's profile has an MHC2 private tag: signature, reserved, regamma LUT size, min luminance, max luminance (both
// ICC s15Fixed16, in cd/m2), then offsets and the LUT data. max_luminance is the display's small-area peak; the standard
// lumi tag is the maximum full-frame luminance. We use the peak, as the game's highlight peak.
static uint32_t icc_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int icc_file_peak(const wchar_t *path) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    uint8_t *d = NULL;
    DWORD got = 0;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 132 || sz.QuadPart > (1 << 20)) goto done;
    d = malloc((size_t)sz.QuadPart);
    if (!d || !ReadFile(h, d, (DWORD)sz.QuadPart, &got, NULL) || (LONGLONG)got != sz.QuadPart ||
        memcmp(d + 36, "acsp", 4))
        goto done;
    uint32_t n = icc_be32(d + 128);
    if (n > 256 || 132 + (size_t)n * 12 > (size_t)sz.QuadPart) goto done;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *tag = d + 132 + i * 12;
        uint32_t off = icc_be32(tag + 4), len = icc_be32(tag + 8);
        if (off > (uint32_t)sz.QuadPart || len > (uint32_t)sz.QuadPart - off) continue;
        if (!memcmp(tag, "MHC2", 4) && len >= 20) {
            int32_t v = (int32_t)icc_be32(d + off + 16);  // max_luminance, s15Fixed16
            double nits = (double)v / 65536.0;
            if (nits >= 80.0 && nits <= 10000.0) {
                int peak = (int)(nits + 0.5);
                free(d);
                CloseHandle(h);
                return peak;
            }
        }
    }
done:
    free(d);
    CloseHandle(h);
    return 0;
}

// The active HDR profile is in the display class's per-user ICM profile associations (ICMProfileAC), one group per
// monitor. The group's last profile is the HDR one (e.g. {SDR.icc, HDR Calibrated Profile.icc}). Pick the group for
// the game window's monitor; the desktop's GetICMProfile often returns only the SDR sRGB profile. The group has the
// number of the monitor's driver key (EnumDisplayDevices: ...\\{4d36e96e-...}\\0003). Counting the groups by the
// display's number took a monitor unplugged long ago, as they all keep theirs (#1645); only without a driver key now.
typedef struct {
    wchar_t sub[64];
} IccGroup;

static int icc_group_cmp(const void *a, const void *b) {
    return wcscmp(((const IccGroup *)a)->sub, ((const IccGroup *)b)->sub);
}

static int icc_registry_peak_for_display(const wchar_t *device, int display, wchar_t *name, size_t name_cap) {
    HKEY hk;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows NT\\CurrentVersion\\ICM\\ProfileAssociations\\Display\\"
                      L"{4d36e96e-e325-11ce-bfc1-08002be10318}", 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return 0;
    wchar_t dir[1024];
    UINT dn = GetWindowsDirectoryW(dir, 1000);
    const wchar_t *icc_dir = L"\\System32\\spool\\drivers\\color\\";
    if (dn && dn + wcslen(icc_dir) < 1024) wcscat(dir, icc_dir);
    else wcscpy(dir, L"C:\\Windows\\System32\\spool\\drivers\\color\\");
    IccGroup groups[32];
    int ng = 0;
    for (DWORD i = 0; ng < 32; i++) {
        wchar_t sub[256];
        DWORD sn = 256;
        if (RegEnumKeyExW(hk, i, sub, &sn, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        HKEY k;
        if (RegOpenKeyExW(hk, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) continue;
        DWORD type = 0, cb = 0;
        if (RegQueryValueExW(k, L"ICMProfileAC", NULL, &type, NULL, &cb) == ERROR_SUCCESS && cb > 0 &&
            (type == REG_MULTI_SZ || type == REG_SZ))
            swprintf(groups[ng++].sub, 64, L"%s", sub);
        RegCloseKey(k);
    }
    if (!ng) { RegCloseKey(hk); return 0; }
    qsort(groups, ng, sizeof groups[0], icc_group_cmp);
    int gi = display > 0 ? display - 1 : 0;  // DISPLAY1 -> first monitor group, etc.
    if (gi < 0 || gi >= ng) gi = 0;  // (unknown display: best effort on the first group)
    DISPLAY_DEVICEW dd = {.cb = sizeof dd}, mon = {.cb = sizeof mon};
    for (DWORD i = 0; device && EnumDisplayDevicesW(device, i, &dd, 0); i++, dd.cb = sizeof dd)
        if (!i || (dd.StateFlags & DISPLAY_DEVICE_ACTIVE)) {
            mon = dd;
            if (dd.StateFlags & DISPLAY_DEVICE_ACTIVE) break;
        }
    const wchar_t *num = wcsrchr(mon.DeviceKey, L'\\');
    if (num && num[1]) {
        for (gi = 0; gi < ng && _wcsicmp(groups[gi].sub, num + 1); gi++) {}
        if (gi == ng) { RegCloseKey(hk); return 0; }  // (this monitor has no profile of its own)
    }
    HKEY k;
    if (RegOpenKeyExW(hk, groups[gi].sub, 0, KEY_READ, &k) != ERROR_SUCCESS) {
        RegCloseKey(hk);
        return 0;
    }
    int peak = 0;
    DWORD type = 0, cb = 0;
    if (RegQueryValueExW(k, L"ICMProfileAC", NULL, &type, NULL, &cb) == ERROR_SUCCESS && cb > 0) {
        wchar_t *list = malloc(cb + sizeof(wchar_t));
        if (list && RegQueryValueExW(k, L"ICMProfileAC", NULL, &type, (BYTE *)list, &cb) == ERROR_SUCCESS) {
            list[cb / sizeof(wchar_t)] = 0;
            for (wchar_t *s = list; *s; s += wcslen(s) + 1) {
                wchar_t path[1024];
                if (wcschr(s, L'\\')) swprintf(path, 1024, L"%s", s);
                else swprintf(path, 1024, L"%s%s", dir, s);
                int p = icc_file_peak(path);
                if (p > 0) {  // the last valid profile is the HDR calibration
                    peak = p;
                    swprintf(name, name_cap, L"%s", s);
                }
            }
        }
        free(list);
    }
    RegCloseKey(k);
    RegCloseKey(hk);
    return peak;
}

bool plat_directinput_works(void) {
    static const GUID clsid = {0x25E609E4, 0xB259, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    static const GUID iid = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IDirectInput8W *di = NULL;
    HRESULT hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &iid, (void **)&di);
    if (SUCCEEDED(hr) && di) {
        hr = IDirectInput8_Initialize(di, GetModuleHandleW(NULL), DIRECTINPUT_VERSION);
        IDirectInput8_Release(di);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return SUCCEEDED(hr);
}

int plat_gpu_adapters(PlatGpuAdapter *out, int max) {
    static const GUID iid = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};  // IDXGIFactory1
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    HRESULT(WINAPI * create)(REFIID, void **) =
        dxgi ? (HRESULT(WINAPI *)(REFIID, void **))(void *)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
    IDXGIFactory1 *f = NULL;
    int n = 0;
    if (create && SUCCEEDED(create(&iid, (void **)&f)) && f) {
        IDXGIAdapter1 *a = NULL;
        for (UINT i = 0; n < max && f->lpVtbl->EnumAdapters1(f, i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            if (a && SUCCEEDED(a->lpVtbl->GetDesc1(a, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                PlatGpuAdapter *o = &out[n++];
                WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, o->name, sizeof o->name, NULL, NULL);
                o->name[sizeof o->name - 1] = 0;
                o->vendor = d.VendorId;
                o->luid = (uint64_t)(uint32_t)d.AdapterLuid.HighPart << 32 | d.AdapterLuid.LowPart;
                o->vram_mb = d.DedicatedVideoMemory >> 20;
            }
            if (a) a->lpVtbl->Release(a);
            a = NULL;
        }
        f->lpVtbl->Release(f);
    }
    if (dxgi) FreeLibrary(dxgi);
    return n;
}

bool plat_gpu_preference(char *out, size_t size) {
    wchar_t exe[MAX_PATH], v[256];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH), bytes = sizeof v;
    if (!n || n >= MAX_PATH || RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", exe,
                                            RRF_RT_REG_SZ, NULL, v, &bytes) != ERROR_SUCCESS)
        return false;
    return WideCharToMultiByte(CP_UTF8, 0, v, -1, out, (int)size, NULL, NULL) > 0;
}

int plat_hdr_peak_nits(void *hwnd_, char *profile, size_t profile_size) {
    HWND hwnd = (HWND)hwnd_;
    HMONITOR mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                        : MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi;
    mi.cbSize = sizeof mi;
    int display = 0;
    const wchar_t *device = NULL;
    if (mon && GetMonitorInfoW(mon, (MONITORINFO *)&mi)) {
        device = mi.szDevice;
        swscanf(mi.szDevice, L"\\\\.\\DISPLAY%d", &display);
    }
    wchar_t name[512] = L"";
    int peak = icc_registry_peak_for_display(device, display, name, 512);
    if (!peak) {  // (the display's SDR profile may still carry an MHC2 tag)
        HDC hdc = GetDC(hwnd);
        wchar_t path[1024];
        DWORD n = 1024;
        if (hdc && GetICMProfileW(hdc, &n, path)) {
            peak = icc_file_peak(path);
            if (peak) {
                const wchar_t *slash = wcsrchr(path, L'\\');
                swprintf(name, 512, L"%s", slash ? slash + 1 : path);
            }
        }
        if (hdc) ReleaseDC(hwnd, hdc);
    }
    if (profile && profile_size) {
        profile[0] = 0;
        if (peak) WideCharToMultiByte(CP_UTF8, 0, name, -1, profile, (int)profile_size, NULL, NULL);
    }
    return peak;
}

bool plat_remove_tree(const char *dir) {
    // SHFileOperation wants a double-NUL-terminated path with backslashes
    static __thread wchar_t w[MAX_PATH + 2];
    int n = MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, MAX_PATH);
    if (n <= 1) return false;
    w[n] = 0;
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    SHFILEOPSTRUCTW op = {.wFunc = FO_DELETE, .pFrom = w, .fFlags = FOF_NO_UI};
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

bool plat_file_flush(const char *path) {
    wchar_t w[MAX_PATH + 1];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH + 1) <= 1) return false;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        errno = e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
        return false;
    }
    bool ok = FlushFileBuffers(h);
    if (!ok) errno = EIO;
    CloseHandle(h);
    return ok;
}

// Windows' accessibility shortcuts while the game has the focus: pressing Shift five times (Sticky Keys), holding the
// right Shift for eight seconds (Filter Keys) or Num Lock for five (Toggle Keys) took the player out to their prompt,
// and Shift is sprint and back. As Microsoft advises for games ("Disabling Shortcut Keys in Games"): the shortcut is
// turned off while the window has the focus, only where the feature itself is off (a player who uses it keeps it),
// and the settings as they were come back when the focus goes and when the game ends. Not written to the user's
// profile (no SPIF_UPDATEINIFILE), so a crash leaves them until the next sign-in at worst.
static STICKYKEYS sk_was = {sizeof(STICKYKEYS)};
static TOGGLEKEYS tk_was = {sizeof(TOGGLEKEYS)};
static FILTERKEYS fk_was = {sizeof(FILTERKEYS)};
static bool shortcuts_read, shortcuts_off;
static void shortcuts_restore(void) { plat_accessibility_shortcuts(true); }

void plat_accessibility_shortcuts(bool allow) {
    if (!shortcuts_read) {
        if (!SystemParametersInfoW(SPI_GETSTICKYKEYS, sizeof sk_was, &sk_was, 0) ||
            !SystemParametersInfoW(SPI_GETTOGGLEKEYS, sizeof tk_was, &tk_was, 0) ||
            !SystemParametersInfoW(SPI_GETFILTERKEYS, sizeof fk_was, &fk_was, 0))
            return;
        shortcuts_read = true;
        atexit(shortcuts_restore);  // (a plain exit; plat_terminate and plat_fatal_notice put them back themselves)
    }
    if (!allow && !shortcuts_off) {
        STICKYKEYS sk = sk_was;
        TOGGLEKEYS tk = tk_was;
        FILTERKEYS fk = fk_was;
        if (!(sk.dwFlags & SKF_STICKYKEYSON)) sk.dwFlags &= ~(DWORD)(SKF_HOTKEYACTIVE | SKF_CONFIRMHOTKEY);
        if (!(tk.dwFlags & TKF_TOGGLEKEYSON)) tk.dwFlags &= ~(DWORD)(TKF_HOTKEYACTIVE | TKF_CONFIRMHOTKEY);
        if (!(fk.dwFlags & FKF_FILTERKEYSON)) fk.dwFlags &= ~(DWORD)(FKF_HOTKEYACTIVE | FKF_CONFIRMHOTKEY);
        SystemParametersInfoW(SPI_SETSTICKYKEYS, sizeof sk, &sk, 0);
        SystemParametersInfoW(SPI_SETTOGGLEKEYS, sizeof tk, &tk, 0);
        SystemParametersInfoW(SPI_SETFILTERKEYS, sizeof fk, &fk, 0);
        shortcuts_off = true;
    } else if (allow && shortcuts_off) {
        SystemParametersInfoW(SPI_SETSTICKYKEYS, sizeof sk_was, &sk_was, 0);
        SystemParametersInfoW(SPI_SETTOGGLEKEYS, sizeof tk_was, &tk_was, 0);
        SystemParametersInfoW(SPI_SETFILTERKEYS, sizeof fk_was, &fk_was, 0);
        shortcuts_off = false;
    }
}

// End the process at once, skipping DLL teardown (from an atexit handler, after flushing).
int plat_exit_status;
void plat_terminate(void) {
    plat_accessibility_shortcuts(true);  // (the atexit handlers after this one don't run)
    TerminateProcess(GetCurrentProcess(), (UINT)plat_exit_status);
}
