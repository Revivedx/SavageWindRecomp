// Data root and shipped resources (runtime/paths.h).
#include <SDL3/SDL.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "game_files.h"
#include "imageload.h"
#include "paths.h"
#include "platform.h"

static char g_root[1024], g_start[1024], g_exe_dir[1024];

#ifdef _WIN32
#define SEP "\\"
static bool is_link(const char *p) {  // symlink or junction
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
}
static bool resolve(const char *p, char *out, size_t n) { return _fullpath(out, p, n) != NULL; }
#define path_eq(a, b) (_stricmp(a, b) == 0)
#else
#define SEP "/"
static bool is_link(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0 && S_ISLNK(st.st_mode);
}
static bool resolve(const char *p, char *out, size_t n) {
    char buf[PATH_MAX];
    if (!realpath(p, buf)) return false;
    snprintf(out, n, "%s", buf);
    return true;
}
#define path_eq(a, b) (strcmp(a, b) == 0)
#endif

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static void mkdirs(const char *path) {
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *c = p + 1; *c; c++)
        if (*c == '/' || *c == '\\') { char s = *c; *c = 0; mkdir(p, 0755); *c = s; }
    mkdir(p, 0755);
}

static bool writable(const char *dir) {
    char t[1100];
    snprintf(t, sizeof t, "%s" SEP ".write_test", dir);
    FILE *f = fopen(t, "wb");
    if (!f) return false;
    fclose(f);
    remove(t);
    return true;
}

static void fail(const char *msg) {
    fprintf(stderr, "%s\n", msg);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Savage Wind", msg, NULL);
    exit(1);
}

static bool g_dev;  // the data root is the starting folder because it has extracted/ (a source checkout)
bool rt_dev_mode(void) { return g_dev; }

// The data root as rules 1-3 of paths.h choose it, from the starting folder and the executable's folder.
static void choose_root(char *root, size_t n, bool *dev, const char *start, const char *exe_dir) {
    const char *env = getenv("SAVAGEWIND_DATA_ROOT");
    if (dev) *dev = false;
    if (env && *env) snprintf(root, n, "%s", env);
    else if (is_dir("extracted")) {  // dev / portable: as before
        snprintf(root, n, "%s", start);
        if (dev) *dev = true;
    } else {
#ifdef _WIN32
        snprintf(root, n, "%s", exe_dir);
#elif defined(__linux__)
        // (the AppImage is read-only): $XDG_DATA_HOME/savagewind, ~/.local/share/savagewind by default
        const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
        (void)exe_dir;
        if (xdg && *xdg == '/') snprintf(root, n, "%s/savagewind", xdg);
        else snprintf(root, n, "%s/.local/share/savagewind", home && *home ? home : "/tmp");
#else
        const char *home = getenv("HOME");
        (void)exe_dir;
        snprintf(root, n, "%s/Library/Application Support/" RT_BUNDLE_ID, home && *home ? home : "/tmp");
#endif
    }
}

static void exe_folder(char *out, size_t n) {
    if (!plat_exe_path(out, n)) return;
    char *s = strrchr(out, '/'), *b = strrchr(out, '\\');
    if (b > s) s = b;
    if (s) *s = 0;
}

bool rt_peek_data_root(char *out, size_t n) {
    char start[1024], exe[1024] = "";
    if (!getcwd(start, sizeof start)) return false;
    exe_folder(exe, sizeof exe);
    choose_root(out, n, NULL, start, exe);
    return out[0] != 0;
}

void rt_paths_init(void) {
    if (!getcwd(g_start, sizeof g_start)) g_start[0] = 0;
    exe_folder(g_exe_dir, sizeof g_exe_dir);
    char root[1024];
    choose_root(root, sizeof root, &g_dev, g_start, g_exe_dir);
    mkdirs(root);
    char msg[1400];
    if (!is_dir(root) || !writable(root) || chdir(root) != 0) {
#ifdef _WIN32
        snprintf(msg, sizeof msg, "Savage Wind can't write to its folder:\n%s\n\nIt keeps game files, saves and settings "
                 "next to the program. Move the \"Savage Wind\" folder somewhere you can write to (e.g. Documents or "
                 "Desktop, not Program Files) and start it again.", root);
#else
        snprintf(msg, sizeof msg, "Savage Wind can't write to its data folder:\n%s", root);
#endif
        fail(msg);
    }
    if (!getcwd(g_root, sizeof g_root)) snprintf(g_root, sizeof g_root, "%s", root);
    fprintf(stderr, "[paths] data: %s\n", g_root);
}

const char *rt_data_root(void) { return g_root; }
const char *rt_start_dir(void) { return g_start; }

