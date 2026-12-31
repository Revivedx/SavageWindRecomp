// Discord Rich Presence (discord_rpc.h). The pipe (a Unix socket outside Windows) speaks frames: op and length (little endian u32 each), then JSON.
// op 0 is the handshake, op 1 a command, op 2 Discord closing the connection.
#include "discord_rpc.h"

#include <stdio.h>
#include <string.h>

bool discord_app_id_valid(const char *id) {
    if (!*id) return false;
    for (; *id; id++)
        if (*id < '0' || *id > '9') return false;
    return true;
}

// s as the inside of a JSON string; the next free byte of out, NULL when it doesn't fit
static char *json_text(char *out, const char *end, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (end - out < 3) return NULL;
        if (c == '"' || c == '\\') *out++ = '\\';
        if (c >= 0x20) *out++ = (char)c;
    }
    *out = 0;
    return out;
}

int discord_activity_json(char *out, size_t size, long pid, uint64_t start, const char *details, const char *state, unsigned nonce) {
    char d[260], s[260], *e = d + sizeof d;
    if (!json_text(d, e, details) || !json_text(s, s + sizeof s, state)) return -1;
    int n;
    if (*s)
        n = snprintf(out, size, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":{\"details\":\"%s\",\"state\":\"%s\","
                     "\"timestamps\":{\"start\":%llu}}},\"nonce\":\"%u\"}", pid, d, s, (unsigned long long)start, nonce);
    else
        n = snprintf(out, size, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":{\"details\":\"%s\","
                     "\"timestamps\":{\"start\":%llu}}},\"nonce\":\"%u\"}", pid, d, (unsigned long long)start, nonce);
    return n < 0 || (size_t)n >= size ? -1 : n;
}

int discord_frame(uint8_t *out, size_t size, uint32_t op, const char *json) {
    size_t len = strlen(json);
    if (size < 8 + len) return -1;
    uint32_t head[2] = {op, (uint32_t)len};
    memcpy(out, head, 8);
    memcpy(out + 8, json, len);
    return (int)(8 + len);
}

#include <pthread.h>
#include <stdlib.h>
#include <time.h>

#ifndef DISCORD_RPC_TEST  // (the test brings its own log, settings, times and places)
#include "rt.h"
#include "settings.h"
#define RETRY_MS 15000
#define REPLY_MS 5000
#define PIPE_NAME "\\\\.\\pipe\\discord-ipc-%d"
#define LAST_DIR "/tmp"
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char want_details[128], want_state[128];
static unsigned want_serial;
static bool want_on;
// The project's Discord application (a public id, not a secret). Empty keeps the feature
// off. A build can set it with -DSAVAGEWIND_DISCORD_DEFAULT_APP_ID=\"123...\"; the environment's
// SAVAGEWIND_DISCORD_APP_ID overrides it.
#ifndef SAVAGEWIND_DISCORD_DEFAULT_APP_ID
#define SAVAGEWIND_DISCORD_DEFAULT_APP_ID "1571656894538326026"  // Savage Wind (Discord Developer Portal)
#endif
static char app_id[32];  // the id in use ("" none: the feature stays off)

#ifdef _WIN32

typedef HANDLE pipe_t;
#define NO_PIPE NULL
#define pause_ms(ms) Sleep(ms)
#define own_pid() ((long)GetCurrentProcessId())

static pipe_t pipe_open(void) {
    for (int i = 0; i < 10; i++) {
        char name[48];
        snprintf(name, sizeof name, PIPE_NAME, i);
        HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
    }
    return NO_PIPE;
}

static void pipe_close(pipe_t h) { CloseHandle(h); }

static bool pipe_write(pipe_t h, const void *data, uint32_t n) {
    DWORD done;
    return WriteFile(h, data, n, &done, NULL) && done == n;
}

// The bytes that wait to be read, -1 when the pipe broke
static int pipe_waiting(pipe_t h) {
    DWORD ready = 0;
    return PeekNamedPipe(h, NULL, 0, NULL, &ready, NULL) ? (int)ready : -1;
}

// (a read gives what has come so far, and with nothing there it would wait without a limit)
static bool pipe_read(pipe_t h, void *out, uint32_t n) {
    int waited = 0;
    for (char *p = out; n;) {
        int ready = pipe_waiting(h);
        DWORD done = 0;
        if (ready < 0 || (!ready && waited >= REPLY_MS)) return false;
        if (!ready) {
            pause_ms(10);
            waited += 10;
            continue;
        }
        if (!ReadFile(h, p, n, &done, NULL)) return false;
        p += done, n -= done, waited = 0;
    }
    return true;
}

static bool pipe_alive(pipe_t h) { return pipe_waiting(h) >= 0; }

#else

typedef int pipe_t;
#define NO_PIPE (-1)
#define own_pid() ((long)getpid())
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // (macOS: SO_NOSIGPIPE on the socket instead)
#endif

