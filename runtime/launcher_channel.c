// SPDX-License-Identifier: MIT
// See launcher_channel.h. One thread owns the connection and does all the I/O, never blocking in it; callers only
// touch the queue. The platform part is the link_* and wake_* functions, the rest is common.
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "launcher_channel.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
// a lost connection must not raise SIGPIPE: a flag of send() on Linux, an option of the socket on macOS
#ifndef MSG_NOSIGNAL
#ifndef SO_NOSIGPIPE
#error "no way to send without SIGPIPE"
#endif
#define MSG_NOSIGNAL 0
#endif
#endif

#define RETRY_MS 2000
#define BUSY_MS 100      // a busy pipe gets a free instance soon: ask sooner, but only BUSY_TRIES times in a row
#define BUSY_TRIES 10
#define QUEUE_MAX 1024   // lines, the one being sent included
#define NAME_BYTES 128
#define REASON_BYTES 200
#define VERSION_BYTES 64
#define ESCAPED(n) ((n) * 6 + 1)
#define SESSION_CAP 256

typedef struct line {
    struct line *next;
    size_t len;
    char text[];
} line;

static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER; // start and stop, one at a time; held through the join
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;    // the state below, only ever for a moment
static line *head, *tail;
static int count;
static bool running, stopping, connected;
static uint64_t deadline;

static pthread_t thread; // these three are written before the thread starts and only read while it runs
static char session_name[SESSION_CAP];
static char hello[ESCAPED(VERSION_BYTES) + 96];

typedef enum { LINK_OPEN, LINK_ABSENT, LINK_BUSY } link_result;

#ifdef _WIN32

typedef struct {
    HANDLE pipe;
    OVERLAPPED rd, wr;
    bool reading, writing;
    char junk[4096];
} link_t;

static HANDLE wake_event;

static uint64_t now_ms(void) { return GetTickCount64(); }
static bool wake_open(void) { return (wake_event = CreateEventA(NULL, FALSE, FALSE, NULL)) != NULL; }
static void wake_close(void) { CloseHandle(wake_event); }
static void wake(void) { SetEvent(wake_event); }

// Only a pipe of this PC. Windows resolves ".." and turns "/" into "\" in \\.\ paths, so a name with separators could
// lead out of \pipe\; real pipe names have none.
static bool session_valid(const char *s) {
    static const char prefix[] = "\\\\.\\pipe\\";
    if (strncmp(s, prefix, sizeof prefix - 1)) return false;
    s += sizeof prefix - 1;
    return *s && !strpbrk(s, "\\/") && strcmp(s, ".") && strcmp(s, "..");
}

static void link_close(link_t *l) {
    DWORD n;
    // the kernel may still be using the buffers: wait for the cancelled operations to end
    CancelIoEx(l->pipe, NULL);
    if (l->reading) GetOverlappedResult(l->pipe, &l->rd, &n, TRUE);
    if (l->writing) GetOverlappedResult(l->pipe, &l->wr, &n, TRUE);
    CloseHandle(l->pipe);
    CloseHandle(l->rd.hEvent);
    CloseHandle(l->wr.hEvent);
}