bool rt_resource(const char *name, const char *dev_rel, char *out, size_t n) {
    char c[4][1100] = {{0}};
    if (name) {
        snprintf(c[0], sizeof c[0], "%s" SEP "%s", g_exe_dir, name);
        snprintf(c[1], sizeof c[1], "%s" SEP ".." SEP "Resources" SEP "%s", g_exe_dir, name);  // .app/Contents/Resources
    }
    if (dev_rel) {
        snprintf(c[2], sizeof c[2], "%s" SEP "%s", g_start, dev_rel);
        snprintf(c[3], sizeof c[3], "%s" SEP ".." SEP "%s", g_exe_dir, dev_rel);  // build/savagewind -> repo root
    }
    for (int i = 0; i < 4; i++)
        if (c[i][0] && exists(c[i])) return (size_t)snprintf(out, n, "%s", c[i]) < n;  // (as is: a venv python must stay a link)
    return false;
}

// ---- game files
#define PLACE_MARKER "savage-wind-game-files.txt"
static const char PLACE_TEXT[] = "Savage Wind's copy of the game files. Savage Wind made this folder and deletes it.";
static char g_game_dir[1024] = RT_GAME_DIR_DEFAULT;

const char *rt_game_dir(void) { return g_game_dir; }

void rt_set_game_dir(const char *dir) {
    snprintf(g_game_dir, sizeof g_game_dir, "%s", dir && *dir ? dir : RT_GAME_DIR_DEFAULT);
}

static bool is_default_dir(const char *dir) { return !strcmp(dir, RT_GAME_DIR_DEFAULT); }
static bool is_abs(const char *p) { return p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':'); }

bool rt_game_path(const char *rel, char *out, size_t n) {
    if (is_abs(g_game_dir)) return (size_t)snprintf(out, n, "%s/%s", g_game_dir, rel) < n;
    return (size_t)snprintf(out, n, "%s/%s/%s", g_root, g_game_dir, rel) < n;
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
#ifdef _WIN32
    const char *b = strrchr(p, '\\');
    if (!s || (b && b > s)) s = b;
#endif
    return s ? s + 1 : p;
}

bool rt_place_dir(const char *parent, char *out, size_t n) {
#ifdef _WIN32
    if (n > 160) n = 160;  // (MAX_PATH with the game's longest file names under it)
#endif
    char p[1024];
    if (!parent || !is_abs(parent) || (size_t)snprintf(p, sizeof p, "%s", parent) >= sizeof p) return false;
    size_t k = strlen(p);
    while (k > 1 && (p[k - 1] == '/' || p[k - 1] == '\\')) p[--k] = 0;  // ("D:\\" too: the name follows a separator)
    if (!strcmp(base_name(p), RT_PLACE_NAME)) return (size_t)snprintf(out, n, "%s", p) < n;  // (chosen again)
    return (size_t)snprintf(out, n, "%s%s" RT_PLACE_NAME, p, !strcmp(p, "/") ? "" : SEP) < n;
}

// A folder of ours: its name, a real folder, our marker in it
static bool is_place(const char *dir) {
    char m[1200], line[sizeof PLACE_TEXT] = "";
    if (!is_abs(dir) || strcmp(base_name(dir), RT_PLACE_NAME) || is_link(dir) || !is_dir(dir)) return false;
    snprintf(m, sizeof m, "%s" SEP PLACE_MARKER, dir);
    FILE *f = is_link(m) ? NULL : fopen(m, "rb");
    if (!f) return false;
    size_t k = fread(line, 1, sizeof line - 1, f);
    fclose(f);
    return k == sizeof line - 1 && !strcmp(line, PLACE_TEXT);
}

bool rt_place_create(const char *dir) {
    if (is_place(dir)) return writable(dir);
    char m[1200];
    if (!is_abs(dir) || strcmp(base_name(dir), RT_PLACE_NAME) || is_link(dir)) return false;
    if (is_dir(dir)) {  // (somebody else's: only an empty one is taken)
        if (rmdir(dir) != 0) return false;
    } else if (exists(dir)) return false;
    if (mkdir(dir, 0755) != 0) return false;
    snprintf(m, sizeof m, "%s" SEP PLACE_MARKER, dir);
    FILE *f = fopen(m, "wb");
    bool ok = f && fwrite(PLACE_TEXT, 1, sizeof PLACE_TEXT - 1, f) == sizeof PLACE_TEXT - 1;
    if (f && fclose(f) != 0) ok = false;
    if (!ok) remove(m), rmdir(dir);
    return ok;
}

bool rt_game_place_missing(const char *game_dir) { return is_abs(game_dir) && !is_dir(game_dir); }

const char *rt_game_code_dir(const char *game_dir) {
    return is_place(game_dir) ? RT_GAME_DIR_DEFAULT : game_dir;
}

