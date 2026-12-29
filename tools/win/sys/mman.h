// mmap and mprotect for the tests that put synthetic game memory at a fixed address (Windows has no <sys/mman.h>; on its include path
// for those tests only, Makefile). Windows reserves 64 KB at a time and commits by page: a second block in a 64 KB
// already reserved is committed there.
#pragma once
#include <stdint.h>
#include <windows.h>
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_PRIVATE 0
#define MAP_ANONYMOUS 0
#define MAP_FIXED_NOREPLACE 0
#define MAP_FAILED ((void *)-1)
static inline void *mmap(void *at, size_t n, int prot, int flags, int fd, long long off) {
    (void)prot; (void)flags; (void)fd; (void)off;
    uintptr_t lo = (uintptr_t)at & ~(uintptr_t)0xffff, hi = ((uintptr_t)at + n + 0xffff) & ~(uintptr_t)0xffff;
    VirtualAlloc((void *)lo, hi - lo, MEM_RESERVE, PAGE_READWRITE);
    return VirtualAlloc(at, n, MEM_COMMIT, PAGE_READWRITE) ? at : MAP_FAILED;
}
static inline int mprotect(void *at, size_t n, int prot) {
    DWORD was;
    return VirtualProtect(at, n, prot & PROT_WRITE ? PAGE_READWRITE : prot ? PAGE_READONLY : PAGE_NOACCESS, &was) ? 0 : -1;
}
static inline int munmap(void *at, size_t n) { return VirtualFree(at, n, MEM_DECOMMIT) ? 0 : -1; }
