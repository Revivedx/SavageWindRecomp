// Host OS layer: everything the runtime needs that differs between Linux, macOS and Windows.
// Implementations: runtime/platform/linux.c, macos.c and windows.c (the Makefile picks one).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#ifdef _WIN32
#include "platform/win_compat.h"
#elif defined(__linux__)
#include "platform/linux_compat.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---- guest address space
// Claim [lo, hi) for the guest at exactly that address, readable/writable (pages may be backed lazily).
bool plat_reserve_guest(uint64_t lo, uint64_t hi);
// Make sure [addr, addr+size) inside the guest window is backed (before the OS itself writes there, e.g.
// file reads); a no-op where the whole window is backed from the start.
void plat_commit(uint64_t addr, uint64_t size);
// Give the backing of [addr, addr+size) inside the guest window back to the OS (the guest unmapped it): the pages
// read as zero if anything touches them again (Windows: committed again on the first access). The window stays claimed.
void plat_decommit(uint64_t addr, uint64_t size);
// The first run of committed memory at or after addr and before end: *a .. *e (false: none). For reading the game's
// memory from a thread of ours without committing what the game never touched (runtime/rupees.c).
bool plat_committed_range(uint64_t addr, uint64_t end, uint64_t *a, uint64_t *e);
// In-place reboot: every page of [lo, hi) back to zero (and unbacked), the window still claimed.
bool plat_reset_guest(uint64_t lo, uint64_t hi);
// Vulkan sparse guest-heap backing: the heap's pages commit as they are touched, 64 KiB at a time.
bool plat_guest_sparse_heap_enabled(void);
#ifdef _WIN32
void plat_guest_sparse_heap_configure(bool auto_on);  // (auto_on: what sparse_heap = auto picks for this GPU)
void plat_guest_sparse_heap_off(void);  // (this run: the GPU can't; before the heap has its memory)
bool plat_guest_commit_sparse_range(uint64_t addr, uint64_t size);
#endif
enum { PLAT_PROT_NONE = 0, PLAT_PROT_READ = 1, PLAT_PROT_RW = 3 };
int plat_protect(uint64_t addr, uint64_t size, int prot);  // 0 on success
// The processor time a thread has used so far, in ns, counted exactly (Windows: the thread's cycle count, not the
// sampled times that miss threads running in short bursts); 0 where that is not available. For the log's [perf] lines.
uint64_t plat_thread_cpu_ns(pthread_t th);
#ifdef __linux__
// (opt tex_track, runtime/nvn/vulkan/textrack.c sets it) A write to a page it made read-only: the crash handler calls
// it for SIGSEGV with SEGV_ACCERR, before rt_fault_watch; true: the page is writable again, the write is retried.
// Signal context: it takes no lock and allocates nothing.
extern bool (*plat_write_trap)(uint64_t addr);
bool plat_write_trap_ready(void);  // whether SIGSEGV still goes to the runtime's crash handler (not a library's)
#endif
#define PLAT_PAGE 0x4000ull  // largest page size we deal with (macOS 16K; multiple of Windows' 4K)
// The 4K pages of [addr, addr + size) (in the guest window) written since the last call for them, which the call
// resets: their addresses into pages (ascending, at most max). -1: not known here (only Windows tracks them: the
// window is reserved with MEM_WRITE_WATCH), or more than max were written (then any page may have been).
long plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, size_t max);
// Whether any 4K page of [addr, addr + size) was written since plat_written_pages last reset it (1 / 0), without
// resetting anything. -1: not known here.
int plat_any_written(uint64_t addr, uint64_t size);

// ---- time
uint64_t plat_now_ns(void);                // monotonic
void plat_sleep_until_ns(uint64_t t);      // precise wait for plat_now_ns() >= t
void plat_wait_until_ns(uint64_t t);       // wait for plat_now_ns() >= t without spinning (the OS timer's precision)
void plat_thread_realtime(uint64_t period_ns);  // periodic timing thread (vsync): don't coalesce its timers
void plat_thread_elevate(void);            // latency-critical thread (game main, render, recorder): favor P-cores on hybrid architectures
void plat_thread_background(void);         // a thread of long work (setup's shaders): runs where nothing else wants the core
// The memory in bytes that can still be taken without the system pushing something out to the disk for it. 0: not known
uint64_t plat_memory_free(void);
#ifdef _WIN32
uint64_t plat_commit_free(void);  // (0: not known)
#endif
int plat_cpu_count(void);       // logical processors this process may run on (its affinity, after plat_cpu_placement)
int plat_core_count(void);      // physical cores among them (0: not known on this system)
// Whether a thread that waits for work a few microseconds away spins for it before it sleeps (the recorder thread,
// ksync.c's condition waits), when no setting says. Spinning needs a processor nothing else wants: with fewer than 6
// logical processors there is none (as before), and with 4 cores or fewer the processors beyond the cores are the
// working threads' SMT siblings. On the Steam Deck (4 cores, 8 threads, 15 W for CPU and GPU together) the two spins
// were 16% of the process's CPU time and gave no frame rate: 75.2-75.7 fps with them, 75.2-75.5 without.
static inline bool plat_spin_default(void) {
    int cores = plat_core_count();
    return plat_cpu_count() >= 6 && !(cores > 0 && cores <= 4);
}
// (game start) SAVAGEWIND_ONE_PER_CORE=1: the game runs on one logical processor per core. It runs on all of them
// without it. One per core was the default on Windows from Alpha 5 to 0.7.2, for processors with SMT and 4 cores or
// more: it was 6% faster on a Ryzen 5 5600X then. Measured again for 0.7.3 that gain was gone (84.0 fps against 83.5,
// 1% of the frames over 19.2 ms against 17.8; held to 4 of its cores 73.1 fps against 72.6, 5% of the frames over 21.5
// ms against 16.9), and a Core i5-12400F lost with it: frames of 9-14 ms with hundreds of hitches, against 8.35 ms (its
// 120 fps limit) and 1-3 (#1803).
void plat_cpu_placement(void);

