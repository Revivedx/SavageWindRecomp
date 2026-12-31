// Runtime-internal declarations.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>

#include "cpu.h"
#include "platform.h"

#ifdef __cplusplus
extern "C" {
#endif

// One line = one write. stderr is unbuffered (so nothing is lost in a crash), and fprintf on an unbuffered stream
// writes every piece of the format on its own; on Windows that cost ~2 ms per piece, so the fps line stalled the
// render thread for ~55 ms every interval. Format into a buffer first and write it once.
#include <stdarg.h>
#include <stdint.h>
// The log stops taking these lines at RT_LOG_CAP bytes (#1533: a line repeated every frame filled a disk with a 112 GB
// savagewind.log). What was written before stays, so the line that repeats is still there to read; crash reports are
// written straight to stderr, not through here, and still reach the file. rt_log_bytes: runtime/dispatch.c.
#ifndef RT_LOG_CAP
#define RT_LOG_CAP (256ull << 20)
#endif
extern uint64_t rt_log_bytes;
void rt_log_capped(void);
static inline void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static inline void rt_log(const char *fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;  // (cut off, never longer than one line in practice)
    uint64_t before = __atomic_fetch_add(&rt_log_bytes, (uint64_t)n, __ATOMIC_RELAXED);
    if (before >= RT_LOG_CAP) return;
    if (before + (uint64_t)n >= RT_LOG_CAP) { rt_log_capped(); return; }
    fwrite(buf, 1, (size_t)n, stderr);
}
#define LOG(...) rt_log(__VA_ARGS__)
#define FATAL(...) rt_fatal("FATAL: " __VA_ARGS__)

// ---- address space layout (guest addresses == host addresses)
// macOS reserves 0x2_0000_0000-0x70_0000_0000, and guest addresses must fit in 39 bits, so the
// guest lives in a 15.5 GB window (Windows: 17.5) at 0x70_0000_0000 claimed at startup (see main.c). It holds the
// heap at its largest (game_memory_mb, HEAP_MAX below); only what the game maps in it is committed.
#define GUEST_LO     0x7000000000ull
#ifdef _WIN32
#define GUEST_HI     0x7460000000ull   // (17.5 GB: game_memory.h's Maximum is Windows only)
#else
#define GUEST_HI     0x73E0000000ull
#endif
#define GUEST_HI_SAID 0x73E0000000ull  // the end the game is told without Maximum (kernel.c svcGetInfo)
// The exefs modules (main, subsdk0..9, sdk) sit back to back from MAIN_BASE, main first, as tools/layout.py
// places them; the game code library says where each one is (runtime/gamelib.h). Both bounds: tools/layout.py too.
#define MAIN_BASE    0x7000000000ull
#define MODULES_END  0x7080000000ull
#define CODE_MODS_SIZE 0x4000000ull    // free room right before the sdk for code mods (tools/layout.py CODE_MODS_SIZE)
#define HLE_BASE     0x7080000000ull   // fake addresses for host-implemented functions
#define HLE_SIZE     0x0000100000ull
#define TLS_BASE     0x7090000000ull
#define TLS_SIZE     0x0000100000ull
#define HLE_HEAP     0x7092000000ull   // guest-visible memory owned by host code
#define HLE_HEAP_SIZE 0x000E000000ull
#define ALIAS_BASE   0x7100000000ull   // alias region (svcMapMemory targets)
#define ALIAS_SIZE   0x0100000000ull
#define HEAP_BASE    0x7240000000ull
// The heap's limit: 3.25 GB for the game's own 3120 MB heap, more with game_memory_mb (kernel_memory_setup, set once
// at start, before the renderer sizes its view of the heap). At most HEAP_BASE + HEAP_MAX_LARGEST, inside GUEST_HI.
#define HEAP_MAX_CONSOLE 0x00D0000000ull   // 3.25 GB
#ifdef _WIN32
#define HEAP_MAX_LARGEST 0x0210000000ull   // 8.25 GB: an 8192 MB heap (game_memory.h) and the same room the game's own has
#else
#define HEAP_MAX_LARGEST 0x0190000000ull   // 6.25 GB: a 6144 MB one
#endif
extern uint64_t g_heap_max;
#define HEAP_MAX     g_heap_max

// ---- loader.c
typedef struct Module {
    const char *name;
    uint64_t base, size;
    uint64_t text_off, text_size, ro_off, ro_size, data_off, data_size;
    uint64_t dynamic, init, fini, init_array, init_array_sz, fini_array, fini_array_sz;
    uint64_t symtab, strtab, nsyms;
} Module;

#define MAX_MODULES 12  // main, subsdk0..9, sdk

#define MAX_CODE_MODS 10

extern Module g_modules[MAX_MODULES + MAX_CODE_MODS];  // in load order, then the code mods' (runtime/codemods.c)
extern int g_nmodules;
void loader_load(const char *exefs_dir);  // (again after a reboot: modules are reloaded into wiped memory)
Module *loader_module(const char *name);  // NULL if the game has no such module
uint64_t loader_find_symbol(const char *name);
uint64_t loader_find_symbol_in(const char *module, const char *name);  // an export of that module only
const char *loader_symbol_at(uint64_t addr, uint64_t *offset);
int loader_rebind_plt(uint64_t from, uint64_t to);  // the PLT slots holding from now hold to; returns how many

// ---- dispatch.c
typedef void (*HostFn)(Cpu *c);
void dispatch_init(void);
GuestFn dispatch_lookup(uint64_t addr);
uint64_t hle_register(const char *name, HostFn fn);  // returns fake guest address
HostFn hle_lookup_impl(const char *name);
// The guest function at guest_addr runs fn instead: through rt_dispatch, and through every PLT slot that binds it.
void hle_override(uint64_t guest_addr, HostFn fn, const char *name);
HostFn hle_function(uint64_t stub);  // the host function a fake address stands for (NULL: not implemented, or no stub)
uint64_t hle_override_stub(uint64_t guest_addr);  // the host stub address the override's PLT slots hold, else 0
void rt_fatal_trace(void) __attribute__((noreturn));
void rt_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
extern void (*rt_crash_memory_note)(void);  // (runtime/blood_moon.c) the resource heaps and the texture pool, once the rest is out
extern void (*rt_crash_note)(void);  // (set by the Vulkan recorder) what it was handing the driver, printed by rt_fatal_trace
extern void (*rt_setup_crash_note)(void);  // (set by the shader precompilation) what the driver was compiling
extern void (*rt_pipe_crash_note)(void);  // (set by the pre-warm) the pipeline this thread was making
void crash_handler_install(void);  // per thread (alternate signal stack)

// ---- kernel.c
typedef struct KThread KThread;
void kernel_init(void);
void kernel_stop_threads(void (*idle)(void));  // reboot: unwind every guest thread and join it (idle: called while waiting)
void kernel_reset(void);                       // reboot: empty handle table, memory map, thread list
KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio);
void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4);
uint32_t kernel_current_thread_handle(void);
Cpu *kernel_current_cpu(void);

