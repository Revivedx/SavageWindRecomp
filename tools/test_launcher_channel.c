// SPDX-License-Identifier: MIT
// Tests for launcher_channel.c against a fake launcher in this process. One line per check, non-zero exit on failure.
// tools/test_achievements.sh builds and runs it.
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "launcher_channel.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <dirent.h>
#endif
#endif

static int failures;
static char session[200];

static bool check(bool ok, const char *what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);
    failures += !ok;
    return ok;
}

// ---- the fake launcher: one connection at a time, every operation with a time limit

#ifdef _WIN32

typedef HANDLE conn;
#define NO_CONN INVALID_HANDLE_VALUE
static HANDLE spare = INVALID_HANDLE_VALUE;

static double now(void) {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
static void nap(int ms) { Sleep((DWORD)ms); }

static bool finish(HANDLE h, OVERLAPPED *o, BOOL started, DWORD *n, int ms) {
    bool ok = false;
    if (started || GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(o->hEvent, (DWORD)ms) != WAIT_OBJECT_0) CancelIoEx(h, o);
        ok = GetOverlappedResult(h, o, n, TRUE);
    }
    CloseHandle(o->hEvent);
    return ok;
}

// buffer: how much the pipe holds; 0 makes each of the client's writes last until it has been read
static bool srv_listen(int buffer) {
    spare = CreateNamedPipeA(session, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE,
                             4, (DWORD)buffer, (DWORD)buffer, 0, NULL);
    return spare != INVALID_HANDLE_VALUE;
}
static void srv_unlisten(void) {
    if (spare != INVALID_HANDLE_VALUE) CloseHandle(spare);
    spare = INVALID_HANDLE_VALUE;
}
static conn srv_accept(int ms) {
    OVERLAPPED o = {.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL)};
    DWORD n;
    BOOL r = ConnectNamedPipe(spare, &o);
    if (!r && GetLastError() == ERROR_PIPE_CONNECTED) CloseHandle(o.hEvent);
    else if (!finish(spare, &o, r, &n, ms)) return NO_CONN;
    conn c = spare;
    spare = INVALID_HANDLE_VALUE;
    return c;
}
static int srv_read(conn c, char *p, int n, int ms) {
    OVERLAPPED o = {.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL)};
    DWORD done = 0;
    return finish(c, &o, ReadFile(c, p, (DWORD)n, NULL, &o), &done, ms) ? (int)done : -1;
}
static bool srv_write(conn c, const char *p, int n, int ms) {
    OVERLAPPED o = {.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL)};
    DWORD done = 0;
    return finish(c, &o, WriteFile(c, p, (DWORD)n, NULL, &o), &done, ms) && (int)done == n;
}
static void srv_close(conn c) { CloseHandle(c); }

static double cpu_ms(void) {
    FILETIME a, b, k, u;
    GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
    return (double)(((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) +
                    ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 10000.0;
}
static int handles(void) {
    DWORD n = 0;
    GetProcessHandleCount(GetCurrentProcess(), &n);
    return (int)n;
}
static int threads(void) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 e = {.dwSize = sizeof e};
    int n = 0;
    for (BOOL r = Thread32First(s, &e); r; r = Thread32Next(s, &e)) n += e.th32OwnerProcessID == GetCurrentProcessId();
    CloseHandle(s);
    return n;
}
static int inheritable(void) {
    int n = 0;
    for (uintptr_t h = 4; h < 0x4000; h += 4) {
        DWORD f;
        n += GetHandleInformation((HANDLE)h, &f) && (f & HANDLE_FLAG_INHERIT);
    }
    return n;
}

#else

typedef int conn;
#define NO_CONN (-1)
static int listener = -1;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}
static void nap(int ms) { poll(NULL, 0, ms); }