// ---- process
void plat_init(void);                                // first thing in main()
bool plat_exe_path(char *buf, size_t size);
// Another process of a program with this one's file name, other than those this one was started from (a restart's waits
// for it). Windows only: false elsewhere.
bool plat_same_program_running(void);
const char *plat_log_path(void);  // the log file this run writes ("": stderr goes to a console, pipe or file)
void plat_exec(char *const argv[]);  // replace the process (NULL = same command line); returns only on failure
// The same, keeping the exit status on Windows too (the new process's becomes this one's): only for restarts at
// start-up, before a window or a lock is open, as the parent stays until the child ends there.
void plat_exec_wait(char *const argv[]);
#if defined(_WIN32) || defined(__linux__)
void plat_terminate(void);  // end the process now, skipping DLL teardown (with plat_exit_status)
extern int plat_exit_status;  // (0; a command that failed sets it: an atexit handler can't see the status)
#endif
// Windows: false turns off the accessibility shortcuts (Shift five times: Sticky Keys) where their feature is off,
// true puts them back as they were (the game's window has the focus or not). Elsewhere nothing.
void plat_accessibility_shortcuts(bool allow);

// Child processes (game code generator and compiler, game-file setup). stdout + stderr go to log_path (NULL = /dev/null).
typedef intptr_t PlatProc;  // 0 = failed to start
// background: below the normal priority, and so is what it starts: work that gives way to the PC's other programs.
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log, bool background);
// Another program on its own (Configuration opening SWMM+): not tied to this process - it keeps running after this one
// ends (no kill-on-close job, its own session), its working folder its own. False: it couldn't be started.
bool plat_start_program(const char *const argv[]);
int plat_proc_wait(PlatProc p, bool block);  // exit code, or -1 while still running (block = false)
void plat_proc_kill(PlatProc p);             // end it and what it started (then it's gone: no wait)
bool plat_remove_tree(const char *dir);      // rm -rf
// The file at path written out to the disk (fsync), through a descriptor of its own: the file may be renamed or deleted
// meanwhile (Windows: the handle shares delete). False if it can't be opened or flushed.
bool plat_file_flush(const char *path);
#ifdef _WIN32
#define PLAT_EXE_SUFFIX ".exe"
// Windows' own error for the last plat_spawn of this thread (0: it started).
extern __thread unsigned long plat_spawn_error;
// Is it an error of Smart App Control or another app control policy: a file Windows doesn't let run for not being signed
// or known (#2000)? winerror.h ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION and ..._REPUTATION_*.
static inline bool plat_app_control_error(unsigned long e) {
    return e == 4551 || (e >= 4556 && e <= 4559) || (e >= 4580 && e <= 4582);
}
#define PLAT_VENV_PYTHON "venv/Scripts/python.exe"  // relative to the venv's parent
#else
#define PLAT_EXE_SUFFIX ""
#define PLAT_VENV_PYTHON "venv/bin/python"
#endif

#ifdef _WIN32
// The display's peak luminance from the active Windows HDR calibration ICC profile (MHC2 tag, nits), 0 if unknown.
// hwnd: the game window (SDL_PROP_WINDOW_WIN32_HWND_POINTER), may be NULL. profile: the applied ICC file name.
int plat_hdr_peak_nits(void *hwnd, char *profile, size_t profile_size);
#ifdef _WIN32
bool plat_directinput_works(void);  // DirectInput starts on this PC, the way SDL starts it
#endif
// Windows' graphics adapters (DXGI's, software ones left out; up to max), for the log beside Vulkan's devices (#1806)
typedef struct { char name[128]; unsigned vendor; uint64_t luid, vram_mb; } PlatGpuAdapter;
int plat_gpu_adapters(PlatGpuAdapter *out, int max);
// Windows' graphics preference for this program (Settings > System > Display > Graphics), as stored: false if none
bool plat_gpu_preference(char *out, size_t size);
#endif

// ---- diagnostics
// Name of the host function containing pc (guest functions are f_<addr>), NULL if unknown.
const char *plat_symbol(uint64_t pc, uint64_t *offset);
void plat_print_backtrace(void);
void plat_fatal_notice(void);  // a fatal error is about to end the process: tell the user (Windows release: message box)
void plat_crash_handler_install(void);  // per thread where the OS needs it (alternate signal stack)
// Called by the crash handler (runtime/dispatch.c): true = fault handled (watchpoint), resume.
bool rt_fault_watch(uint64_t fault_addr, uint64_t host_pc);
extern int g_fault_is_write;  // set by the platform handler before rt_fault_watch: 1 write, 0 read (or unknown)
void rt_fault_report(const char *what, uint64_t fault_addr, uint64_t host_pc, uint64_t host_lr) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