// game_dir must be <data root>/extracted, a real folder (a dev worktree's symlinked extracted/ is refused), or a place
static bool game_dir_ok(const char *game_dir) {
    char want[1100], got[1100];
    if (is_place(game_dir)) return true;
    snprintf(want, sizeof want, "%s" SEP RT_GAME_DIR_DEFAULT, g_root);
    if (!g_root[0] || is_link(game_dir) || !resolve(game_dir, got, sizeof got)) return false;
    return path_eq(want, got);
}

static bool is_code_file(const char *name) {
    return !strcmp(name, GAMELIB_NAME) || !strcmp(name, GAMELIB_NAME ".id") || !strcmp(name, ".gamebuild");
}

bool rt_remove_game_file(const char *game_dir, const char *name) {
    bool known = false;
    for (size_t i = 0; i < sizeof GAME_FILES / sizeof *GAME_FILES; i++) known |= !strcmp(name, GAME_FILES[i]);
    if (!known || !game_dir_ok(game_dir)) {
        fprintf(stderr, "[paths] refusing to delete %s/%s (not app-created game files in the data root)\n", game_dir, name);
        return false;
    }
    char p[1100];
    snprintf(p, sizeof p, "%s" SEP "%s", game_dir, name);
    if (!exists(p) && !is_link(p)) return true;
    if (is_link(p)) {
        fprintf(stderr, "[paths] refusing to delete %s (a link)\n", p);
        return false;
    }
    return is_dir(p) ? plat_remove_tree(p) : remove(p) == 0;  // (plat_remove_tree doesn't follow links inside)
}

bool rt_is_link(const char *p) { return is_link(p); }

bool rt_remove_game_files(const char *game_dir) {
    if (!game_dir_ok(game_dir)) {
        fprintf(stderr, "[paths] refusing to delete game files in %s (not <data root>/extracted)\n", game_dir);
        return false;
    }
    bool ok = true, in_use = !strcmp(game_dir, g_game_dir), place = is_place(game_dir);
    for (size_t i = 0; i < sizeof GAME_FILES / sizeof *GAME_FILES; i++) {
        // (the code in extracted/ belongs to the folder in use: kept when extracted/ is the one left behind)
        if (is_code_file(GAME_FILES[i]) && is_default_dir(game_dir) && !in_use) continue;
        ok &= rt_remove_game_file(game_dir, GAME_FILES[i]);
        if (is_code_file(GAME_FILES[i]) && place && in_use && is_dir(RT_GAME_DIR_DEFAULT))
            ok &= rt_remove_game_file(RT_GAME_DIR_DEFAULT, GAME_FILES[i]);
    }
    if (place && ok) {
        // The marker last, and only from a folder with nothing else left: what somebody put in there stays, ours still
        char m[1200];
        snprintf(m, sizeof m, "%s" SEP PLACE_MARKER, game_dir);
        remove(m);
        if (rmdir(game_dir) != 0) {
            FILE *f = fopen(m, "wb");
            if (f) fwrite(PLACE_TEXT, 1, sizeof PLACE_TEXT - 1, f), fclose(f);
        }
        if (in_use) rmdir(RT_GAME_DIR_DEFAULT);
        return ok;
    }
    rmdir(game_dir);  // only if empty: anything else in there stays
    return ok;
}

// The player's own start screen picture (runtime/ui/splash.mm): splash.jpg / splash.jpeg / splash.png in the data root
// (next to the exe; a source checkout's root). Never shipped and never tracked (.gitignore): whatever the player puts
// there, for themselves.
bool rt_user_splash(char *out, size_t n) {
    static const char *const names[] = {"splash.jpg", "splash.jpeg", "splash.png"};
    char p[1100];
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        snprintf(p, sizeof p, "%s" SEP "%s", g_root, names[i]);
        if (exists(p)) return (size_t)snprintf(out, n, "%s", p) < n;
    }
    return false;
}

// Window / Dock icon: icon.png shipped next to the exe or in the .app (none for a plain source build).
void rt_window_icon(SDL_Window *w) {
    char p[1100];
    if (!rt_resource("icon.png", NULL, p, sizeof p)) return;
    int iw, ih;
    unsigned char *px = rt_image_rgba(p, &iw, &ih);  // (not SDL_LoadPNG: that is SDL 3.4, the distributions ship 3.2)
    if (!px) return;
    SDL_Surface *s = SDL_CreateSurfaceFrom(iw, ih, SDL_PIXELFORMAT_RGBA32, px, iw * 4);
    if (s) SDL_SetWindowIcon(w, s), SDL_DestroySurface(s);
    rt_image_free(px);
}
