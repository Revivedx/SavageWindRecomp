// The switches of runtime/benchopt.h and their control commands.
#include "benchopt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "control.h"
#include "rt.h"

// Each one's "on": 1, or a number where the switch is a setting (prefetch_cmds: 64-byte lines ahead, 1 KB. On the
// Steam Deck 8 to 64 lines all measured 2-2.7% off the render thread's cycles, 16 the most; 0 is the old code)
#define OPT_DEFAULT(id) (OPT_##id == OPT_PREFETCH_CMDS ? 16 : OPT_##id == OPT_PREFETCH_CALLS ? 2 : OPT_##id == OPT_XLATE_LEAN ? 127 : OPT_##id == OPT_FB_BARRIER ? 3 : OPT_##id == OPT_GSNAP_CS_W ? 0 : OPT_DEFAULT_GAME(id))
// (window_poll in milliseconds. Off on Windows: between two polls the thread that owns the window sleeps and answers no
// message, where SDL's wait returns for each one. With the display on an Intel GPU and the game on an NVIDIA one the
// desktop flashed over the game, in a window too, and stopped with this off (#1931))
#ifdef _WIN32
#define WINDOW_POLL_DEFAULT 0
#else
#define WINDOW_POLL_DEFAULT 4
#endif
#define OPT_DEFAULT_GAME(id) (OPT_##id == OPT_WINDOW_POLL ? WINDOW_POLL_DEFAULT : 1)
#define X(id, name, text) [OPT_##id] = OPT_DEFAULT(id),
int g_opt[OPT_COUNT] = {BENCHOPT_LIST(X)};
static const int opt_default[OPT_COUNT] = {BENCHOPT_LIST(X)};
#undef X

static const struct { const char *name, *text; } info[OPT_COUNT] = {
#define X(id, name, text) [OPT_##id] = {name, text},
    BENCHOPT_LIST(X)
#undef X
};

static int find(const char *name, size_t len) {
    for (int i = 0; i < OPT_COUNT; i++)
        if (strlen(info[i].name) == len && !strncmp(info[i].name, name, len)) return i;
    return -1;
}

// SAVAGEWIND_OPT_ON=<name>[=<value>],...: switches on (a switch that is a setting: its value; plain: its default, or 1
// where that is 0), after SAVAGEWIND_OPT_OFF. For a switch that acts only where an image is made (r8_dcc), the start is
// where it reaches every image.
static void benchopt_env_on(void) {
    const char *e = getenv("SAVAGEWIND_OPT_ON");
    if (!e) return;
    while (*e) {
        size_t len = strcspn(e, ","), nlen = strcspn(e, ",=");
        int i = find(e, nlen < len ? nlen : len);
        int v = i >= 0 && opt_default[i] ? opt_default[i] : 1;
        if (nlen < len) v = atoi(e + nlen + 1);
        if (i >= 0 && v >= 0 && v <= 4096) g_opt[i] = v;
        else fprintf(stderr, "[opt] SAVAGEWIND_OPT_ON: no switch %.*s (or its value is not 0 to 4096)\n", (int)len, e);
        e += len;
        if (*e == ',') e++;
    }
}

// Before main: the first draw may come before any init call of this file would.
__attribute__((constructor)) static void benchopt_env(void) {
    const char *e = getenv("SAVAGEWIND_OPT_OFF");
    if (!e || !*e) { benchopt_env_on(); return; }
    while (*e) {
        size_t len = strcspn(e, ",");
        if (len == 3 && !strncmp(e, "all", 3)) {
            for (int i = 0; i < OPT_COUNT; i++) g_opt[i] = 0;
        } else {
            int i = find(e, len);
            if (i >= 0) g_opt[i] = 0;
            else fprintf(stderr, "[opt] SAVAGEWIND_OPT_OFF: no switch named %.*s\n", (int)len, e);
        }
        e += len;
        if (*e == ',') e++;
    }
    benchopt_env_on();
}