static bool srv_listen(int buffer) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (listener >= 0) return true;
    strcpy(a.sun_path, session);
    unlink(session);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    (void)buffer;
    return bind(listener, (struct sockaddr *)&a, sizeof a) == 0 && listen(listener, 1) == 0;
}
static void srv_unlisten(void) {
    if (listener >= 0) close(listener);
    listener = -1;
    unlink(session);
}
static bool ready(int fd, short ev, int ms) {
    struct pollfd p = {.fd = fd, .events = ev};
    return poll(&p, 1, ms) > 0;
}
static conn srv_accept(int ms) {
    if (!ready(listener, POLLIN, ms)) return NO_CONN;
    int c = accept(listener, NULL, NULL);
    if (c >= 0) fcntl(c, F_SETFD, FD_CLOEXEC);
    return c;
}
static int srv_read(conn c, char *p, int n, int ms) {
    if (!ready(c, POLLIN, ms)) return -1;
    int r = (int)recv(c, p, (size_t)n, 0);
    return r > 0 ? r : -1;
}
static bool srv_write(conn c, const char *p, int n, int ms) {
    double end = now() + ms;
    while (n > 0 && now() < end) {
        if (!ready(c, POLLOUT, ms)) return false;
        // sendto, because send() below is the client's
        ssize_t r = sendto(c, p, (size_t)n, MSG_DONTWAIT, NULL, 0);
        if (r < 0 && errno != EAGAIN) return false;
        if (r > 0) p += r, n -= (int)r;
    }
    return n == 0;
}
static void srv_close(conn c) { close(c); }

// Stands in for the C library's send() in launcher_channel.c. Linux takes short lines whole or not at all, so a line
// cut half way, and a peer that goes right before a send, have to be made here.
static pthread_mutex_t send_lock = PTHREAD_MUTEX_INITIALIZER;
static int cut_left = -1, close_first = -1;
ssize_t send(int fd, const void *p, size_t n, int flags) {
    pthread_mutex_lock(&send_lock);
    int left = cut_left, victim = close_first;
    close_first = -1;
    if (left >= 0 && n > (size_t)left) n = (size_t)left;
    if (left >= 0) cut_left = left - (int)n;
    pthread_mutex_unlock(&send_lock);
    if (victim >= 0) close(victim);
    if (left == 0) {
        nap(1); // the socket would still poll as writable
        errno = EAGAIN;
        return -1;
    }
    return sendto(fd, p, n, flags, NULL, 0);
}
static void set_hook(int *which, int value) {
    pthread_mutex_lock(&send_lock);
    *which = value;
    pthread_mutex_unlock(&send_lock);
}

