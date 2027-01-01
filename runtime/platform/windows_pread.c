// Windows: POSIX pread and pwrite (win_compat.h). A file of its own, for the tests that build a few of the runtime's sources
#include <errno.h>
#include <io.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <windows.h>

#include "win_compat.h"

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
            // (another program holding the bytes: fs.c waits for it; a full disk said as one)
            errno = e == ERROR_LOCK_VIOLATION || e == ERROR_SHARING_VIOLATION ? EACCES
                  : e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL ? ENOSPC : EIO;
            return done ? (ssize_t)done : -1;
        }
        if (!got) break;
        done += got;
    }
    return (ssize_t)done;
}
ssize_t pread(int fd, void *buf, size_t n, off_t off) { return prw(fd, buf, n, off, false); }
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) { return prw(fd, (void *)buf, n, off, true); }