// opt                 every switch and its state
// opt <name> [0|1]    show or set one;  opt all 0|1  sets every one
static void cmd_opt(int argc, char **argv, ControlReply *r) {
    if (argc >= 3) {
        char *end;
        long n = strtol(argv[2], &end, 10);  // (0 / 1 for most; a few take a number, e.g. a distance)
        int v = !strcmp(argv[2], "on") ? 1 : !strcmp(argv[2], "off") ? 0 : (int)n;
        if (strcmp(argv[2], "on") && strcmp(argv[2], "off") && (end == argv[2] || *end || n < 0 || n > 4096)) {
            control_fail(r, "opt %s: the value is on, off or a number from 0 to 4096", argv[1]);
            return;
        }
        if (!strcmp(argv[1], "all")) {  // (all 1: each one's default)
            for (int i = 0; i < OPT_COUNT; i++) g_opt[i] = v ? opt_default[i] : 0;
        } else {
            int i = find(argv[1], strlen(argv[1]));
            if (i < 0) {
                control_fail(r, "no switch named %s", argv[1]);
                return;
            }
            g_opt[i] = v;
        }
    } else if (argc == 2 && find(argv[1], strlen(argv[1])) < 0) {
        control_fail(r, "no switch named %s", argv[1]);
        return;
    }
    for (int i = 0; i < OPT_COUNT; i++)
        if (argc < 2 || !strcmp(argv[1], "all") || !strcmp(argv[1], info[i].name)) control_field_int(r, info[i].name, g_opt[i]);
}

// replay [on | off]   freeze on the frame just drawn and draw it again and again, or let the game go on
static void cmd_replay(int argc, char **argv, ControlReply *r) {
    if (argc >= 2) {
        if (!strcmp(argv[1], "on") || !strcmp(argv[1], "1")) nvn_replay_set(true);
        else if (!strcmp(argv[1], "off") || !strcmp(argv[1], "0")) nvn_replay_set(false);
        else {
            control_fail(r, "replay: on or off");
            return;
        }
    }
    control_field_bool(r, "replay", nvn_replay_on());
    control_field_int(r, "frames", (long long)nvn_replay_frames());
}

// gamelib [a | b]   which build of the game code runs (bench builds started with SAVAGEWIND_GAME_LIB_B)
static void cmd_gamelib(int argc, char **argv, ControlReply *r) {
    extern int dispatch_gamelib(void);  // runtime/dispatch.c
    extern bool dispatch_gamelib_set(int second);
    if (argc >= 2) {
        int b = !strcmp(argv[1], "b") ? 1 : !strcmp(argv[1], "a") ? 0 : -1;
        if (b < 0) {
            control_fail(r, "gamelib: a or b");
            return;
        }
        if (!dispatch_gamelib_set(b)) {
            control_fail(r, "gamelib: there is no second library (a GAMELIB_AB=1 build started with SAVAGEWIND_GAME_LIB_B)");
            return;
        }
    }
    int cur = dispatch_gamelib();
    control_field_str(r, "gamelib", cur == 1 ? "b" : "a");
    control_field_bool(r, "second", cur >= 0);
}

void benchopt_control_init(void) {
    static const ControlCmd cmds[] = {
        {"opt", "[<name> | all] [0|1]", "Show or flip the switches of runtime/benchopt.h", cmd_opt, 0},
        {"replay", "[on | off]", "Draw the last frame again and again while the game waits (timing, picture checks)", cmd_replay, 0},
        {"gamelib", "[a | b]", "Which of two loaded builds of the game code runs (bench builds, SAVAGEWIND_GAME_LIB_B)", cmd_gamelib, 0},
    };
    control_register(cmds, (int)(sizeof cmds / sizeof *cmds));
    for (int i = 0; i < OPT_COUNT; i++)
        if (!g_opt[i]) LOG("[opt] %s off (%s)\n", info[i].name, info[i].text);
        else if (g_opt[i] != opt_default[i]) LOG("[opt] %s %d (default %d; %s)\n", info[i].name, g_opt[i], opt_default[i], info[i].text);
}
