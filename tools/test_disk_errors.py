#!/usr/bin/env python3
"""runtime/services/fs.c: a disk that fails an operation on a save leaves a line in the log, and a playthrough that can't
be read is waited for with a notice, not taken for an empty one. No game files. fs.c's own IFile and IFileSystem run here on a scratch folder; one system call at a time is made to fail."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
CODE = r'''
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hle.h"
#include "ipc.h"

// The call named here fails with broken_errno, after letting `after` of them through
static const char *broken = "";
static int broken_errno = EIO;
static int after;
static bool fails(const char *call) {
    if (strcmp(broken, call) || after-- > 0) return false;
    errno = broken_errno;
    return true;
}
static ssize_t t_pread(int fd, void *b, size_t n, off_t off) {
    if (!strcmp(broken, "cut")) return broken = "pread", pread(fd, b, n / 3, off);  // (what came before the bad sector)
    return fails("pread") ? -1 : pread(fd, b, n, off);
}
static ssize_t t_pwrite(int fd, const void *b, size_t n, off_t off) {
    return fails("pwrite") ? -1 : pwrite(fd, b, n, off);
}
static int t_open(const char *p, int flags, ...) {
    mode_t m = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        m = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (fails("open")) return -1;
    return (flags & O_CREAT) ? open(p, flags, m) : open(p, flags);
}
static int host_work, core_held;  // (core_held: a flush or an exchange with the game's core not given up)
static int t_fsync(int fd) { return core_held += !host_work, fails("fsync") ? -1 : fsync(fd); }
static int t_rename(const char *p, const char *q) { return core_held += !host_work, fails("rename") ? -1 : rename(p, q); }
static int t_close(int fd) { int r = close(fd); return fails("close") ? -1 : r; }
static int t_fstat(int fd, struct stat *s) { return fails("fstat") ? -1 : fstat(fd, s); }
static int t_stat(const char *p, struct stat *s) { return fails("stat") ? -1 : stat(p, s); }
static int t_ftruncate(int fd, off_t n) { return fails("ftruncate") ? -1 : ftruncate(fd, n); }
static int t_unlink(const char *p) {
    if (!strcmp(broken, "gone")) return unlink(p), errno = ENOENT, -1;  // (another program deleted it first)
    return fails("unlink") ? -1 : unlink(p);
}
static int t_mkdir(const char *p, mode_t m) { return fails("mkdir") ? -1 : mkdir(p, m); }
static int t_thread(pthread_t *t, const pthread_attr_t *a, void *(*f)(void *), void *arg) {
    (void)t, (void)a, (void)f, (void)arg;
    return EAGAIN;  // no flusher: Flush is done by the caller
}
#define pread t_pread
#define pwrite t_pwrite
#define open t_open
#define fsync t_fsync
#define rename t_rename
#define close(fd) t_close(fd)
#define fstat(fd, s) t_fstat(fd, s)
#define stat(p, s) t_stat(p, s)
#define ftruncate t_ftruncate
#define unlink t_unlink
#define mkdir t_mkdir
#define pthread_create t_thread
#undef SERVICE
#define SERVICE(name, fn) __attribute__((unused)) static void fn(Service *s, IpcReq *req, IpcResp *resp)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) __attribute__((unused)) static void fn(void)
#include "services/fs.c"
#undef open
#undef pwrite
#undef close
#undef stat
#undef unlink

Settings g_settings;
uint64_t rt_log_bytes;
_Atomic uint64_t g_perfcount[PC_COUNT];
volatile int g_rt_unwind;
const char *g_romfs_dir;
void rt_log_capped(void) {}
bool mods_find_file(const char *sub, const char *rel, char *out, size_t n, char *mod, size_t mn) {
    (void)sub, (void)rel, (void)out, (void)n, (void)mod, (void)mn;
    return false;
}
uint8_t *gf_load(const char *p, size_t max, size_t *n) { (void)p, (void)max, (void)n; return NULL; }
const char *sp_session_save_dir(void) { return g_save_dir; }
ScCode sc_history_capture(const char *d, ScReport *r) { (void)d, (void)r; return SC_OK; }
void sc_report_free(ScReport *r) { (void)r; }
void kernel_watch_write(const char *what, uint64_t a, uint64_t n) { (void)what, (void)a, (void)n; }
void kernel_host_work_begin(void) { host_work++; }
void kernel_host_work_end(void) { host_work--; }
void kernel_save_thread(void) {}
void guest_os_write_begin(uint64_t a, uint64_t n) { (void)a, (void)n; }
void guest_os_write_end(void) {}
uint64_t plat_now_ns(void) { return 0; }
void plat_sleep_until_ns(uint64_t t) { (void)t; }
static int notices, reboot, full_notices, failing_notices, not_written;
void save_unreadable_notice(void) {  // (at the third, the disk comes back, or the player leaves for the title)
    if (++notices != 3) return;
    if (reboot) g_rt_unwind = 1;
    else broken = "";
}
void save_disk_full_notice(void) {
    if (++full_notices != 3) return;
    if (reboot) g_rt_unwind = 1;
    else broken = "";
}
void save_disk_failing_notice(void) {
    if (++failing_notices != 3) return;
    if (reboot) g_rt_unwind = 1;
    else broken = "";
}
void save_not_written_notice(void) { not_written++; }
bool fs_slot_readable(unsigned slot);
bool bench_drops_save(void) { return false; }
void ach_autosave_note_write(void) {}
void ach_game_wrote(const char *p) { (void)p; }
void actor_patch_save_read(void) {}
void ach_game_loaded(const char *p) { (void)p; }
void ach_set_active(const char *p) { (void)p; }
void map_stamps_save_written(const char *p) { (void)p; }
void map_stamps_save_read(const char *p, const uint8_t *d, uint64_t n, const char *f) { (void)p, (void)d, (void)n, (void)f; }
void photo_album_export(const char *p) { (void)p; }
bool test_warp_active(void) { return false; }
Service *service_new(const char *name, ServiceHandler h, void *state) {
    Service *s = calloc(1, sizeof *s);
    s->name = name, s->handler = h, s->state = state;
    return s;
}
void ipc_return_object(IpcResp *resp, Service *s) { resp->objects[resp->nobjects++] = s; }

static IpcResp resp;
static uint8_t in[32], data[3000];
static IpcBuf buf = {0, sizeof data};
static int seen;
static bool said(const char *what) {  // a new line of the log with these words (stderr is a file here)
    static char all[1 << 16];
    fflush(stderr);
    ssize_t n = (pread)(2, all, sizeof all - 1, seen);
    all[n > 0 ? n : 0] = 0;
    seen += n > 0 ? (int)n : 0;
    return strstr(all, what) != NULL;
}
// One request to a service with this call broken; its result
static uint32_t ask(Service *s, uint32_t cmd, const char *path, const char *call, int let) {
    notices = full_notices = failing_notices = not_written = 0;
    IpcReq req = {.cmd = cmd, .data = in, .nx = path != NULL, .na = 0, .nb = !path};
    if (path) req.x[0] = (IpcBuf){(uint64_t)(uintptr_t)path, 64};
    else buf.addr = (uint64_t)(uintptr_t)data, req.b[0] = buf, req.a[0] = buf, req.na = 1;
    said("");  // (what came before is not this request's)
    memset(&resp, 0, sizeof resp);
    broken = call, after = let;
    if (cmd == 99) file_close(s);
    else s->handler(s, &req, &resp);
    broken = "";
    return resp.result;
}
static Service *open_file(Service *fs, const char *path, uint32_t mode) {
    memcpy(in, &mode, 4);
    assert(!ask(fs, 8, path, "", 0) && resp.nobjects == 1);
    return resp.objects[0];
}
static void want(int64_t off, int64_t size) { memcpy(in + 8, &off, 8), memcpy(in + 16, &size, 8); }

// A save of 3000 'a' that the game opens to write 3000 'b' over it
static char over[1200], aside[1210];
static Service *open_over(Service *fs) {
    int fd = (open)(over, O_CREAT | O_TRUNC | O_WRONLY, 0640);
    memset(data, 'a', 3000);
    assert(fd >= 0 && (pwrite)(fd, data, 3000, 0) == 3000 && !(close)(fd));
    return open_file(fs, "/over.sav", 3);
}
static bool holds(char c) {
    uint8_t got[3001];
    int fd = (open)(over, O_RDONLY);
    ssize_t n = (pread)(fd, got, sizeof got, 0);
    (close)(fd);
    if (n != 3000) return false;
    while (n && got[n - 1] == c) n--;
    return !n;
}
static bool alone(void) { return access(aside, F_OK) != 0; }

int main(int argc, char **argv) {
    assert(argc == 2);
    g_save_dir = argv[1];
    HostFs root = {0};
    snprintf(root.root, sizeof root.root, "%s", argv[1]);
    Service *fs = service_new("IFileSystem", filesystem, &root), *f;
    char parent[1200], elsewhere_dir[1200], at[1200], fullp[1200], fullleftp[1200], wp[1200];
    snprintf(parent, sizeof parent, "%s", argv[1]);
    char *slash = strrchr(parent, '/');
    if (slash) *slash = 0;
    snprintf(elsewhere_dir, sizeof elsewhere_dir, "%s/elsewhere", parent);
    (mkdir)(elsewhere_dir, 0755);
    HostFs elsewhere_root = {0};
    snprintf(elsewhere_root.root, sizeof elsewhere_root.root, "%s", elsewhere_dir);
    Service *elsewhere = service_new("IFileSystem", filesystem, &elsewhere_root);
    snprintf(at, sizeof at, "%s/game_data.sav", argv[1]);
    snprintf(fullp, sizeof fullp, "%s/full", argv[1]);
    snprintf(fullleftp, sizeof fullleftp, "%s/full_left", argv[1]);
    snprintf(wp, sizeof wp, "%s/full_write.sav", argv[1]);
    const uint32_t bad = MAKE_RESULT(2, 4000);
    int64_t size = 2000;

    memcpy(in + 8, &size, 8);  // its resize waits for the disk to come back
    CHECK("create", !ask(fs, 0, "/game_data.sav", "ftruncate", 0) && said("resize") && !access(at, F_OK) &&
                    failing_notices == 3 && full_notices == 0);
    unlink(at);
    CHECK("create close", !ask(fs, 0, "/game_data.sav", "close", 0) && said("close") && !access(at, F_OK));
    f = open_file(fs, "/game_data.sav", 3);
    want(0, 3000);
    CHECK("read", !ask(f, 0, NULL, "pread", 0) && *(int64_t *)resp.data == 2000 && notices == 3 && said("read"));
    notices = 0;
    CHECK("read cut", !ask(f, 0, NULL, "cut", 0) && *(int64_t *)resp.data == 2000 && notices == 3 && said("read"));
    notices = 0, reboot = 1;
    CHECK("read left", !ask(f, 0, NULL, "pread", 0) && *(int64_t *)resp.data == 0 && notices == 3);
    notices = g_rt_unwind = reboot = 0;
    CHECK("read whole", !ask(f, 0, NULL, "", 0) && *(int64_t *)resp.data == 2000 && !said("read"));
    want(2000, 10);
    CHECK("read at the end", !ask(f, 0, NULL, "", 0) && *(int64_t *)resp.data == 0 && !said("read"));
    Service *other = (assert(!ask(fs, 0, "/option.sav", "", 0)), open_file(fs, "/option.sav", 1));
    want(0, 3000);
    CHECK("read of another", !ask(other, 0, NULL, "pread", 0) && *(int64_t *)resp.data == 0 && notices == 1 && said("read"));
    CHECK("size of another", !ask(other, 4, NULL, "fstat", 0) && *(int64_t *)resp.data == 0 && said("size"));
    CHECK("size", ask(f, 4, NULL, "fstat", 0) == bad && said("size"));
    CHECK("size good", !ask(f, 4, NULL, "", 0) && *(int64_t *)resp.data == 2000);
    ((HostFile *)f->state)->written = true;
    CHECK("flush", !ask(f, 2, NULL, "fsync", 0) && said("flush"));
    CHECK("close", !ask(f, 99, NULL, "close", 0) && said("close"));
    CHECK("type", ask(fs, 7, "/game_data.sav", "stat", 0) == FS_PATH_NOT_FOUND && said("look for"));
    CHECK("type of none", ask(fs, 7, "/none", "", 0) == FS_PATH_NOT_FOUND && !said("look for"));
    CHECK("mkdir", !ask(fs, 2, "/d", "mkdir", 0) && said("create folder") &&
                   failing_notices == 3 && full_notices == 0);
    assert(!ask(fs, 0, "/d/x", "", 0) && !ask(fs, 0, "/d/y", "", 0));
    CHECK("delete folder", !ask(fs, 4, "/d", "unlink", 0) && said("delete folder") &&
                           failing_notices == 3 && full_notices == 0);
    assert(!ask(fs, 2, "/d", "", 0) && !ask(fs, 0, "/d/x", "", 0) && !ask(fs, 0, "/d/y", "", 0));
    broken_errno = ENOSPC;
    CHECK("full waits", !ask(fs, 2, "/full", "mkdir", 0) && full_notices == 3 && failing_notices == 0 &&
                        !access(fullp, F_OK));
    broken_errno = EIO;
    assert(!ask(fs, 0, "/full_write.sav", "", 0));
    Service *fw = open_file(fs, "/full_write.sav", 3);
    for (int i = 0; i < 512; i++) data[i] = (uint8_t)(i ^ 0x5a);
    want(0, 512);
    broken_errno = ENOSPC;
    uint32_t wr = ask(fw, 1, NULL, "pwrite", 0);
    int waited = full_notices, failing = failing_notices;
    assert(!ask(fw, 99, NULL, "", 0));  // (it takes its place when closed)
    uint8_t got[512];
    int rfd = open(wp, O_RDONLY);
    bool same = rfd >= 0 && read(rfd, got, sizeof got) == (ssize_t)sizeof got && !memcmp(got, data, sizeof got);
    if (rfd >= 0) close(rfd);
    CHECK("full write waits", !wr && waited == 3 && failing == 0 && same);
    broken_errno = ENOSPC;
    CHECK("full elsewhere", ask(elsewhere, 2, "/x", "mkdir", 0) == bad && full_notices == 0 &&
                            failing_notices == 0 && !said("the save waits"));
    reboot = 1;
    CHECK("full left", ask(fs, 2, "/full_left", "mkdir", 0) == FS_TARGET_LOCKED && full_notices == 3 &&
                       failing_notices == 0 && not_written == 0 && access(fullleftp, F_OK) &&
                       !said("another program"));
    reboot = g_rt_unwind = 0;
    broken_errno = EIO;
    assert(!ask(fs, 0, "/failing_open.sav", "", 0));
    uint32_t mode = 3;
    memcpy(in, &mode, 4);
    CHECK("failing open", !ask(fs, 8, "/failing_open.sav", "open", 0) && resp.nobjects == 1 &&
                          failing_notices == 3 && full_notices == 0 && said("open to write"));
    mode = 1;
    memcpy(in, &mode, 4);
    broken_errno = EACCES;
    CHECK("denied read", ask(fs, 8, "/denied.sav", "open", 0) == bad && notices == 0 && full_notices == 0 &&
                         failing_notices == 0 && not_written == 0);
    CHECK("denied elsewhere", ask(elsewhere, 0, "/denied", "open", 0) == bad && notices == 0 &&
                              full_notices == 0 && failing_notices == 0 && not_written == 0);
    broken_errno = EACCES;
    CHECK("denied", ask(fs, 2, "/denied_dir", "mkdir", 0) == FS_TARGET_LOCKED && not_written == 1 &&
                    full_notices == 0 && failing_notices == 0 && !said("the save waits"));
    broken_errno = EIO;
    assert(!ask(fs, 0, "/denied_delete.sav", "", 0));
    broken_errno = EACCES;
    CHECK("denied delete", ask(fs, 1, "/denied_delete.sav", "unlink", 0) == FS_TARGET_LOCKED &&
                           not_written == 1 && full_notices == 0 && failing_notices == 0 &&
                           !said("the save waits"));
    mode = 3;
    memcpy(in, &mode, 4);
    broken_errno = EROFS;
    CHECK("denied open", ask(fs, 8, "/denied_open.sav", "open", 0) == FS_TARGET_LOCKED &&
                         not_written == 1 && notices == 0 && full_notices == 0 && failing_notices == 0 &&
                         !said("the save waits"));
    broken_errno = EIO;
    CHECK("empty folder", !ask(fs, 13, "/d", "unlink", 0) && said("empty folder"));
    CHECK("empty no folder", !ask(fs, 13, "/none", "", 0) && !said("empty folder"));
    CHECK("gone meanwhile", !ask(fs, 2, "/g", "", 0) && !ask(fs, 0, "/g/x", "", 0) && !ask(fs, 4, "/g", "gone", 0));
    assert(!ask(fs, 2, "/save_0", "", 0) && !ask(fs, 2, "/save_0/0", "", 0) && !ask(fs, 0, "/save_0/0/game_data.sav", "", 0));
    CHECK("slot", fs_slot_readable(0) && fs_slot_readable(1));  // (1: no save there)
    broken = "pread", after = 0;
    CHECK("slot unreadable", !fs_slot_readable(0));
    broken = "";
    CHECK("empty folder good", !ask(fs, 13, "/d", "", 0) && !ask(fs, 3, "/d", "", 0));
    char save0[1200];
    snprintf(save0, sizeof save0, "%s/save_0", argv[1]);
    assert(!chmod(save0, 0555));
    notices = full_notices = failing_notices = not_written = 0;
    said("");
    bool refused = fs_save_refused();
    assert(!chmod(save0, 0755));
    CHECK("save refused", refused && not_written == 1 && notices == 0 && full_notices == 0 &&
                          failing_notices == 0 && said("save_0 can't be written to: not saved"));
    notices = full_notices = failing_notices = not_written = 0;
    said("");
    bool allowed = fs_save_refused();
    CHECK("save allowed", !allowed && not_written == 0 && notices == 0 && full_notices == 0 &&
                          failing_notices == 0 && !said("not saved"));
    // A save written over an older one
    snprintf(over, sizeof over, "%s/over.sav", argv[1]);
    snprintf(aside, sizeof aside, "%s.new", over);
    broken_errno = EIO, reboot = g_rt_unwind = 0;
    f = open_over(fs);
    core_held = 0;
    memset(in, 0, 8);  // (to size 0)
    CHECK("over: resize keeps the old", !ask(f, 3, NULL, "", 0) && holds('a'));
    memset(data, 'b', 3000), want(0, 3000);
    CHECK("over: write keeps the old", !ask(f, 1, NULL, "", 0) && holds('a'));
    CHECK("over: read sees the new", (memset(data, 0, 3000), !ask(f, 0, NULL, "", 0)) && data[0] == 'b' && data[2999] == 'b');
    CHECK("over: closed is the new", !ask(f, 99, NULL, "", 0) && holds('b') && alone());
    CHECK("over: the core is given up", !core_held && !host_work);
    struct stat ms;
    (stat)(over, &ms);
    CHECK("over: same mode", (ms.st_mode & 0777) == 0640);
    // in pieces, the disk full at the second
    f = open_over(fs);
    memset(in, 0, 8), ask(f, 3, NULL, "", 0);
    memset(data, 'b', 3000), want(0, 1000);
    CHECK("over pieces: first", !ask(f, 1, NULL, "", 0));
    want(1000, 2000);
    broken_errno = ENOSPC;
    CHECK("over pieces: full waits", !ask(f, 1, NULL, "pwrite", 0) && full_notices == 3 && holds('a'));
    CHECK("over pieces: whole", !ask(f, 99, NULL, "", 0) && holds('b') && alone());
    // left for the title while it waits
    f = open_over(fs);
    memset(in, 0, 8), ask(f, 3, NULL, "", 0);
    memset(data, 'b', 3000), want(0, 1000);
    ask(f, 1, NULL, "", 0);
    want(1000, 2000);
    reboot = 1;
    CHECK("over left: refused", ask(f, 1, NULL, "pwrite", 0) != 0);
    reboot = g_rt_unwind = 0;
    CHECK("over left: the old stays", !ask(f, 99, NULL, "", 0) && holds('a') && alone());
    f = open_over(fs);
    memset(in, 0, 8), ask(f, 3, NULL, "", 0);
    memset(data, 'b', 3000), want(0, 3000);
    ask(f, 1, NULL, "", 0);
    broken_errno = EIO;
    CHECK("over flush fails: the old stays, said", !ask(f, 99, NULL, "fsync", 0) && holds('a') && alone() && not_written == 1);
    f = open_over(fs);
    memset(data, 'b', 3000), want(0, 3000);
    ask(f, 1, NULL, "", 0);
    broken_errno = ENOSPC, core_held = 0;
    CHECK("over replace: full waits", !ask(f, 99, NULL, "rename", 0) && full_notices == 3 && holds('b') && alone() && !core_held);
    // no resize
    f = open_over(fs);
    memset(data, 'b', 3000), want(0, 3000);
    CHECK("over no resize", !ask(f, 1, NULL, "", 0) && holds('a') && !ask(f, 99, NULL, "", 0) && holds('b') && alone());
    // a part: in place
    f = open_over(fs);
    memset(data, 'b', 3000), want(0, 10);
    CHECK("over part", !ask(f, 1, NULL, "", 0) && alone() && !ask(f, 99, NULL, "", 0) && !holds('a') && !holds('b'));
    // a longer <path>.new, left by a game that died
    f = open_over(fs);
    int left = (open)(aside, O_CREAT | O_WRONLY, 0600);
    assert(left >= 0 && (pwrite)(left, "z", 1, 5000) == 1 && !(close)(left));
    memset(data, 'b', 3000), want(0, 3000);
    ask(f, 1, NULL, "", 0);
    CHECK("over leftover", !ask(f, 99, NULL, "", 0) && holds('b') && alone());
    // left while <path>.new can't be made
    f = open_over(fs);
    memset(in, 0, 8);
    broken_errno = ENOSPC, reboot = 1;
    CHECK("over no .new, left: refused", ask(f, 3, NULL, "open", 0) != 0);
    reboot = g_rt_unwind = 0;
    CHECK("over no .new, left: the old stays", !ask(f, 99, NULL, "", 0) && holds('a') && alone());
    // an error that won't pass: said, not waited for
    f = open_over(fs);
    memset(in, 0, 8);
    broken_errno = EBUSY;
    CHECK("over other error: said", ask(f, 3, NULL, "open", 0) != 0 && not_written == 1 && !said("the save waits"));
    CHECK("over other error: the old stays", !ask(f, 99, NULL, "", 0) && holds('a') && alone());
    return bad_checks ? 1 : 0;
}
'''
CHECK = r'''
static int bad_checks;
#define CHECK(name, ok) do { if (!(ok)) bad_checks++, printf("FAIL %s: result %#x\n", name, resp.result); } while (0)
'''


def main():
    if os.name == 'nt':
        print('disk errors: skipped (the failing calls are POSIX ones)')
        return
    with tempfile.TemporaryDirectory() as tmp:
        code, exe, save = Path(tmp, 'test.c'), Path(tmp, 'test'), Path(tmp, 'save')
        save.mkdir()
        code.write_text(CODE.replace('static int seen;', CHECK + 'static int seen;'), encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-O1', '-w', '-g', '-D_FILE_OFFSET_BITS=64', '-D_GNU_SOURCE',
                        '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-I', str(ROOT / 'runtime'), str(code), '-o',
                        str(exe), '-lpthread'] + os.environ.get('TEST_FLAGS', '').split(), check=True)
        with open(Path(tmp, 'log'), 'w+', encoding='utf-8') as log:
            done = subprocess.run([str(exe), str(save)], stderr=log, timeout=20, check=False)
            if done.returncode:
                log.seek(0)
                raise SystemExit(log.read() + 'disk errors: failed')
    print('disk errors: ok')


if __name__ == '__main__':
    main()
