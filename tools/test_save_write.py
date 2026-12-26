#!/usr/bin/env python3
"""runtime/services/fs.c write_whole: a write the system cuts short is finished, or it is an error. No game files.

The cut is a real one: the process's file size limit (RLIMIT_FSIZE) makes pwrite take only the part below it."""
import os
from pathlib import Path
import subprocess
import tempfile

SETUP = r'''
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static int mode, calls, asked, last_errno;  // mode 0: the system's pwrite
static ssize_t part(int fd, const void *p, size_t n, off_t off) {
    calls++;
    if (mode == 1 && calls == 1) return pwrite(fd, p, n / 3, off);
    if (mode == 2 && calls == 1) { errno = EINTR; return -1; }
    if (mode == 3) return 0;
    if (mode == 4 && calls == 1) { errno = EACCES; return -1; }
    return pwrite(fd, p, n, off);
}
static bool fs_retry(int *tries, const char *op, const char *path) {
    assert(!strcmp(op, "write") && !strcmp(path, "a save"));
    asked++, last_errno = errno;
    return mode == 4 && !(*tries)++;
}
#define pwrite part
'''

MAIN = r'''
#undef pwrite
#define SIZE 1027248
static char data[SIZE], back[SIZE + 8];
static int fresh(int m) {
    FILE *f = tmpfile();
    assert(f);
    mode = m, calls = asked = last_errno = errno = 0;
    return dup(fileno(f));
}
static void whole(int fd, off_t off) {
    assert(pread(fd, back, SIZE + 8, off) == SIZE && !memcmp(back, data, SIZE));
    close(fd);
}
int main(void) {
    for (int i = 0; i < SIZE; i++) data[i] = (char)(i * 31 + i / 4096 + 1);
    int fd = fresh(0);
    assert(write_whole(fd, data, SIZE, 0, "a save") && calls == 1 && !asked);
    whole(fd, 0);
    fd = fresh(0);
    assert(write_whole(fd, data, 0, 0, "a save") && !calls);
    close(fd);
    fd = fresh(1);  // cut short once, away from the file's start
    assert(write_whole(fd, data, SIZE, 4096, "a save") && calls == 2 && !asked);
    whole(fd, 4096);
    fd = fresh(2);  // interrupted: again, not a failure
    assert(write_whole(fd, data, SIZE, 0, "a save") && !asked);
    whole(fd, 0);
    fd = fresh(3);  // nothing taken and no error: a full disk, not an endless loop
    assert(!write_whole(fd, data, SIZE, 0, "a save") && calls == 1 && last_errno == ENOSPC);
    close(fd);
    fd = fresh(4);  // the wait for another program still works
    assert(write_whole(fd, data, SIZE, 0, "a save") && asked == 1);
    whole(fd, 0);
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit lim = {512000, 512000};
    assert(!setrlimit(RLIMIT_FSIZE, &lim));
    fd = fresh(0);
    assert(!write_whole(fd, data, SIZE, 0, "a save") && last_errno == EFBIG && asked == 1);
    struct stat sb;
    assert(!fstat(fd, &sb) && sb.st_size == 512000);
    puts("save write: ok");
    return 0;
}
'''


def main():
    if os.name == 'nt':
        print('save write: skipped (no file size limit to set on Windows)')
        return
    source = (Path(__file__).resolve().parent.parent / 'runtime/services/fs.c').read_text(encoding='utf-8')
    start = source.index('static bool write_whole(')
    body = source[start:source.index('\n}\n', start) + 3]
    with tempfile.TemporaryDirectory() as tmp:
        code, exe = Path(tmp, 'test.c'), Path(tmp, 'test')
        code.write_text(SETUP + body + MAIN, encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', str(code), '-o',
                        str(exe)], check=True)
        subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == '__main__':
    main()