static double cpu_ms(void) {
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000.0 +
           (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1000.0;
}
static int handles(void) {
    int n = 0;
    for (int i = 0; i < 1024; i++) n += fcntl(i, F_GETFD) >= 0;
    return n;
}
static int threads(void) {
    int n = 0;
#ifdef __linux__
    DIR *d = opendir("/proc/self/task");
    for (struct dirent *e; d && (e = readdir(d));) n += e->d_name[0] != '.';
    if (d) closedir(d);
#endif
    return n;
}
static int inheritable(void) {
    int n = 0;
    for (int i = 0; i < 1024; i++) {
        int f = fcntl(i, F_GETFD);
        n += f >= 0 && !(f & FD_CLOEXEC);
    }
    return n;
}

#endif

// ---- reading lines, and a strict JSON checker for them

typedef struct {
    conn c;
    int n;
    char buf[8192];
} reader;

static bool read_line(reader *r, char *out, int ms) {
    double end = now() + ms;
    for (;;) {
        char *nl = memchr(r->buf, '\n', (size_t)r->n);
        if (nl) {
            int len = (int)(nl - r->buf);
            memcpy(out, r->buf, (size_t)len);
            out[len] = 0;
            r->n -= len + 1;
            memmove(r->buf, nl + 1, (size_t)r->n);
            return true;
        }
        int left = (int)(end - now()), got;
        if (left <= 0 || (got = srv_read(r->c, r->buf + r->n, (int)sizeof r->buf - r->n, left)) < 0) return false;
        r->n += got;
    }
}

static bool js_string(const char **p) {
    if (*(*p)++ != '"') return false;
    for (; **p != '"'; (*p)++) {
        if ((unsigned char)**p < 0x20) return false;
        if (**p != '\\') continue;
        (*p)++;
        if (**p == 'u') {
            for (int i = 0; i < 4; i++)
                if (!isxdigit((unsigned char)*++*p)) return false;
        } else if (!**p || !strchr("\"\\/bfnrt", **p)) return false;
    }
    (*p)++;
    return true;
}
// one flat object with strings, integers and booleans is all we ever send
static bool js_object(const char *p) {
    if (*p++ != '{') return false;
    for (;;) {
        if (!js_string(&p) || *p++ != ':') return false;
        if (*p == '"') {
            if (!js_string(&p)) return false;
        } else if (!strncmp(p, "true", 4)) p += 4;
        else if (!strncmp(p, "false", 5)) p += 5;
        else if (isdigit((unsigned char)*p) && !(*p == '0' && isdigit((unsigned char)p[1])))
            while (isdigit((unsigned char)*p)) p++;
        else return false;
        if (*p == '}') return !p[1];
        if (*p++ != ',') return false;
    }
}

static bool is_hello(const char *s) { return js_object(s) && !strncmp(s, "{\"t\":\"hello\",", 13); }

static bool greet(reader *r, int ms) {
    char s[8192];
    memset(r, 0, sizeof *r);
    r->c = srv_accept(ms);
    return r->c != NO_CONN && read_line(r, s, 2000) && is_hello(s);
}
static bool expect(reader *r, const char *want) {
    char s[8192] = "";
    bool ok = read_line(r, s, 3000) && !strcmp(s, want) && js_object(s);
    if (!ok) printf("      got  %.300s\n      want %.300s\n", s, want);
    return ok;
}
static bool expect_event(reader *r, int i) {
    char want[100];
    snprintf(want, sizeof want, "{\"t\":\"event\",\"name\":\"e%d\",\"frame\":%d}", i, i);
    return expect(r, want);
}
static bool send_event(int i) {
    char name[16];
    snprintf(name, sizeof name, "e%d", i);
    return launcher_channel_event(name, (uint64_t)i, false);
}
static double timed_stop(int ms) {
    double t = now();
    launcher_channel_stop(ms);
    return now() - t;
}
static bool wait_connected(bool want, int ms) {
    for (double end = now() + ms; now() < end; nap(5))
        if (launcher_channel_connected() == want) return true;
    return false;
}

// ---- the tests

static void test_basics(void) {
    reader r;
    char s[8192] = "", big[2000];
    check(!launcher_channel_event("x", 1, false) && !launcher_channel_connected(), "not started: event refused");
    launcher_channel_stop(10);
    int inherit = inheritable();
    srv_listen(4096);
    check(launcher_channel_start(session, "0.7.3-\"beta\".1"), "start");
    check(launcher_channel_start("nonsense", NULL), "start again while running: true");
    memset(&r, 0, sizeof r);
    r.c = srv_accept(3000);
    check(r.c != NO_CONN && read_line(&r, s, 2000) && is_hello(s), "hello comes first and is valid JSON");
    printf("      %s\n", s);
    check(!!strstr(s, "\"version\":\"0.7.3-\\\"beta\\\".1\""), "hello carries the version, escaped");
    check(wait_connected(true, 1000), "connected() is true");
    check(inheritable() == inherit, "nothing a child process would inherit");
#ifdef _WIN32
    HANDLE tok = NULL;
    SECURITY_IMPERSONATION_LEVEL lv = SecurityAnonymous;
    DWORD n;
    bool ok = ImpersonateNamedPipeClient(r.c) && OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tok) &&
              GetTokenInformation(tok, TokenImpersonationLevel, &lv, sizeof lv, &n);
    RevertToSelf();
    if (tok) CloseHandle(tok);
    check(ok && lv == SecurityIdentification, "the server only gets identification level");
#endif
    launcher_channel_event("first", 0, false);
    launcher_channel_event("second", UINT64_MAX, true);
    launcher_channel_save_loaded(77);
    launcher_channel_casual("cheats");
    bool all = expect(&r, "{\"t\":\"event\",\"name\":\"first\",\"frame\":0}");
    all &= expect(&r, "{\"t\":\"event\",\"name\":\"second\",\"frame\":18446744073709551615,\"earlier\":true}");
    all &= expect(&r, "{\"t\":\"save_loaded\",\"frame\":77}");
    all &= expect(&r, "{\"t\":\"casual\",\"reason\":\"cheats\"}");
    check(all, "event, save_loaded and casual in order, with frame and earlier");

    launcher_channel_casual("a\"b\\c\n\t\x01\x7f\xc3\xb1\xff\xed\xa0\x80\xf0\x9f\x98\x80");
    check(expect(&r, "{\"t\":\"casual\",\"reason\":\"a\\\"b\\\\c\\u000a\\u0009\\u0001\\u007f\xc3\xb1\\ufffd\\ufffd\\ufffd"
                     "\\ufffd\xf0\x9f\x98\x80\"}"), "quotes, control characters and bad UTF-8 escaped");
    memset(big, 1, sizeof big - 1);
    big[sizeof big - 1] = 0;
    check(!launcher_channel_event(big, 1, false) && !launcher_channel_event("", 1, false) &&
          !launcher_channel_event(NULL, 1, false) && !launcher_channel_event("\xff", 1, false),
          "event names too long, empty or not UTF-8 refused");
    check(launcher_channel_casual(big) && read_line(&r, s, 2000) && js_object(s) && strlen(s) == 200 * 6 + 26,
          "a long reason is cut");
    big[128] = 0;
    check(launcher_channel_event(big, UINT64_MAX, true) && read_line(&r, s, 2000) && js_object(s),
          "the longest event fits whole");
    launcher_channel_casual(NULL);
    check(expect(&r, "{\"t\":\"casual\",\"reason\":\"\"}"), "no reason: an empty one");

    for (int i = 0; i < 20; i++) send_event(i);
    double t = timed_stop(1000);
    all = true;
    for (int i = 0; i < 20; i++) all &= expect_event(&r, i);
    check(all && t < 500, "stop sends what is queued and doesn't use up its time");
    check(!read_line(&r, s, 500) && !launcher_channel_connected() && !send_event(1), "after stop: closed and refused");
    srv_close(r.c);
    srv_unlisten();
}