static link_result link_open(link_t *l) {
    // identification only: whoever serves the pipe can't act as the player. No WaitNamedPipe, stop() can't cut it short
    HANDLE h = CreateFileA(session_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_PIPE_BUSY ? LINK_BUSY : LINK_ABSENT;
    memset(l, 0, sizeof *l);
    l->pipe = h;
    l->rd.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    l->wr.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (l->rd.hEvent && l->wr.hEvent) return LINK_OPEN;
    if (l->rd.hEvent) CloseHandle(l->rd.hEvent);
    if (l->wr.hEvent) CloseHandle(l->wr.hEvent);
    CloseHandle(h);
    return LINK_ABSENT;
}

// false: the connection is gone. *sent: the bytes that went out, 0 while the write is still pending; the caller then
// calls again with the same text.
static bool link_send(link_t *l, const char *p, size_t n, size_t *sent) {
    DWORD done = 0;
    if (!l->writing && !WriteFile(l->pipe, p, (DWORD)n, NULL, &l->wr) && GetLastError() != ERROR_IO_PENDING)
        return false;
    l->writing = true;
    if (!GetOverlappedResult(l->pipe, &l->wr, &done, FALSE)) {
        if (GetLastError() == ERROR_IO_INCOMPLETE) return true;
        l->writing = false;
        return false;
    }
    l->writing = false;
    *sent = done;
    return true;
}

// Always leaves one read under way: it empties the pipe, and its failure is how a closed pipe shows when we are idle.
static bool link_drain(link_t *l) {
    DWORD n;
    if (l->reading) {
        if (!GetOverlappedResult(l->pipe, &l->rd, &n, FALSE)) {
            if (GetLastError() == ERROR_IO_INCOMPLETE) return true;
            l->reading = false;
            return false;
        }
        l->reading = false;
    }
    if (!ReadFile(l->pipe, l->junk, sizeof l->junk, NULL, &l->rd) && GetLastError() != ERROR_IO_PENDING) return false;
    l->reading = true;
    return true;
}

// l: NULL when there is no connection. ms < 0: no limit.
static void link_wait(link_t *l, bool want_write, int64_t ms) {
    HANDLE h[3] = {wake_event};
    DWORD n = 1;
    (void)want_write;
    if (l && l->reading) h[n++] = l->rd.hEvent;
    if (l && l->writing) h[n++] = l->wr.hEvent;
    WaitForMultipleObjects(n, h, FALSE, ms < 0 ? INFINITE : (DWORD)ms);
}

#else

typedef struct {
    int fd;
} link_t;

static int wake_fd[2];

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static bool set_flags(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

static void wake_close(void) {
    close(wake_fd[0]);
    close(wake_fd[1]);
}

static bool wake_open(void) {
#ifdef __linux__
    return pipe2(wake_fd, O_CLOEXEC | O_NONBLOCK) == 0;
#else
    if (pipe(wake_fd)) return false;
    if (set_flags(wake_fd[0]) && set_flags(wake_fd[1])) return true;
    wake_close();
    return false;
#endif
}

static void wake(void) {
    // full means the thread has a wake-up waiting already
    ssize_t r = write(wake_fd[1], "", 1);
    (void)r;
}

// An absolute path, which also leaves out Android's tcp: form.
static bool session_valid(const char *s) {
    return *s == '/' && strlen(s) < sizeof ((struct sockaddr_un *)0)->sun_path;
}

static void link_close(link_t *l) { close(l->fd); }

static link_result link_open(link_t *l) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, session_name); // length checked in session_valid
#ifdef SOCK_CLOEXEC
    l->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    l->fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
    if (l->fd < 0) return LINK_ABSENT;
    bool ok = set_flags(l->fd);
#ifdef SO_NOSIGPIPE
    ok = ok && setsockopt(l->fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){1}, sizeof(int)) == 0;
#endif
    if (ok && connect(l->fd, (struct sockaddr *)&a, sizeof a) == 0) return LINK_OPEN;
    bool busy = ok && (errno == EAGAIN || errno == EINTR || errno == EINPROGRESS); // EAGAIN: Linux, full backlog
    close(l->fd);
    return busy ? LINK_BUSY : LINK_ABSENT;
}

