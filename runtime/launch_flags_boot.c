// Launch options at start and at PLAY: see launch_flags_boot.h.
#include "launch_flags_boot.h"

#include <stdio.h>
#include <string.h>

#include "control.h"
#include "launch_flags.h"
#include "paths.h"
#include "platform.h"
#include "settings.h"
#include "wrapper_cmd.h"

#include <stdlib.h>

static bool g_off;
static bool g_wrapped;  // (WRAPPER_CMD_MARK on the command line: already inside the wrapper)

static const char *active_wrapper(void) {
    if (g_off || g_wrapped || getenv("SAVAGEWIND_WRAPPED")) return NULL;
    const char *env = getenv("SAVAGEWIND_WRAPPER");
    if (env && *env) return env;
    if (g_settings.wrapper_cmd[0]) return g_settings.wrapper_cmd;
    return NULL;
}

static void mark_wrapped(void) {
#ifdef _WIN32
    _putenv_s("SAVAGEWIND_WRAPPED", "1");
#else
    setenv("SAVAGEWIND_WRAPPED", "1", 1);
#endif
}

// wait: this process stays until the wrapper ends, and exits with its status (else it ends at once).
static void exec_with_wrapper(char *const base_av[], const char *why, bool wait) {
    const char *wrap = active_wrapper();
    if (!wrap) {
        plat_exec(base_av);
        return;
    }
    char buf[1024];
    char *wrapped_av[128];
    // (the environment variable alone isn't enough: a sandbox that starts the game with a clean environment would have
    // it start the wrapper again, without end)
    char *marked_av[128];
    int n = wrapper_cmd_add_mark(base_av, marked_av, 128) ? wrapper_cmd_build_argv(wrap, marked_av, buf, sizeof buf, wrapped_av, 128) : -1;
    if (n > 0) {
        fprintf(stderr, "[wrapper] %s: running through '%s'\n", why, wrap);
        mark_wrapped();
        control_listen(false);  // (the copy started takes the port)
        if (wait) plat_exec_wait(wrapped_av);
        else plat_exec(wrapped_av);
        control_listen(true);
        fprintf(stderr, "[wrapper] failed to launch wrapper command '%s'\n", wrap);
        return;
    }
    if (n < 0) fprintf(stderr, "[wrapper] invalid wrapper command '%s'; launching directly\n", wrap);
    plat_exec(base_av);
}

bool launch_flags_disabled(void) { return g_off; }

bool launch_flags_path(char *out, size_t n) {
    char root[1024];
    const char *known = rt_data_root();  // (set once rt_paths_init has run: the start screen)
    if (known && *known) snprintf(root, sizeof root, "%s", known);
    else if (!rt_peek_data_root(root, sizeof root)) return false;
    return (size_t)snprintf(out, n, "%s/" LF_FILE, root) < n;
}

void launch_flags_boot(int argc, char **argv) {
    bool config = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], LF_OFF_SWITCH)) g_off = true;
        else if (!strcmp(argv[i], WRAPPER_CMD_MARK)) g_wrapped = true;
        else if (!strcmp(argv[i], "--config")) config = true;
    }
    LfList none = {.n = 0};
    if (g_off) {
        if (lf_applied()[0]) lf_apply(&none);  // (a restart from an earlier start with them)
        fprintf(stderr, "[flags] " LF_OFF_SWITCH ": the saved launch options are not used\n");
        return;
    }
    if (config) return;  // (the start screen is always clean; PLAY restarts with the flags)
    char path[1100];
    static LfList l;
    if (!launch_flags_path(path, sizeof path)) return;
    lf_load(&l, path);  // (no file: an empty list)
    if (lf_in_effect(&l)) return;
    int n = lf_apply(&l);
    fprintf(stderr, "[flags] %d launch option(s) from %s: restarting with them\n", n, path);
    plat_exec_wait(NULL);  // (early in main: nothing open yet, and a command's exit status stays)
    fprintf(stderr, "[flags] could not restart; going on with the options set from here\n");
}

void launch_flags_play(const char *root) {
    if (g_off) return;
    char path[1100];
    static LfList l;
    bool flags_changed = launch_flags_path(path, sizeof path) && (lf_load(&l, path), !lf_in_effect(&l));
    if (!flags_changed && !active_wrapper()) return;
    if (flags_changed) lf_apply(&l);
    launch_play_restart(root, flags_changed ? "launch options changed" : "wrapper command");
}

void launch_play_restart(const char *root, const char *why) {
    char exe[4096];
    if (!plat_exe_path(exe, sizeof exe)) return;
    char *av[6] = {exe, (char *)"--play", NULL, NULL, NULL, NULL};
    int n = 2;
    if (g_off) av[n++] = (char *)LF_OFF_SWITCH;  // (this start's recovery switch, kept)
    if (g_wrapped) av[n++] = (char *)WRAPPER_CMD_MARK;
    if (root && *root && strcmp(root, rt_game_dir())) av[n++] = (char *)root;
    fprintf(stderr, "[flags] %s: restarting into the game\n", why);
    exec_with_wrapper(av, why, false);  // (the start screen is open: its window would stay, not answering)
    fprintf(stderr, "[flags] could not restart\n");
}

void launch_wrapper_boot(int argc, char **argv) {
    if (!active_wrapper() || argc < 1) return;
    char exe[4096];
    char *base_av[64];
    int n = 0;
    base_av[n++] = plat_exe_path(exe, sizeof exe) ? exe : argv[0];
    for (int i = 1; i < argc && n < 63; i++) base_av[n++] = argv[i];
    base_av[n] = NULL;
    exec_with_wrapper(base_av, "startup", true);
}