static void test_queued_before(void) {
    reader r;
    launcher_channel_start(session, "v");
    bool all = true;
    for (int i = 0; i < 50; i++) all &= send_event(i);
    nap(300);
    srv_listen(4096);
    all &= greet(&r, 4000);
    for (int i = 0; i < 50; i++) all &= expect_event(&r, i);
    check(all, "events queued before the server exists arrive after hello, in order");
    launcher_channel_stop(200);
    srv_close(r.c);
    srv_unlisten();
}

static void test_reconnect(void) {
    reader r;
    char part[11] = "";
    srv_listen(0);
    launcher_channel_start(session, "v");
    bool ok = greet(&r, 3000);
#ifndef _WIN32
    int one = (int)strlen("{\"t\":\"event\",\"name\":\"e0\",\"frame\":0}\n");
    set_hook(&cut_left, 3 * one + 10);
#endif
    for (int i = 0; i < 10; i++) send_event(i);
    for (int i = 0; i < 3; i++) ok &= expect_event(&r, i);
    for (int got = r.n; got < 10 && ok; got++) ok = srv_read(r.c, part + got, 1, 2000) == 1;
    ok &= r.n == 0 ? !strcmp(part, "{\"t\":\"even") : r.n == 10;
    check(ok, "three lines and part of the fourth read, then the server closes");
    srv_close(r.c);
    check(wait_connected(false, 1000), "connected() is false after the loss");
#ifndef _WIN32
    set_hook(&cut_left, -1);
#endif
    for (int i = 10; i < 15; i++) send_event(i);
    double t = now();
    srv_listen(0);
    ok = greet(&r, 5000);
    t = now() - t;
    check(ok && t > 1000 && t < 3000, "hello again on the new connection, about 2 seconds later");
    for (int i = 3; i < 15; i++) ok &= expect_event(&r, i);
    check(ok, "the cut line goes again whole, then the rest: nothing lost, nothing twice");
    launcher_channel_stop(200);
    srv_close(r.c);
    srv_unlisten();
}

// What stop has to survive: a launcher that accepts and never reads.
static void test_never_reads(void) {
    reader r;
    char name[129];
    memset(name, 'n', 128);
    name[128] = 0;
    srv_listen(4096);
    launcher_channel_start(session, "v");
    bool ok = greet(&r, 3000);
    double worst = 0, bytes = 0;
    int taken = 0, refused = 0;
    for (int i = 0; i < 200000 && refused < 100; i++) {
        double t = now();
        bool in = launcher_channel_event(name, (uint64_t)i, false);
        t = now() - t;
        if (t > worst) worst = t;
        if (in) taken++, bytes += 160;
        else {
            refused++;
            nap(1);
        }
    }
    printf("      %d lines taken (about %.0f KB), %d refused, slowest call %.2f ms\n", taken, bytes / 1024, refused, worst);
    check(ok && taken >= 1024 && refused == 100, "a server that never reads: the queue fills up, then refuses");
    check(worst < 100, "each call returned quickly");
    nap(100);
    double cpu = cpu_ms();
    nap(1000);
    cpu = cpu_ms() - cpu;
    printf("      %.1f ms of CPU in 1 s\n", cpu);
    check(cpu < 100, "no spinning while the pipe is full");
    double t = timed_stop(200);
    printf("      stop(200) took %.0f ms\n", t);
    check(t >= 150 && t < 1000, "stop(200) returns in time");
    srv_close(r.c);
    srv_unlisten();
}