static bool link_send(link_t *l, const char *p, size_t n, size_t *sent) {
    ssize_t r = send(l->fd, p, n, MSG_NOSIGNAL);
    if (r < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOBUFS;
    *sent = (size_t)r;
    return true;
}

static bool link_drain(link_t *l) {
    char junk[4096];
    ssize_t r = recv(l->fd, junk, sizeof junk, 0);
    return r > 0 || (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
}

static void link_wait(link_t *l, bool want_write, int64_t ms) {
    struct pollfd p[2] = {{.fd = wake_fd[0], .events = POLLIN},
                          {.fd = l ? l->fd : -1, .events = (short)(POLLIN | (want_write ? POLLOUT : 0))}};
    char junk[64];
    if (poll(p, l ? 2 : 1, (int)ms) > 0 && p[0].revents)
        while (read(wake_fd[0], junk, sizeof junk) == (ssize_t)sizeof junk) {}
}

#endif

static void set_connected(bool on) {
    pthread_mutex_lock(&lock);
    connected = on;
    pthread_mutex_unlock(&lock);
}

static void pop_head(void) {
    pthread_mutex_lock(&lock);
    line *l = head;
    head = l->next;
    if (!head) tail = NULL;
    count--;
    pthread_mutex_unlock(&lock);
    free(l);
}

static void *channel_thread(void *arg) {
    link_t l;
    bool open = false, greeted = false, busy = false, last_try = false, said_open = false, said_lost = false;
    int busy_tries = 0;
    size_t off = 0; // sent so far of the line under way
    uint64_t retry_at = 0;
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&lock);
        const line *first = head; // stays put without the lock: only this thread removes lines, and texts never change
        bool stop = stopping;
        uint64_t end = deadline;
        pthread_mutex_unlock(&lock);
        uint64_t t = now_ms();
        if (stop && (t >= end || (!first && (!open || greeted)))) break;

        if (!open) {
            // when stopping, one more try for what is queued, and more only if the launcher is there but busy
            if (stop && last_try && !busy) break;
            if (t >= retry_at || (stop && !last_try)) {
                link_result r = link_open(&l);
                last_try = stop;
                busy = r == LINK_BUSY;
                if (r == LINK_OPEN) {
                    open = true;
                    greeted = false;
                    off = 0;
                    busy_tries = 0;
                } else if (busy && (stop || busy_tries < BUSY_TRIES)) {
                    busy_tries++;
                    retry_at = t + BUSY_MS;
                } else {
                    busy_tries = 0;
                    retry_at = t + RETRY_MS;
                }
                continue;
            }
            link_wait(NULL, false, (int64_t)((stop && end < retry_at ? end : retry_at) - t));
            continue;
        }

        const char *text = !greeted ? hello : first ? first->text : NULL;
        size_t len = !greeted ? strlen(hello) : first ? first->len : 0, sent = 0;
        bool alive = !text || link_send(&l, text + off, len - off, &sent);
        off += sent;
        if (text && off == len) {
            off = 0;
            if (greeted) pop_head();
            else {
                greeted = true;
                set_connected(true);
                if (!said_open) fputs("[launcher] connected\n", stderr);
                said_open = true;
            }
        }
        // after the send, so that a line that did go out before the loss isn't sent twice
        if (!alive || !link_drain(&l)) {
            link_close(&l);
            open = false;
            set_connected(false);
            retry_at = t + RETRY_MS;
            if (said_open && !said_lost) {
                fputs("[launcher] connection lost, trying again every 2 seconds\n", stderr);
                said_lost = true;
            }
        } else if (!sent) {
            link_wait(&l, text != NULL, stop ? (int64_t)(end - t) : -1);
        }
    }
    if (open) link_close(&l);
    return NULL;
}

// The length of the UTF-8 character at p, 0 if it isn't one (overlong forms and surrogates included).
static size_t utf8_len(const unsigned char *p) {
    if (p[0] < 0x80) return 1;
    size_t n = p[0] >= 0xC2 && p[0] <= 0xDF ? 2 : (p[0] & 0xF0) == 0xE0 ? 3 : p[0] >= 0xF0 && p[0] <= 0xF4 ? 4 : 0;
    for (size_t i = 1; i < n; i++)
        if ((p[i] & 0xC0) != 0x80) return 0;
    if ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] > 0x9F)) return 0;
    if ((p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] > 0x8F)) return 0;
    return n;
}

// Writes s as the inside of a JSON string, at most max bytes of it; out holds ESCAPED(max). false: the result is not
// all of s as it was (cut, or bytes that aren't UTF-8 replaced).
static bool json_escape(char *out, const char *s, size_t max) {
    const unsigned char *p = (const unsigned char *)s;
    bool exact = true;
    while (*p) {
        size_t n = utf8_len(p), step = n ? n : 1;
        if (step > max) {
            exact = false;
            break;
        }
        if (!n) {
            out += sprintf(out, "\\ufffd");
            exact = false;
        } else if (*p < 0x20 || *p == 0x7F) {
            out += sprintf(out, "\\u%04x", *p);
        } else {
            if (*p == '"' || *p == '\\') *out++ = '\\';
            memcpy(out, p, n);
            out += n;
        }
        p += step;
        max -= step;
    }
    *out = 0;
    return exact;
}

