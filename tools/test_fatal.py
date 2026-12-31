#!/usr/bin/env python3
"""Compile the real dispatch.c with host stubs; no game, GPU or dialogs.

Run with clang on PATH: python tools/test_fatal.py
All temporary files stay in this checkout.
"""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent

HARNESS = r'''
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"
#include "control_mem.h"

static _Noreturn void test_abort(void);
static void (*test_signal(int sig, void (*handler)(int)))(int);
#define abort test_abort
#define signal test_signal
#include "dispatch.c"
#undef abort
#undef signal

static atomic_int ready, start, notices, parked, aborted, reset, in_trace;
static int reenter, early, fault, message, objects, model, stuck;
static _Alignas(8) char model_mem[0x2000];
static Cpu test_cpu;  // (objects) the guest registers the report reads
static void pause_thread(void) {
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
}
static void (*test_signal(int sig, void (*handler)(int)))(int) {
    assert(sig == SIGABRT && handler == SIG_DFL);
    atomic_fetch_add(&reset, 1);
    return SIG_DFL;
}
static _Noreturn void test_abort(void) {
    assert(atomic_load(&reset) == 1);
    atomic_fetch_add(&aborted, 1);
    pthread_exit(NULL);
    __builtin_unreachable();  // winpthreads does not declare pthread_exit noreturn
}
uint64_t plat_now_ns(void) { return 100; }
void plat_wait_until_ns(uint64_t t) {
    static __thread int sleeps;
    assert(t == 1000000100ull);
    while (stuck && !atomic_load(&in_trace)) pause_thread();  // (no time passes here: a busy PC could be late to the step it is stuck in)
    if (sleeps++ < (stuck ? 7 : 1)) return;  // the loser must sleep again, and write its line itself only if the report is stuck
    atomic_fetch_add(&parked, 1);
    while (!atomic_load(&aborted)) pause_thread();
    pthread_exit(NULL);  // release test workers only after the owner's stubbed abort
}
void plat_fatal_notice(void) {
    assert(atomic_fetch_add(&notices, 1) == 0);
    if (reenter) rt_fault_report("nested", 0, 0, 0);
    while (!model && atomic_load(&parked) != 2) pause_thread();
}
void plat_print_backtrace(void) {
    atomic_store(&in_trace, 1);
    if (early) rt_fatal_trace();
    if (reenter || model) return;
    while (atomic_load(&nlate_faults) != 2) pause_thread();  // both losers fault during the report
    while (stuck && atomic_load(&parked) != 2) pause_thread();
}
Cpu *kernel_current_cpu(void) { return objects || model ? &test_cpu : NULL; }
bool control_mem_peek(uint64_t a, void *b, size_t n) {  // (objects) 0x1000 bytes of heap: each word holds twice its offset
    if (model) {  // (model) the first 0x2000 bytes of heap hold a small model file at 0x1000, its material at 0x1800
        if (a < HEAP_BASE || a + n > HEAP_BASE + 0x2000) return false;
        memcpy(b, (const char *)model_mem + (a - HEAP_BASE), n);
        return true;
    }
    if (!objects) abort();
    if (a < HEAP_BASE || a + n > HEAP_BASE + 0x1000) return false;
    for (size_t k = 0; k < n / 8; k++) ((uint64_t *)b)[k] = (a - HEAP_BASE) / 8 * 0x10 + 0x10 * k;
    return true;
}
int fs_recent_files(const char **out, int max) { (void)out; (void)max; return 0; }
const char *fs_damaged_note(void) { return NULL; }
void gfc_recent_report(void) {}  // (runtime/game_file_check.c)
const char *plat_symbol(uint64_t pc, uint64_t *offset) { (void)pc; (void)offset; return NULL; }

// Unused runtime dependencies must still resolve on PE/COFF.
CoreBestWait g_core_best_wait[4];
volatile int g_rt_unwind;
uint64_t loader_find_symbol(const char *s) { (void)s; abort(); }
const char *loader_symbol_at(uint64_t a, uint64_t *o) { (void)a; (void)o; abort(); }
void plat_commit(uint64_t a, uint64_t n) { (void)a; (void)n; abort(); }
const GameLibTables *gamelib_tables(void) { abort(); }
void rt_unwind_point(void) { abort(); }
void kernel_preempt(KThread *t) { (void)t; abort(); }
int plat_protect(uint64_t a, uint64_t n, int p) { (void)a; (void)n; (void)p; abort(); }
uint32_t kernel_current_thread_handle(void) { abort(); }
void kernel_log_guest_chain(void) { abort(); }
void plat_crash_handler_install(void) { abort(); }
int loader_rebind_plt(uint64_t f, uint64_t t) { (void)f; (void)t; abort(); }
GuestFn codemods_resolve(uint64_t pc) { (void)pc; abort(); }
int g_opt[OPT_COUNT];
#ifdef __linux__
__attribute__((section("hle_impls"), used)) static const HleImpl hle_anchor = {0, 0};
#endif

static void *worker(void *arg) {
    (void)arg;
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&start)) pause_thread();
    if (fault) rt_fault_report("synthetic", 0, 0, 0);
    if (message) FATAL("synthetic reason %d\n", 42);
    rt_fatal_trace();
}
int main(int argc, char **argv) {
    assert(argc == 2);
    reenter = !strcmp(argv[1], "reentry");
    early = !strcmp(argv[1], "early-reentry");
    fault = !strcmp(argv[1], "fault");
    message = !strcmp(argv[1], "message");
    objects = !strcmp(argv[1], "objects");
    stuck = !strcmp(argv[1], "stuck");
    test_cpu.x[19] = HEAP_BASE + 0x100;  // dumped
    test_cpu.x[21] = HEAP_BASE + 0x100;  // (the same object again: once)
    test_cpu.x[22] = HEAP_BASE + 0x104;  // (unaligned)
    test_cpu.x[24] = MAIN_BASE + 0x1000;  // (the game's module, not the heap)
    test_cpu.x[26] = HEAP_BASE + 0x2000;  // (not readable)
    test_cpu.x[28] = HEAP_BASE + 0x200;  // dumped
    test_cpu.x[0] = HEAP_BASE + 0x300;  // (not callee-saved)
    if ((model = !strcmp(argv[1], "model"))) {
        memset(&test_cpu, 0, sizeof test_cpu);
        test_cpu.x[1] = HEAP_BASE + 0x1804;                              // (inside the material, not its start)
        test_cpu.x[21] = HEAP_BASE + 0x100;                              // an object whose first word is the material
        test_cpu.x[22] = HEAP_BASE + 0x1800;                             // (the same material again: once)
        *(uint64_t *)(model_mem + 0x100) = HEAP_BASE + 0x1800;
        memcpy(model_mem + 0x1000, "FRES    ", 8);
        *(uint32_t *)(model_mem + 0x100c) = 0xcfeff;
        *(uint32_t *)(model_mem + 0x1010) = 0x202;                       // the file's name
        *(uint32_t *)(model_mem + 0x101c) = 0x1000;                      // its size
        memcpy(model_mem + 0x1200, "\x07\0FileOne", 10);
        memcpy(model_mem + 0x1800, "FMAT", 4);
        *(uint64_t *)(model_mem + 0x1810) = HEAP_BASE + 0x1300;
        memcpy(model_mem + 0x1300, "\x06\0Mt_One", 9);
        *(uint8_t *)(model_mem + 0x18a9) = 3;                            // three textures: there; nowhere; not in the object
        *(uint64_t *)(model_mem + 0x1830) = HEAP_BASE + 0x1900;
        *(uint64_t *)(model_mem + 0x1838) = HEAP_BASE + 0x1920;
        *(uint64_t *)(model_mem + 0x150) = HEAP_BASE + 0x1940;
        *(uint64_t *)(model_mem + 0x1900) = *(uint64_t *)(model_mem + 0x1910) = *(uint64_t *)(model_mem + 0x1940) = HEAP_BASE;
        for (int i = 0; i < 3; i++) {
            *(uint64_t *)(model_mem + 0x1920 + 8 * i) = HEAP_BASE + 0x1960 + 8 * (uint64_t)i;
            memcpy(model_mem + 0x1960 + 8 * i, (const char *[3]){"\x03\0T_0", "\x03\0T_1", "\x03\0T_2"}[i], 6);
        }
        memcpy(model_mem + 0x1400, "FRES    ", 8);                       // (these letters alone aren't a file)
    }
    int n = reenter || early || model ? 1 : 3;
    pthread_t threads[3];
    for (int i = 0; i < n; i++) assert(!pthread_create(&threads[i], NULL, worker, NULL));
    while (atomic_load(&ready) != n) pause_thread();
    atomic_store(&start, 1);
    for (int i = 0; i < n; i++) assert(!pthread_join(threads[i], NULL));
    assert(atomic_load(&notices) == (early ? 0 : 1));
    assert(atomic_load(&parked) == (reenter || early || model ? 0 : 2));
    assert(atomic_load(&aborted) == 1);
    return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='fatal-test-', dir=ROOT) as work:
        source = Path(work) / 'fatal.c'
        exe = Path(work) / ('fatal.exe' if os.name == 'nt' else 'fatal')
        source.write_text(HARNESS, encoding='utf-8')
        env = dict(os.environ, TMP=work, TEMP=work, TMPDIR=work)
        flags = ['-Wl,--exclude-all-symbols', '-D_FILE_OFFSET_BITS=64', '-D_CRT_RAND_S'] if os.name == 'nt' else []
        subprocess.run(['clang', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-function', '-Wno-format', '-std=gnu11', '-pthread', '-DSW_RUNTIME',
                        '-ffunction-sections', '-fdata-sections', '-fuse-ld=lld', '-Wl,--gc-sections',
                        *flags, '-I', str(ROOT / 'runtime'), str(source), '-o', str(exe)],
                       check=True, timeout=60, env=env)
        for case in ('trace', 'fault', 'message', 'reentry', 'early-reentry', 'objects', 'model', 'stuck'):
            run = subprocess.run([str(exe), case], capture_output=True, text=True, timeout=10)
            assert run.returncode == 0, run.stdout + run.stderr
            lines = run.stderr.splitlines()
            secondary = [s for s in lines if s.startswith('FATAL: another fault on thread ')]
            assert len(secondary) == (0 if 'reentry' in case or case == 'model' else 2), run.stderr
            assert all(s.endswith(' while reporting the first one') for s in secondary), run.stderr
            # The report's lines stay whole: the others' come after it, or before what follows a step it is stuck in.
            if case == 'stuck':
                assert set(secondary) == set(lines[1:3]), run.stderr
            else:
                assert lines[len(lines) - len(secondary):] == secondary, run.stderr
            assert lines.count('host backtrace (guest functions are f_<addr>):') == 1, run.stderr
            assert sum(s.startswith('*** ') for s in lines) == (1 if case == 'fault' else 0), run.stderr
            assert lines.count('FATAL: synthetic reason 42') == (1 if case == 'message' else 0), run.stderr
            dumps = [s for s in lines if s.startswith('  [x')]
            if case == 'objects':  # the objects in x19-x28, 16 words each in two lines (#1805)
                assert dumps == ['  [x19] 200 210 220 230 240 250 260 270', '  [x28] 400 410 420 430 440 450 460 470'], run.stderr
                assert lines[lines.index(dumps[0]) + 1] == '       280 290 2a0 2b0 2c0 2d0 2e0 2f0', run.stderr
            elif case != 'model':
                assert not dumps, run.stderr
            models = [s for s in lines if ' of the model file ' in s]  # (SWMMPlus #33)
            assert models == (['  x21: FMAT Mt_One of the model file FileOne'] if case == 'model' else []), run.stderr
            missing = [s for s in lines if ' without its texture ' in s]  # (#1762)
            assert missing == (['    without its texture 1, T_1 (in both)', '    without its texture 2, T_2 (in the object only)']
                               if case == 'model' else []), run.stderr
            print(f'{case}: PASS ({0 if case == "early-reentry" else 1} notice, '
                  f'one abort, {len(secondary)} secondary lines)')


if __name__ == '__main__':
    main()