static void test_no_server(void) {
    launcher_channel_start(session, "v");
    int taken = 0;
    while (taken < 5000 && send_event(taken)) taken++;
    check(taken == 1024, "no server: the queue takes 1024 lines, then refuses the newest");
    double cpu = cpu_ms();
    nap(1000);
    cpu = cpu_ms() - cpu;
    check(cpu < 100, "no spinning while there is no server");
    double t = timed_stop(1000);
    printf("      stop(1000) took %.0f ms\n", t);
    check(t < 500, "stop doesn't wait for a server that isn't there");

    reader r;
    launcher_channel_start(session, "v");
    nap(100);
    srv_listen(4096);
    send_event(0);
    bool ok = greet(&r, 4000) && expect_event(&r, 0);
    check(ok, "after stop and start: nothing left over from before");
    launcher_channel_stop(100);
    srv_close(r.c);
    srv_unlisten();
}

static void test_busy(void) {
    // take the only place first
    srv_listen(4096);
#ifdef _WIN32
    HANDLE other = CreateFileA(session, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    conn held = srv_accept(1000);
#else
    int other[8], n = 0;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, session);
    for (; n < 8; n++) {
        other[n] = socket(AF_UNIX, SOCK_STREAM, 0);
        fcntl(other[n], F_SETFL, O_NONBLOCK);
        if (connect(other[n], (struct sockaddr *)&a, sizeof a)) break;
    }
    if (n < 8) close(other[n]);
#endif
    launcher_channel_start(session, "v");
    send_event(0);
    nap(300);
    check(!launcher_channel_connected(), "busy: not connected");
    double t = timed_stop(300);
    printf("      stop(300) took %.0f ms\n", t);
    check(t < 1000, "busy: stop returns in time");
    launcher_channel_start(session, "v");
    send_event(1);
    nap(200);
#ifdef _WIN32
    srv_listen(4096);
#else
    for (int i = 0; i < n; i++) {
        close(srv_accept(100));
        close(other[i]);
    }
#endif
    reader r;
    t = now();
    bool ok = greet(&r, 4000) && expect_event(&r, 1);
    t = now() - t;
    check(ok && t < 1000, "busy: gets in soon once there is a place");
    launcher_channel_stop(100);
#ifdef _WIN32
    CloseHandle(other);
    srv_close(held);
#endif
    srv_close(r.c);
    srv_unlisten();
}

static void test_names(void) {
    char longname[400];
    memset(longname, 'a', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    bool any = launcher_channel_start(NULL, "v");
#ifdef _WIN32
    memcpy(longname, "\\\\.\\pipe\\", 9);
    const char *bad[] = {"", "tcp:1234:key", "name", "\\\\server\\pipe\\x", "\\\\.\\pipe\\", "\\\\.\\pipe\\..\\C:\\x", "\\\\.\\pipe\\../C:/x",
                         "C:\\x",
                         "\\\\.\\pipe\\..", "\\\\?\\pipe\\x", "//./pipe/x", "\\\\.\\C:\\x", longname};
#else
    longname[0] = '/';
    const char *bad[] = {"", "tcp:1234:key", "relative/path", longname};
#endif
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) any |= launcher_channel_start(bad[i], "v");
    check(!any && !send_event(1), "unusable session names refused");
}

typedef struct {
    conn c;
    bool ok;
} flood_arg;
static void *flood(void *p) {
    flood_arg *a = p;
    static char block[65536];
    a->ok = true;
    for (int i = 0; i < 160 && a->ok; i++) { // 5 MB without a line end, then 5 MB of anything
        for (size_t k = 0; k < sizeof block; k++) block[k] = i < 80 ? 'x' : (char)(rand() & 255);
        a->ok = srv_write(a->c, block, sizeof block, 5000);
    }
    static const char lines[] = "\n{\"t\":\"quiet\"}\n{\"t\":\"peek\",\"address\":0,\"size\":256,\"seq\":1}\n{\"t\":\"list\"";
    a->ok = a->ok && srv_write(a->c, lines, sizeof lines - 1, 5000);
    return NULL;
}