static bool push(const char *text) {
    size_t len = strlen(text);
    line *l = malloc(sizeof *l + len + 1);
    if (!l) return false;
    l->next = NULL;
    l->len = len;
    memcpy(l->text, text, len + 1);
    pthread_mutex_lock(&lock);
    bool ok = running && !stopping && count < QUEUE_MAX;
    if (ok) {
        if (tail) tail->next = l;
        else head = l;
        tail = l;
        count++;
        wake();
    }
    pthread_mutex_unlock(&lock);
    if (!ok) free(l);
    return ok;
}

bool launcher_channel_event(const char *name, uint64_t frame, bool earlier) {
    char esc[ESCAPED(NAME_BYTES)], text[sizeof esc + 96];
    // a cut or changed name would be another event
    if (!name || !*name || !json_escape(esc, name, NAME_BYTES)) return false;
    snprintf(text, sizeof text, "{\"t\":\"event\",\"name\":\"%s\",\"frame\":%" PRIu64 "%s}\n", esc, frame,
             earlier ? ",\"earlier\":true" : "");
    return push(text);
}

bool launcher_channel_save_loaded(uint64_t frame) {
    char text[96];
    snprintf(text, sizeof text, "{\"t\":\"save_loaded\",\"frame\":%" PRIu64 "}\n", frame);
    return push(text);
}

bool launcher_channel_casual(const char *reason) {
    char esc[ESCAPED(REASON_BYTES)], text[sizeof esc + 64];
    json_escape(esc, reason ? reason : "", REASON_BYTES); // the message matters more than the whole reason
    snprintf(text, sizeof text, "{\"t\":\"casual\",\"reason\":\"%s\"}\n", esc);
    return push(text);
}

bool launcher_channel_connected(void) {
    pthread_mutex_lock(&lock);
    bool on = connected;
    pthread_mutex_unlock(&lock);
    return on;
}

// Back to the state before start. The wake-up closes under the lock because push() uses it there.
static void reset(void) {
    pthread_mutex_lock(&lock);
    line *l = head;
    head = tail = NULL;
    count = 0;
    running = stopping = connected = false;
    wake_close();
    pthread_mutex_unlock(&lock);
    while (l) {
        line *next = l->next;
        free(l);
        l = next;
    }
}

static bool begin(const char *session, const char *version) {
    char esc[ESCAPED(VERSION_BYTES)];
    if (!session || strlen(session) >= SESSION_CAP || !session_valid(session)) return false;
    strcpy(session_name, session);
    json_escape(esc, version ? version : "", VERSION_BYTES);
    // sdk: the version of the channel we speak. No console of the list is ours, and there is no memory to peek at
    snprintf(hello, sizeof hello, "{\"t\":\"hello\",\"sdk\":1,\"console\":\"\",\"memory\":false%s%s%s}\n",
             *esc ? ",\"version\":\"" : "", esc, *esc ? "\"" : "");
    if (!wake_open()) return false;
    pthread_mutex_lock(&lock);
    running = true;
    pthread_mutex_unlock(&lock);
    if (pthread_create(&thread, NULL, channel_thread, NULL) == 0) return true;
    reset();
    return false;
}

bool launcher_channel_start(const char *session, const char *version) {
    pthread_mutex_lock(&control);
    bool ok = running || begin(session, version);
    pthread_mutex_unlock(&control);
    return ok;
}

void launcher_channel_stop(int ms) {
    pthread_mutex_lock(&control);
    if (running) {
        pthread_mutex_lock(&lock);
        stopping = true;
        deadline = now_ms() + (uint64_t)(ms > 0 ? ms : 0);
        wake();
        pthread_mutex_unlock(&lock);
        pthread_join(thread, NULL);
        reset();
    }
    pthread_mutex_unlock(&control);
}
