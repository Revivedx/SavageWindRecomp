// The messages, and the whole feature against a stand-in for the Discord app: a thread here that listens on a Unix socket
// in a new folder (on Windows, on a pipe of another name), so a real Discord is never touched.
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define DISCORD_RPC_TEST
#define RETRY_MS 200
#define REPLY_MS 600
#define PIPE_NAME "\\\\.\\pipe\\savagewind-test-ipc-%d"
#define LAST_DIR "/nonexistent"
static struct { bool discord_rpc; char discord_app_id[32]; } g_settings;
static void LOG(const char *fmt, ...);
#include "../runtime/discord_rpc.c"
#ifndef _WIN32
#include <sys/stat.h>
#endif

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static char log_text[65536];

static void LOG(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    pthread_mutex_lock(&log_lock);
    size_t n = strlen(log_text);
    vsnprintf(log_text + n, sizeof log_text - n, fmt, a);
    pthread_mutex_unlock(&log_lock);
    va_end(a);
}

static void log_clear(void) {
    pthread_mutex_lock(&log_lock);
    log_text[0] = 0;
    pthread_mutex_unlock(&log_lock);
}

static void log_wait(const char *what) {
    for (int ms = 0; ms < 10000; ms += 20) {
        pthread_mutex_lock(&log_lock);
        bool seen = strstr(log_text, what) != NULL;
        pthread_mutex_unlock(&log_lock);
        if (seen) return;
        pause_ms(20);
    }
    fprintf(stderr, "FAIL: \"%s\" isn't in the log:\n%s", what, log_text);
    exit(1);
}

// The stand-in's side
#ifdef _WIN32
static HANDLE door;
static void app_open(void) {
    door = CreateNamedPipeA("\\\\.\\pipe\\savagewind-test-ipc-3", PIPE_ACCESS_DUPLEX, 0, 1, 4096, 4096, 0, NULL);
    assert(door != INVALID_HANDLE_VALUE);
}
static HANDLE app_accept(void) { assert(ConnectNamedPipe(door, NULL) || GetLastError() == ERROR_PIPE_CONNECTED); return door; }
static void app_close(void) {}
static void app_hang_up(HANDLE c) { FlushFileBuffers(c); CloseHandle(c); }
#else
static int door = -1;
static char door_path[100];
static void app_open(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strcpy(a.sun_path, door_path);
    unlink(door_path);
    door = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(door >= 0 && !bind(door, (struct sockaddr *)&a, sizeof a) && !listen(door, 4));
}
static int app_accept(void) {
    assert(pipe_wait(door, POLLIN) || pipe_wait(door, POLLIN) || pipe_wait(door, POLLIN));
    int c = accept(door, NULL, NULL);
    assert(c >= 0);
    fcntl(c, F_SETFL, O_NONBLOCK);
    return c;
}
static void app_close(void) { close(door); unlink(door_path); }
static void app_hang_up(int c) { close(c); }
#endif

static void app_expect(pipe_t c, uint32_t op, const char *what) {
    uint32_t got = 99;
    char text[2048] = "";
    bool came = false;
    for (int i = 0; i < 8 && !came; i++) came = pipe_receive(c, &got, text, sizeof text);
    if (!came || got != op || !strstr(text, what)) {
        fprintf(stderr, "FAIL: wanted op %u with %s, got %u: %s\n", op, what, got, text);
        exit(1);
    }
}

static void app_welcome(pipe_t c) {
    app_expect(c, 0, "\"client_id\":\"1234\"");
    const char *ready = "{\"cmd\":\"DISPATCH\",\"evt\":\"READY\"}";
    uint8_t f[512];  // (in two pieces, with a pause inside the text)
    int n = discord_frame(f, sizeof f, 1, ready);
    assert(pipe_write(c, f, 12));
    pause_ms(100);
    assert(pipe_write(c, f + 12, (uint32_t)n - 12));
}

static void test_talk(void) {
    g_settings.discord_rpc = true;
    strcpy(g_settings.discord_app_id, "1234");

    // No Discord: one line, not one for each try
    discord_rpc_set("Hyrule Field", "Exploring");
    log_wait("not connected");
    log_clear();
    pause_ms(3 * RETRY_MS);
    assert(!log_text[0]);

    // Discord opens later: the handshake, then the status
    app_open();
    pipe_t c = app_accept();
    app_welcome(c);
    app_expect(c, 1, "\"details\":\"Hyrule Field\",\"state\":\"Exploring\"");
    assert(pipe_send(c, 1, "{\"cmd\":\"SET_ACTIVITY\",\"evt\":null}"));
    log_wait("connected\n[discord] Hyrule Field | Exploring");

    // A change goes out; an error in the answer is logged and the connection stays
    discord_rpc_set("Kakariko", "");
    app_expect(c, 1, "\"details\":\"Kakariko\",\"timestamps\"");
    assert(pipe_send(c, 1, "{\"evt\":\"ERROR\",\"data\":{}}"));
    log_wait("\"ERROR\"");
    log_wait("Kakariko | ");

    // Discord closes and comes back: the status is sent again
    log_clear();
    app_hang_up(c), app_close();
    log_wait("connection lost");
    log_wait("not connected");
    app_open();
    c = app_accept();
    app_welcome(c);
    app_expect(c, 1, "Kakariko");

    // It hangs up without an answer
    log_clear();
    app_hang_up(c), app_close();
    discord_rpc_set("Lurelin", "");
    log_wait("connection lost");

    // Refused: the reason is in the log, and it tries again
    app_open();
    c = app_accept();
    app_expect(c, 0, "1234");
    assert(pipe_send(c, 2, "{\"code\":4000,\"message\":\"Invalid Client ID\"}"));
    app_hang_up(c), app_close();
    log_wait("refused: {\"code\":4000");

    // One that takes the connection and says nothing, then one that stops in the middle of a frame: let go in time
    app_open();
    c = app_accept();
    app_expect(c, 0, "1234");
    for (int ms = 0; pipe_alive(c); ms += 50) { assert(ms < 5 * REPLY_MS); pause_ms(50); }
    app_hang_up(c), app_close();
    app_open();
    c = app_accept();
    app_expect(c, 0, "1234");
    assert(pipe_write(c, "\1\0\0\0\100\0\0\0{", 9));
    for (int ms = 0; pipe_alive(c); ms += 50) { assert(ms < 5 * REPLY_MS); pause_ms(50); }
    app_hang_up(c), app_close();

    // The switch goes off: the connection closes, and Discord clears the status
    app_open();
    c = app_accept();
    app_welcome(c);
    app_expect(c, 1, "Lurelin");
    assert(pipe_send(c, 1, "{}"));
    log_clear();
    g_settings.discord_rpc = false;
    discord_rpc_set("Lurelin", "");
    log_wait("[discord] off");
    for (int ms = 0; pipe_alive(c); ms += 50) { assert(ms < 2000); pause_ms(50); }
    app_hang_up(c), app_close();
}