static void test_garbage(void) {
    reader r;
    pthread_t th;
    char s[8192];
    srv_listen(4096);
    launcher_channel_start(session, "v");
    bool ok = greet(&r, 3000);
    flood_arg a = {.c = r.c};
    pthread_create(&th, NULL, flood, &a);
    for (int i = 0; i < 100; i++) {
        ok &= send_event(i);
        nap(1);
    }
    for (int i = 0; i < 100; i++) ok &= expect_event(&r, i);
    pthread_join(th, NULL);
    check(a.ok, "10 MB of long lines and garbage all read by the client");
    check(ok, "its own events still go out meanwhile");
    check(!read_line(&r, s, 300) && launcher_channel_connected(), "peek is not answered and the connection stays");
    double cpu = cpu_ms();
    nap(1000);
    cpu = cpu_ms() - cpu;
    check(cpu < 100, "no spinning while connected and idle");
    launcher_channel_stop(100);
    srv_close(r.c);
    srv_unlisten();
}

static void *hammer(void *p) {
    int *taken = p;
    for (int i = 0; i < 2000; i++) {
        *taken += launcher_channel_event("t", (uint64_t)i, false);
        launcher_channel_connected();
        if (i % 8 == 0) nap(1);
    }
    return NULL;
}

static void test_threads(void) {
    reader r;
    pthread_t th[4];
    int taken[4] = {0}, total = 0, got = 0;
    char s[8192];
    srv_listen(4096);
    launcher_channel_start(session, "v");
    bool ok = greet(&r, 3000);
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, hammer, &taken[i]);
    while (got < 8000 && read_line(&r, s, 1500)) got += js_object(s);
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        total += taken[i];
    }
    printf("      %d taken, %d arrived\n", total, got);
    check(ok && total == got && got > 1024, "four threads at once: every line taken arrives whole");
    launcher_channel_stop(100);
    srv_close(r.c);
    srv_unlisten();

    // stop while others still send
    launcher_channel_start(session, "v");
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, hammer, &taken[i]);
    for (int i = 0; i < 20; i++) {
        launcher_channel_stop(0);
        launcher_channel_start(session, "v");
    }
    launcher_channel_stop(0);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    check(true, "start and stop while other threads send");
}

static void test_lost_peer(void) {
#ifndef _WIN32
    reader r;
    struct sigaction sa;
    srv_listen(0);
    launcher_channel_start(session, "v");
    bool ok = greet(&r, 3000) && wait_connected(true, 1000);
    set_hook(&close_first, r.c); // closed between our poll and our send: the case that raises SIGPIPE
    send_event(0);
    ok &= wait_connected(false, 1000) && greet(&r, 4000) && expect_event(&r, 0);
    sigaction(SIGPIPE, NULL, &sa);
    check(ok && sa.sa_handler == SIG_DFL, "sending to a closed socket: no SIGPIPE, handler untouched, event kept");
    launcher_channel_stop(100);
    srv_close(r.c);
    srv_unlisten();
#endif
}

static void test_repeat(void) {
    reader r;
    int h = 0, th = 0;
    bool ok = true;
    for (int i = 0; i < 53; i++) {
        if (i == 3) h = handles(), th = threads(); // the first rounds may load things once
        bool server = i % 2;
        if (server) srv_listen(4096);
        ok &= launcher_channel_start(session, "v") && send_event(i);
        if (server) ok &= greet(&r, 3000) && expect_event(&r, i);
        launcher_channel_stop(100);
        if (server) srv_close(r.c);
        srv_unlisten();
    }
    printf("      handles %d -> %d, threads %d -> %d\n", h, handles(), th, threads());
    check(ok && handles() <= h && threads() <= th, "50 times start and stop, no handles or threads left");
}

int main(void) {
#ifdef _WIN32
    snprintf(session, sizeof session, "\\\\.\\pipe\\RecompLauncher-test-%lu", GetCurrentProcessId());
#else
    snprintf(session, sizeof session, "/tmp/rl-test-%d.sock", (int)getpid());
#endif
    test_basics();
    test_queued_before();
    test_reconnect();
    test_never_reads();
    test_no_server();
    test_busy();
    test_names();
    test_garbage();
    test_threads();
    test_lost_peer();
    test_repeat();
    printf("%s, %d failed\n", failures ? "FAILED" : "passed", failures);
    return failures != 0;
}