// ---- ipc.c
typedef struct Service Service;
int ipc_handle_request(Cpu *c, uint32_t handle);
uint32_t ipc_connect_named_port(const char *name);

// ---- in-place reboot (main.c): boot again or go back to the start screen without leaving the process
enum { RT_REBOOT_NONE, RT_REBOOT_GAME, RT_REBOOT_TITLE };  // GAME: boot again at once; TITLE: start screen
void rt_request_reboot(int kind);  // any thread; the window loop (ui_run) returns it and main() carries it out
int rt_reboot_requested(void);
extern volatile int g_rt_unwind;   // set while guest threads are being stopped (kernel.c)
void rt_unwind_point(void);        // guest threads: unwind to thread_main if a reboot is stopping them

// Live experiment switches of the guest's threads (cpuopts bits 1024 and 2048, nvn/vulkan/exec.c stage_cpu_publish):
// plain variables, so that the paths they steer read no more than a load. Default off.
extern volatile int g_opt_dispatch_fast;  // dispatch.c: the indirect-call dispatch with the per-thread table (dispatch_fast)
extern volatile int g_opt_cb_unlink;      // nvn/cmdbuf.c: a command buffer leaves the registry in constant time

// ---- ui (runtime/nvn/metal.m)
int ui_run(void);  // window loop; returns the reboot kind requested (the window stays open)

// ---- helpers
void guest_call(Cpu *c, uint64_t addr);   // call guest function at addr (saves/restores x30)
// Puts back the registers kept (Cpu keep = *c) before calling guest functions on a running thread's Cpu. Never with
// *c = keep: preempt isn't a register, the kernel sets it from other threads, and a copy from before the calls wiped a
// request made during them. The thread then kept its core from a better one until its next syscall, up to 40 ms (#1947).
static inline void cpu_put_back(Cpu *c, const Cpu *keep) {
    memcpy(c, keep, offsetof(Cpu, preempt));
    memcpy(c->v, keep->v, sizeof c->v);
}
uint64_t guest_sym(const char *name);     // cached loader_find_symbol, fatal if missing
void *hle_alloc(uint64_t size);           // zeroed guest-visible memory (never freed)
extern const char *g_romfs_dir;
extern uint64_t g_program_id;     // from main.npdm's ACI0 (runtime/main.c); 0 before boot
uint64_t fs_aoc_base_id(void);    // add-on content: the base id, and whether index's image is set up (services/fs.c)
uint64_t fs_shrine_pack_max(void);  // the biggest shrine / Divine Beast pack of the mods in use (0: none)
bool fs_aoc_present(int index);

#ifdef __cplusplus
}  // extern "C"
#endif