#ifndef _WIN32
// Every place where Discord can have its socket, and nothing but a socket that answers
static void test_places(const char *root) {
    static const char *const vars[] = {"XDG_RUNTIME_DIR", "TMPDIR", "TMP", "TEMP"};
    static const char *const ends[] = {"discord-ipc-0", "discord-ipc-9", "app/com.discordapp.Discord/discord-ipc-0", "snap.discord/discord-ipc-1"};
    char dir[160];
    snprintf(dir, sizeof dir, "%s/app", root), mkdir(dir, 0700);
    snprintf(dir, sizeof dir, "%s/app/com.discordapp.Discord", root), mkdir(dir, 0700);
    snprintf(dir, sizeof dir, "%s/snap.discord", root), mkdir(dir, 0700);
    for (int v = 0; v < 4; v++) unsetenv(vars[v]);
    assert(pipe_open() == NO_PIPE);
    for (int v = 0; v < 4; v++) {
        setenv(vars[v], root, 1);
        for (int e = 0; e < 4; e++) {
            snprintf(door_path, sizeof door_path, "%s/%s", root, ends[e]);
            app_open();
            pipe_t h = pipe_open();
            assert(h != NO_PIPE);
            pipe_close(h);
            close(door);  // (the file stays, as after a crash of Discord)
            assert(pipe_open() == NO_PIPE);
            unlink(door_path);
        }
        unsetenv(vars[v]);
    }

    // Discord gone in the middle of a write: an error, not the signal that ends the process
    snprintf(door_path, sizeof door_path, "%s/gone", root);
    app_open();
    pipe_t h = socket_open(door_path), c = app_accept();
    app_hang_up(c), app_close();
    assert(!pipe_alive(h) && !pipe_send(h, 1, "{}"));
    pipe_close(h);

    char far[300];
    memset(far, 'a', sizeof far - 1), far[0] = '/', far[sizeof far - 1] = 0;
    setenv("XDG_RUNTIME_DIR", far, 1);  // too long for a socket's address
    assert(pipe_open() == NO_PIPE);
    setenv("XDG_RUNTIME_DIR", root, 1);
    snprintf(door_path, sizeof door_path, "%s/discord-ipc-3", root);
}
#endif

int main(void) {
    char j[1024];

    // Escaped text
    assert(discord_activity_json(j, sizeof j, 42, 1000, "Isla \"Eventide\"\\", "", 7) > 0);
    assert(strstr(j, "\"details\":\"Isla \\\"Eventide\\\"\\\\\""));
    assert(!strstr(j, "\"state\""));  // (Discord refuses an empty state)
    assert(strstr(j, "\"pid\":42"));
    assert(strstr(j, "\"start\":1000"));
    assert(strstr(j, "\"nonce\":\"7\""));
    assert(strstr(j, "\"cmd\":\"SET_ACTIVITY\""));

    // UTF-8 goes through as it is
    assert(discord_activity_json(j, sizeof j, 1, 1, "Aldea Kakariko", "Cañón", 1) > 0);
    assert(strstr(j, "\"state\":\"Cañón\""));

    // Too small a buffer fails rather than cuts
    assert(discord_activity_json(j, 16, 1, 1, "Aldea Kakariko", "Necluda", 1) < 0);

    // The frame: op and length, little endian, then the text
    uint8_t f[64];
    int n = discord_frame(f, sizeof f, 1, "{}");
    assert(n == 10);
    assert(f[0] == 1 && f[1] == 0 && f[4] == 2 && f[5] == 0);
    assert(f[8] == '{' && f[9] == '}');
    assert(discord_frame(f, 9, 1, "{}") < 0);

    // The id: digits only
    assert(discord_app_id_valid("1234567890123456789"));
    assert(!discord_app_id_valid(""));
    assert(!discord_app_id_valid("12ab"));

#ifdef _WIN32
    test_talk();
#else
    char root[] = "/tmp/sw-discord-XXXXXX", sub[64];
    assert(mkdtemp(root));
    test_places(root);
    test_talk();
    snprintf(sub, sizeof sub, "%s/app/com.discordapp.Discord", root), rmdir(sub);
    snprintf(sub, sizeof sub, "%s/app", root), rmdir(sub);
    snprintf(sub, sizeof sub, "%s/snap.discord", root), rmdir(sub);
    assert(!rmdir(root));
#endif

    puts("PASS: discord_rpc");
}