static void pause_ms(int ms) {
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    nanosleep(&t, NULL);
}

// Waits REPLY_MS at most until the socket can be read or written (or broke: the call that follows tells)
static bool pipe_wait(pipe_t h, short what) {
    struct pollfd p = {h, what, 0};
    int r;
    do r = poll(&p, 1, REPLY_MS);
    while (r < 0 && errno == EINTR);
    return r > 0;
}

static pipe_t socket_open(const char *path) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a.sun_path) return NO_PIPE;
    strcpy(a.sun_path, path);
    int h = socket(AF_UNIX, SOCK_STREAM, 0);
    if (h < 0) return NO_PIPE;
    fcntl(h, F_SETFD, FD_CLOEXEC);
    fcntl(h, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(h, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    if (!connect(h, (struct sockaddr *)&a, sizeof a)) return h;
    int err = errno;
    socklen_t len = sizeof err;
    if (err == EINPROGRESS && pipe_wait(h, POLLOUT) && !getsockopt(h, SOL_SOCKET, SO_ERROR, &err, &len) && !err) return h;
    close(h);
    return NO_PIPE;
}

// Discord puts its socket in the first of these folders that is set; its Flatpak and Snap packages, in one of their own
// inside it. All are tried: the game can have other variables than Discord.
static pipe_t pipe_open(void) {
    static const char *const vars[] = {"XDG_RUNTIME_DIR", "TMPDIR", "TMP", "TEMP", NULL};
    static const char *const subs[] = {"", "app/com.discordapp.Discord/", "snap.discord/"};
    for (size_t v = 0; v < sizeof vars / sizeof *vars; v++) {
        const char *dir = vars[v] ? getenv(vars[v]) : LAST_DIR;
        if (!dir || !*dir) continue;
        for (size_t s = 0; s < sizeof subs / sizeof *subs; s++)
            for (int i = 0; i < 10; i++) {
                char path[256];
                if ((size_t)snprintf(path, sizeof path, "%s/%sdiscord-ipc-%d", dir, subs[s], i) >= sizeof path) continue;
                pipe_t h = socket_open(path);
                if (h != NO_PIPE) return h;
            }
    }
    return NO_PIPE;
}

static void pipe_close(pipe_t h) { close(h); }

static bool pipe_write(pipe_t h, const void *data, uint32_t n) {
    for (const char *p = data; n;) {
        ssize_t done = send(h, p, n, MSG_NOSIGNAL);
        if (done > 0) p += done, n -= (uint32_t)done;
        else if (errno == EINTR) continue;
        else if ((errno != EAGAIN && errno != EWOULDBLOCK) || !pipe_wait(h, POLLOUT)) return false;
    }
    return true;
}

static bool pipe_read(pipe_t h, void *out, uint32_t n) {
    for (char *p = out; n;) {
        ssize_t done = recv(h, p, n, 0);
        if (done > 0) p += done, n -= (uint32_t)done;
        else if (!done) return false;  // (closed)
        else if (errno == EINTR) continue;
        else if ((errno != EAGAIN && errno != EWOULDBLOCK) || !pipe_wait(h, POLLIN)) return false;
    }
    return true;
}

// The bytes that wait to be read (8, a frame's head, at most), -1 when the socket broke
static int pipe_waiting(pipe_t h) {
    char head[8];
    ssize_t n = recv(h, head, sizeof head, MSG_PEEK);
    if (n > 0) return (int)n;
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
}

// (a closed socket can still have something to read, so the closing is asked for on its own)
static bool pipe_alive(pipe_t h) {
    struct pollfd p = {h, POLLIN, 0};
    return !(poll(&p, 1, 0) > 0 && p.revents & (POLLHUP | POLLERR | POLLNVAL)) && pipe_waiting(h) >= 0;
}

#endif

static bool pipe_send(pipe_t h, uint32_t op, const char *json) {
    uint8_t f[2048];
    int n = discord_frame(f, sizeof f, op, json);
    return n > 0 && pipe_write(h, f, (uint32_t)n);
}

// One frame, waiting REPLY_MS at most (the text cut to fit); false: nothing came, or the pipe broke
static bool pipe_receive(pipe_t h, uint32_t *op, char *text, size_t size) {
    for (int waited = 0; ; waited += 50) {
        int ready = pipe_waiting(h);
        if (ready < 0) return false;
        if (ready >= 8) break;
        if (waited >= REPLY_MS) return false;
        pause_ms(50);
    }
    uint32_t head[2];
    if (!pipe_read(h, head, 8)) return false;
    *op = head[0];
    size_t kept = 0;
    for (uint32_t left = head[1]; left;) {
        char part[512];
        uint32_t n = left < sizeof part ? left : sizeof part;
        if (!pipe_read(h, part, n)) return false;
        left -= n;
        size_t take = kept + n < size ? n : size - 1 - kept;
        memcpy(text + kept, part, take);
        kept += take;
    }
    text[kept] = 0;
    return true;
}

static bool handshake(pipe_t h) {
    char json[96], reply[512] = "";
    uint32_t op = 0;
    snprintf(json, sizeof json, "{\"v\":1,\"client_id\":\"%s\"}", app_id);
    if (!pipe_send(h, 0, json) || !pipe_receive(h, &op, reply, sizeof reply)) return false;
    if (op == 2 || !strstr(reply, "\"READY\"")) {
        LOG("[discord] refused: %s\n", reply);
        return false;
    }
    return true;
}

static bool send_activity(pipe_t h, uint64_t start, const char *details, const char *state) {
    static unsigned nonce;
    char json[1024], reply[512] = "";
    uint32_t op = 0;
    if (discord_activity_json(json, sizeof json, own_pid(), start, details, state, ++nonce) < 0) return true;
    if (!pipe_send(h, 1, json) || !pipe_receive(h, &op, reply, sizeof reply)) return false;
    if (op == 2) return false;
    if (strstr(reply, "\"ERROR\"")) LOG("[discord] %s\n", reply);
    return true;
}

static void *discord_thread(void *arg) {
    (void)arg;
    uint64_t start = (uint64_t)time(NULL);
    bool told_waiting = false;
    pipe_t h = NO_PIPE;
    unsigned sent = 0;
    for (;;) {
        pthread_mutex_lock(&lock);
        bool on = want_on;
        pthread_mutex_unlock(&lock);
        if (!on) {  // the switch went off: Discord clears the status when the pipe closes
            if (h != NO_PIPE) pipe_close(h), h = NO_PIPE, LOG("[discord] off\n");
            pause_ms(500);
            continue;
        }
        if (h == NO_PIPE) {
            h = pipe_open();
            if (h == NO_PIPE || !handshake(h)) {
                if (h != NO_PIPE) pipe_close(h), h = NO_PIPE;
                if (!told_waiting) LOG("[discord] not connected, trying every %d s\n", RETRY_MS / 1000);
                told_waiting = true;
                pause_ms(RETRY_MS);
                continue;
            }
            LOG("[discord] connected\n");
            told_waiting = false;
            sent = 0;  // (a new connection tells Discord the text as it is)
        }
        char details[128], state[128];
        pthread_mutex_lock(&lock);
        unsigned serial = want_serial;
        memcpy(details, want_details, sizeof details);
        memcpy(state, want_state, sizeof state);
        on = want_on;
        pthread_mutex_unlock(&lock);
        if (!on) continue;  // (the head of the loop closes the pipe)
        if (!pipe_alive(h)) {
            pipe_close(h), h = NO_PIPE;
            LOG("[discord] connection lost\n");
            pause_ms(1000);
            continue;
        }
        if (serial != sent) {
            if (!send_activity(h, start, details, state)) {
                pipe_close(h), h = NO_PIPE;
                LOG("[discord] connection lost\n");
                pause_ms(1000);
                continue;
            }
            LOG("[discord] %s | %s\n", details, state);
            sent = serial;
        }
        pause_ms(1000);
    }
    return NULL;
}

void discord_rpc_set(const char *details, const char *state) {
    static bool up;  // the thread exists and an application id is set (else nothing runs, whatever the switch says)
    if (!up) {
        const char *id = getenv("SAVAGEWIND_DISCORD_APP_ID");
        if (!id || !*id) id = g_settings.discord_app_id;
        if (!id || !*id) id = SAVAGEWIND_DISCORD_DEFAULT_APP_ID;
        snprintf(app_id, sizeof app_id, "%s", id);
        if (!app_id[0]) LOG("[discord] off: no Discord application id (built-in default, discord_app_id, or SAVAGEWIND_DISCORD_APP_ID)\n");
        else if (!discord_app_id_valid(app_id)) {
            LOG("[discord] off: the application id is not valid\n");
            app_id[0] = 0;
        } else {
            pthread_t t;
            if (!pthread_create(&t, NULL, discord_thread, NULL)) pthread_detach(t);
            else app_id[0] = 0;
        }
        up = app_id[0] != 0;
    }
    // On by the switch (Options > Gameplay), unless the environment forces it either way (SAVAGEWIND_DISCORD=0|1)
    const char *env = getenv("SAVAGEWIND_DISCORD");
    bool on = env && *env ? atoi(env) != 0 : g_settings.discord_rpc;
    pthread_mutex_lock(&lock);
    want_on = on;
    if (on && (strcmp(want_details, details) || strcmp(want_state, state))) {
        snprintf(want_details, sizeof want_details, "%s", details);
        snprintf(want_state, sizeof want_state, "%s", state);
        want_serial++;
    }
    pthread_mutex_unlock(&lock);
}
