// The game's commands of the control endpoint (runtime/control.h, docs/CONTROL.md): the player safe ones (state, pos,
// camera, version, report) and the developer ones (time, shot, goto). Add a command here by writing a handler and putting it in the table at the bottom.
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "control.h"
#include "benchmark.h"
#include "game_flags.h"
#include "control_cells.h"
#include "control_places.h"
#include "discord_rpc.h"
#include "game_place.h"
#include "language.h"
#include "perfmon.h"
#include "rt.h"
#include "game_sites.h"
#include "blood_moon.h"

uint64_t renderer_present_count(void);  // presented frames (the backend)
bool control_camera_view(float view[12]);  // the world camera's view matrix (the backend; false: none)
bool control_shot_now(const char *path);  // the image of the frame being presented -> PNG (the backend; false: can't)
void test_warp_set_hour(float hour);  // runtime/services/test_warp.c
void test_warp_hold_hour(float hour);
float test_warp_hour(bool *held);

// ---- fps over the last second, kept every frame
#define FPS_WINDOW_NS 1000000000ull
static uint64_t win_start_ns, win_start_frame;
static double fps_now = -1;
static uint64_t boot_ns;

void control_prof_frame(uint64_t frame);  // runtime/control_prof.c
void control_tp_frame(uint64_t frame);    // runtime/control_tp.c

void control_game_frame(uint64_t frame) {
    if (control_enabled()) {  // (the profiler and teleport are developer mode only)
        control_prof_frame(frame);
        control_tp_frame(frame);
    }
    uint64_t now = plat_now_ns();
    if (!boot_ns) boot_ns = now;
    if (!win_start_ns) { win_start_ns = now; win_start_frame = frame; return; }
    if (now - win_start_ns >= FPS_WINDOW_NS) {
        fps_now = (double)(frame - win_start_frame) * 1e9 / (double)(now - win_start_ns);
        win_start_ns = now;
        win_start_frame = frame;
    }
}

// ---- state: frame number, uptime, fps over the last second, hour of day, whether a game menu or the F1 menu is up
static void cmd_state(int argc, char **argv, ControlReply *r) {
    (void)argc; (void)argv;
    control_field_int(r, "frame", (int64_t)renderer_present_count());
    control_field_num(r, "uptime_s", boot_ns ? (double)(plat_now_ns() - boot_ns) / 1e9 : 0);
    if (fps_now >= 0) control_field_num(r, "fps", fps_now);
    bool held = false;
    float hour = test_warp_hour(&held);
    if (hour >= 0) control_field_num(r, "hour", hour);  // (left out before the world exists)
    control_field_bool(r, "hour_held", held);
    extern bool framepace_menu_ui(void), menu_is_open(void);
    control_field_bool(r, "game_menu", framepace_menu_ui());  // (the pause menu, the map, the inventory: a game menu is up)
    control_field_bool(r, "overlay_menu", menu_is_open());     // (Savage Wind's F1 menu)
}

// ---- time [freeze | unfreeze | set <0-24> | <0-24>]: with no argument just the hour; a bare number is the same as set
static void cmd_time(int argc, char **argv, ControlReply *r) {
    static const char *usage = "Usage: time [freeze | unfreeze | set <0-24> | <0-24>]";
    bool set = argc == 3 && !strcmp(argv[1], "set");
    if (argc > 3 || (argc == 3 && !set)) { control_fail(r, "%s", usage); return; }
    if (argc == 2 && (!strcmp(argv[1], "unfreeze") || !strcmp(argv[1], "free"))) {
        test_warp_hold_hour(-1);
    } else if (argc == 2 && !strcmp(argv[1], "freeze")) {
        float hour = test_warp_hour(NULL);
        if (hour < 0) { control_fail(r, "No world loaded"); return; }
        test_warp_hold_hour(hour);
    } else if (argc >= 2) {
        const char *arg = argv[argc - 1];  // time <hour> or time set <hour>
        char *end;
        errno = 0;
        double h = strtod(arg, &end);
        if (set && !*arg) { control_fail(r, "%s", usage); return; }
        if (end == arg || *end || errno || !(h >= 0 && h <= 24)) {  // (also rejects nan)
            control_fail(r, "%s", usage);
            return;
        }
        test_warp_set_hour((float)h);
    }
    bool held = false;
    float hour = test_warp_hour(&held);
    if (hour >= 0) control_field_num(r, "hour", hour);
    control_field_bool(r, "hour_held", held);
}

// ---- bloodmoon: the game's own blood moon (runtime/blood_moon.c), as Cheats > Blood moon now. It waits for the console
// and any menu to close, then the game plays its cutscene and brings back the monsters and materials.
static void cmd_bloodmoon(int argc, char **argv, ControlReply *r) {
    (void)argv;
    if (argc != 1) { control_fail(r, "Usage: bloodmoon"); return; }
    if (!blood_moon_request()) { control_fail(r, "A blood moon can only start in the open world"); return; }
    control_field_bool(r, "pending", true);
}

// ---- pos: Link's position (x y z) and stamina (uking::act::PlayerInfo +0x88 / +0xa4, as the clock probe in framepace.c reads them)
static uint64_t player_info(void) { return g_site.player_info ? *(uint64_t *)(uintptr_t)g_site.player_info : 0; }

bool control_camera_angles(double *yaw, double *pitch);

// The line `pos` puts on the clipboard and `goto` reads back, so a place travels through an issue:
//   swr:1 x=-1234.56 y=250.00 z=789.01 yaw=90.0 pitch=-10.0 hour=18.50
// (yaw and pitch work in any AA mode; the hour needs the world). x y z are Link's position.
static void place_string(char *buf, size_t n, const float p[3]) {
    int len = snprintf(buf, n, "swr:1 x=%.2f y=%.2f z=%.2f", p[0], p[1], p[2]);
    double yaw, pitch;
    if (len > 0 && (size_t)len < n && control_camera_angles(&yaw, &pitch)) len += snprintf(buf + len, n - (size_t)len, " yaw=%.1f pitch=%.1f", yaw, pitch);
    float hour = test_warp_hour(NULL);
    if (len > 0 && (size_t)len < n && hour >= 0) snprintf(buf + len, n - (size_t)len, " hour=%.2f", hour);
}

// Link's position, false before there is a Link in the world: no object yet, or one that still reads 0 0 0 (the title
// screen has the object but not a place; nobody stands at exactly 0 0 0).
static bool link_position(float p[3]) {
    uint64_t pinfo = player_info();
    if (!pinfo) return false;
    p[0] = *(float *)(uintptr_t)(pinfo + 0x88); p[1] = *(float *)(uintptr_t)(pinfo + 0x8c); p[2] = *(float *)(uintptr_t)(pinfo + 0x90);
    return p[0] != 0 || p[1] != 0 || p[2] != 0;
}

// The place in savagewind.log: the `pos` line every PLACE_LOG_NS while Link moves (no line while he stands still: the
// last one still says where), so a report's log says where its bug happened and `goto` takes the line back.
// SAVAGEWIND_PLACE_LOG=0: no lines.
#define PLACE_LOG_NS 30000000000ull
#define PRESENCE_NS 5000000000ull
// The text's language: SAVAGEWIND_DISCORD_LANG (en, es, or a game language's folder), or the game's. Discord doesn't tell
// its own to a local program.
static const char *presence_language(void) {
    const char *lang = getenv("SAVAGEWIND_DISCORD_LANG"), *code = language_text_code();
    if (lang && *lang) return lang;
    for (int i = 1; i < g_ntext_languages; i++)
        if (!strcmp(code, g_text_languages[i].code)) return g_text_languages[i].folder;
    return "USen";
}

static void presence_frame(void) {
    static uint64_t last_ns;
    uint64_t now = plat_now_ns();
    if (last_ns && now - last_ns < PRESENCE_NS) return;
    last_ns = now;
    game_place_set_language(presence_language());  // (each time: the options can change the game's language while it runs)
    float p[3] = {0};
    bool has_link = link_position(p);
    char details[128], state[128];
    if (game_place_text(p[0], p[2], has_link, details, sizeof details, state, sizeof state)) discord_rpc_set(details, state);
}

void control_place_frame(void) {
    presence_frame();
    static int on = -1;
    static uint64_t last_ns;
    static float last[3];
    if (on < 0) on = !getenv("SAVAGEWIND_PLACE_LOG") || atoi(getenv("SAVAGEWIND_PLACE_LOG")) != 0;
    if (!on) return;
    uint64_t now = plat_now_ns();
    if (last_ns && now - last_ns < PLACE_LOG_NS) return;
    float p[3];
    if (!link_position(p)) return;
    last_ns = now;
    float dx = p[0] - last[0], dy = p[1] - last[1], dz = p[2] - last[2];
    if (dx * dx + dy * dy + dz * dz < 1.0f) return;
    memcpy(last, p, sizeof last);
    char place[160];
    place_string(place, sizeof place, p);
    LOG("[place] %s\n", place);
}

static void cmd_pos(int argc, char **argv, ControlReply *r) {
    (void)argv;
    if (argc != 1) { control_fail(r, "Usage: pos"); return; }
    uint64_t pinfo = player_info();
    float p[3];
    if (!link_position(p)) { control_fail(r, "No world loaded"); return; }
    control_field_num(r, "x", p[0]);
    control_field_num(r, "y", p[1]);
    control_field_num(r, "z", p[2]);
    control_field_num(r, "stamina", *(float *)(uintptr_t)(pinfo + 0xa4));
    char a[32]; snprintf(a, sizeof a, "0x%llx", (unsigned long long)pinfo);
    control_field_str(r, "player_info", a);  // (the object, for finding pointer paths with mem read)
    char place[160];
    place_string(place, sizeof place, p);
    control_field_str(r, "place", place);
    control_text(r, "%s", place);
    control_copy(r, place);
}

// ---- camera: prefer the last finished frame's view matrix, then the game's stored orbit camera in any AA mode.
// view = [R | t]: a world point p is R*p + t in camera space; the rows of R are right, up and backwards in world space.
static bool camera_read(double eye[3], double fwd[3], double *yaw, double *pitch) {
    float v[12];
    if (!control_camera_view(v)) {
        double target[3];
        if (!control_cell_camera_angles(eye, target, yaw, pitch)) return false;
        double len = 0;
        for (int i = 0; i < 3; i++) { fwd[i] = target[i] - eye[i]; len += fwd[i] * fwd[i]; }
        len = sqrt(len);
        for (int i = 0; i < 3; i++) fwd[i] /= len;
        return true;
    }
    for (int i = 0; i < 3; i++) fwd[i] = -v[8 + i];
    for (int i = 0; i < 3; i++) eye[i] = -(v[0 + i] * v[3] + v[4 + i] * v[7] + v[8 + i] * v[11]);
    const double deg = 57.29577951308232;
    *yaw = atan2(fwd[0], fwd[2]) * deg;
    *pitch = asin(fwd[1] < -1 ? -1 : fwd[1] > 1 ? 1 : fwd[1]) * deg;
    return true;
}

static void cmd_camera(int argc, char **argv, ControlReply *r) {
    (void)argv;
    if (argc != 1) { control_fail(r, "Usage: camera"); return; }
    double eye[3], fwd[3], yaw, pitch;
    if (!camera_read(eye, fwd, &yaw, &pitch)) { control_fail(r, "No world loaded"); return; }
    control_field_num(r, "x", eye[0]); control_field_num(r, "y", eye[1]); control_field_num(r, "z", eye[2]);
    control_field_num(r, "dx", fwd[0]); control_field_num(r, "dy", fwd[1]); control_field_num(r, "dz", fwd[2]);
    control_field_num(r, "yaw", yaw);
    control_field_num(r, "pitch", pitch);
}

// ---- gameopt <id> [value]: one of the game's own options (runtime/game_flags.h GOPT_*), read or set as the F1
// menu's Gameplay page does: in the game's memory and in option.sav
static void cmd_gameopt(int argc, char **argv, ControlReply *r) {
    if (argc != 2 && argc != 3) { control_fail(r, "Usage: gameopt <id 0-9> [value]"); return; }
    int id = atoi(argv[1]);
    if (id < 0 || id >= GOPT_COUNT) { control_fail(r, "No such option"); return; }
    if (argc == 3) game_opt_set(id, atoi(argv[2]));
    control_field_int(r, "value", game_opt_get(id));
    control_field_bool(r, "live", game_opt_live(id));
}

// The camera's eye (world position) and its yaw and pitch, as control_camera_angles; false with no world.
bool control_camera_eye(double eye[3], double *yaw, double *pitch) {
    double fwd[3];
    return camera_read(eye, fwd, yaw, pitch);
}

// yaw and pitch in degrees (yaw 0 looks along +z and 90 along +x, pitch positive looks up); false when neither source exists.
bool control_camera_angles(double *yaw, double *pitch) {
    double eye[3], fwd[3];
    return camera_read(eye, fwd, yaw, pitch);
}

// ---- shot <file>: a PNG of the frame being presented (written before the reply)
// Only a .png inside the game's folder: a relative path without "..", so a command can neither write nor delete a
// file anywhere else.
static bool shot_path_ok(const char *p) {
    size_t n = strlen(p);
    if (n < 5 || n > 260 || strcmp(p + n - 4, ".png") || p[0] == '/' || p[0] == '\\' || strchr(p, ':')) return false;
    for (const char *q = p; *q; q++) {
        if ((unsigned char)*q < 0x20) return false;
        bool start = q == p || q[-1] == '/' || q[-1] == '\\';
        if (start && q[0] == '.' && q[1] == '.' && (!q[2] || q[2] == '/' || q[2] == '\\')) return false;
    }
    return true;
}
static void cmd_shot(int argc, char **argv, ControlReply *r) {
    if (argc != 2) { control_fail(r, "Usage: shot <file>"); return; }
    if (!shot_path_ok(argv[1])) {
        control_fail(r, "The file must be a .png in the game's folder (a relative path without \"..\")");
        return;
    }
    remove(argv[1]);  // (so a failed save can't pass for a new file)
    if (!control_shot_now(argv[1])) { control_fail(r, "No image available"); return; }
    struct stat st;
    if (stat(argv[1], &st) || st.st_size <= 0) { control_fail(r, "Cannot write \"%s\"", argv[1]); return; }
    control_field_str(r, "path", argv[1]);
    control_field_int(r, "bytes", (int64_t)st.st_size);
    control_field_int(r, "frame", (int64_t)renderer_present_count());
}

// ---- version / report: what to paste into an issue
static const char *os_name(void) {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "Linux";
#endif
}
static const char *arch_name(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return "x86-64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "unknown";
#endif
}
const char *rt_version(void);  // runtime/ui/launcher.mm

static void cmd_version(int argc, char **argv, ControlReply *r) {
    (void)argv;
    if (argc != 1) { control_fail(r, "Usage: version"); return; }
    control_field_str(r, "version", rt_version());
    control_field_str(r, "os", os_name());
    control_field_str(r, "arch", arch_name());
    control_text(r, "Savage Wind %s (%s %s)", rt_version(), os_name(), arch_name());
}

// report: one block for an issue (also copied): version, machine, the place, how it runs, every setting.
static void cmd_report(int argc, char **argv, ControlReply *r) {
    (void)argv;
    if (argc != 1) { control_fail(r, "Usage: report"); return; }
    char block[4096];
    size_t n = 0;
#define ADD(...) do { if (n < sizeof block) { int w = snprintf(block + n, sizeof block - n, __VA_ARGS__); if (w > 0) n += (size_t)w < sizeof block - n ? (size_t)w : sizeof block - n - 1; } } while (0)
    ADD("Savage Wind %s (%s %s)\n", rt_version(), os_name(), arch_name());
    PerfStats ps;
    perfmon_snapshot(&ps);
    if (ps.gpu_name[0] || ps.cpu_name[0]) ADD("GPU: %s | CPU: %s\n", ps.gpu_name[0] ? ps.gpu_name : "unknown", ps.cpu_name[0] ? ps.cpu_name : "unknown");
    if (ps.ram_total_mb > 0) ADD("RAM: %.0f of %.0f MB used", ps.ram_used_mb, ps.ram_total_mb);
    if (ps.vram_total_mb > 0) ADD(" | VRAM: %.0f of %.0f MB used", ps.vram_used_mb, ps.vram_total_mb);
    if (ps.ram_total_mb > 0 || ps.vram_total_mb > 0) ADD("\n");
    if (ps.fps > 0) ADD("Frame rate: %.1f fps (average %.1f ms, worst %.1f ms)\n", ps.fps, ps.frame_ms_avg, ps.frame_ms_max);
    float p[3];
    if (link_position(p)) {
        char place[160];
        place_string(place, sizeof place, p);
        ADD("Place: %s\n", place);
        control_field_str(r, "place", place);
    } else ADD("Place: not in the world yet\n");
    ControlConsoleResult g;
    control_exec_line("get", false, &g);
    if (!g.failed && g.text) {
        ADD("Settings:");
        for (const char *c = g.text; *c;) {
            const char *eol = strchr(c, '\n');
            size_t len = eol ? (size_t)(eol - c) : strlen(c);
            char item[128];
            if (len >= sizeof item) len = sizeof item - 1;
            memcpy(item, c, len); item[len] = 0;
            char *sep = strstr(item, ": ");
            if (sep) { sep[0] = '='; memmove(sep + 1, sep + 2, strlen(sep + 2) + 1); }
            ADD(" %s", item);
            c += len + (eol ? 1 : 0);
            if (!eol) break;
        }
        ADD("\n");
    }
    control_console_free(&g);
#undef ADD
    while (n && block[n - 1] == '\n') block[--n] = 0;
    control_field_str(r, "report", block);
    control_text(r, "%s", block);
    control_copy(r, block);
}

// ---- goto <x> <y> <z> | goto <swr:1 line> | goto <named place>: back to a place `pos` or `report` gave, or to a shrine, Korok,
// tower, stable, village ... by number or name (developer mode)
void control_tp_run(int argc, char **argv, ControlReply *r);  // runtime/control_tp.c: the teleport command
static bool parse_number(const char *s, double *out) {
    char *end;
    errno = 0;
    double v = strtod(s, &end);
    if (end == s || *end || errno || !isfinite(v)) return false;
    *out = v;
    return true;
}
bool control_look_start(bool use_yaw, double yaw, bool use_pitch, double pitch, int settle);  // runtime/control_input.c
void control_tp_then_look(bool use_yaw, double yaw, bool use_pitch, double pitch);           // runtime/control_tp.c
// Split the arguments at spaces (a quoted line arrives as one argument). Returns how many words (at most max).
static int split_words(int argc, char **argv, char (*store)[64], char **words, int max) {
    int n = 0;
    for (int i = 1; i < argc; i++) {
        char copy[256];
        if (snprintf(copy, sizeof copy, "%s", argv[i]) >= (int)sizeof copy) return -1;
        for (char *a = strtok(copy, " \t"); a; a = strtok(NULL, " \t")) {
            if (n >= max || snprintf(store[n], 64, "%s", a) >= 64) return -1;
            words[n] = store[n];
            n++;
        }
    }
    return n;
}
// The first word says what the rest is: a number, a name=value pair or the swr:1 tag mean coordinates, a word means a place.
static bool goto_is_place(int nwords, char **words) {
    double d;
    return nwords > 0 && strcmp(words[0], "swr:1") && !strchr(words[0], '=') && !parse_number(words[0], &d);
}
// How far above a place's position Link arrives (he drops the last bit, it is not enough to hurt). A start position of the game
// is ground, so a small lift is enough (a stable floor can be 0.5 above it); marker positions are not, they get a larger one.
static double place_lift(const Place *p) { return p->ground ? 1.0 : p->kind == PLACE_KOROK ? 2.0 : 3.0; }
static void cmd_goto(int argc, char **argv, ControlReply *r) {
    double v[3];
    const Place *place = NULL;
    {
        char store[24][64], *words[24];
        int nwords = split_words(argc, argv, store, words, 24);
        if (nwords < 0) { control_fail(r, "goto: too many words"); return; }
        if (goto_is_place(nwords, words)) {
            float here[3];
            char why[400];
            place = place_find(nwords, words, link_position(here) ? here : NULL, why, sizeof why);
            if (!place) { control_fail(r, "%s", why); return; }
            v[0] = place->x; v[1] = place->y + place_lift(place); v[2] = place->z;
        }
    }
    double hour = -1, yaw = 0, pitch = 0;
    bool have_look[2] = {false, false};
    bool have[3] = {false, false, false};
    char usage[300];  // (named after the command used, goto or tp)
    snprintf(usage, sizeof usage, "%s: use %s <x> <y> <z>, a line from pos or report (swr:1 x=.. y=.. z=.. [hour=..]), "
             "or a place (shrine 5, korok H23, stable wetland, tower 2, hateno)", argv[0], argv[0]);
    int numbers = 0;
    if (place) have[0] = have[1] = have[2] = true;
    for (int i = 1; i < argc && !place; i++) {
        // A quoted line (swctl goto "swr:1 x=.. y=.. z=..") arrives as one argument, so split every argument at spaces.
        char word[256];
        if (snprintf(word, sizeof word, "%s", argv[i]) >= (int)sizeof word) { control_fail(r, "%s", usage); return; }
        for (char *a = strtok(word, " \t"); a; a = strtok(NULL, " \t")) {
            if (!strcmp(a, "swr:1")) continue;
            const char *eq = strchr(a, '=');
            if (eq) {
                double x;
                if (!parse_number(eq + 1, &x)) { control_fail(r, "Not a number: \"%s\"", a); return; }
                size_t k = (size_t)(eq - a);
                if (k == 1 && a[0] >= 'x' && a[0] <= 'z') { v[a[0] - 'x'] = x; have[a[0] - 'x'] = true; }
                else if (k == 4 && !strncmp(a, "hour", 4)) hour = x;
                else if (k == 3 && !strncmp(a, "yaw", 3)) { yaw = x; have_look[0] = true; }
                else if (k == 5 && !strncmp(a, "pitch", 5)) { pitch = x; have_look[1] = true; }
                // (anything else is ignored)
            } else if (numbers < 3 && parse_number(a, &v[numbers])) have[numbers++] = true;
            else { control_fail(r, "Cannot read \"%s\"", a); return; }
        }
    }
    if (!have[0] || !have[1] || !have[2]) { control_fail(r, "%s", usage); return; }
    if (hour > 24) { control_fail(r, "Hour must be from 0 to 24"); return; }
    uint64_t pinfo = player_info();
    if (!pinfo) { control_fail(r, "No world loaded"); return; }
    float cur[3] = {*(float *)(uintptr_t)(pinfo + 0x88), *(float *)(uintptr_t)(pinfo + 0x8c), *(float *)(uintptr_t)(pinfo + 0x90)};
    bool already = fabs(v[0] - cur[0]) < 0.05 && fabs(v[2] - cur[2]) < 0.05;  // (teleport refuses a move this small)
    if (!already) {
        char xs[40], ys[40], zs[40];
        snprintf(xs, sizeof xs, "%.4f", v[0]); snprintf(ys, sizeof ys, "%.4f", v[1]); snprintf(zs, sizeof zs, "%.4f", v[2]);
        char *tp[] = {(char *)"teleport", xs, ys, zs};
        control_tp_run(4, tp, r);  // (answers with the teleport's own fields: state, x, y, z, ...)
        if (control_reply_failed(r)) return;
    } else control_field_str(r, "state", "already_there");
    if (hour >= 0) test_warp_set_hour((float)hour);
    if (place) {
        control_field_str(r, "place", place->name);
        control_field_str(r, "kind", place_kind_name(place->kind));
        control_field_int(r, "number", place->number);
    }
    if (place) control_text(r, already ? "Already at %s" : "Going to %s", place->name);
    else control_text(r, already ? "Already there" : "Teleporting to %.2f %.2f %.2f", v[0], v[1], v[2]);
    if (hour >= 0) control_text(r, "Time set to %.2f", hour);
    if (have_look[0] || have_look[1]) {   // the camera turns once Link is there (look status shows when it holds)
        if (already ? control_look_start(have_look[0], yaw, have_look[1], pitch, 30) : (control_tp_then_look(have_look[0], yaw, have_look[1], pitch), true))
            control_text(r, "Camera yaw %.1f pitch %.1f", yaw, pitch);
        else
            control_text(r, "Camera not found");
    }
}

// ---- places [kind] [words]: what `goto` knows
#define PLACES_SHOWN 40
static void cmd_places(int argc, char **argv, ControlReply *r) {
    char store[24][64], *words[24];
    int nwords = split_words(argc, argv, store, words, 24);
    if (nwords < 0) { control_fail(r, "places: too many words"); return; }
    if (nwords == 0) {
        for (int k = 0; k < PLACE_KINDS; k++) control_text(r, "%-9s %4d", place_kind_name((PlaceKind)k), place_kind_count((PlaceKind)k));
        control_text(r, "places <kind> [words] lists them, goto <kind> <number or name> goes there");
        return;
    }
    int kind = place_kind_from_word(words[0]);
    const Place *shown[PLACES_SHOWN];
    int total = place_list(kind, nwords - (kind >= 0), words + (kind >= 0), shown, PLACES_SHOWN);
    control_field_int(r, "count", total);
    for (int i = 0; i < total && i < PLACES_SHOWN; i++) {
        const Place *p = shown[i];
        if (kind >= 0) control_text(r, "%4d  %s%s%s%s", p->number, p->name, *p->sub ? " (" : "", p->sub, *p->sub ? ")" : "");
        else control_text(r, "%-8s %4d  %s", place_kind_name(p->kind), p->number, p->name);
    }
    if (total > PLACES_SHOWN) control_text(r, "... %d more, add words to narrow it down", total - PLACES_SHOWN);
    if (!total) control_text(r, "Nothing found");
}

void control_settings_init(void);  // runtime/control_settings.c
void control_prof_init(void);      // runtime/control_prof.c
void control_input_init(void);     // runtime/control_input.c
void control_mem_init(void);       // runtime/control_mem.c
void control_tp_init(void);        // runtime/control_tp.c
void control_cells_init(void);     // runtime/control_cells.c
void control_fly_init(void);       // runtime/control_fly.c
void rupees_control_init(void);    // runtime/rupees.c (cheat)
void collectibles_control_init(void);  // runtime/collectibles.c (cheat)
void weather_control_init(void);   // runtime/weather.c (cheat)
void control_items_init(void);     // runtime/items.c
void benchopt_control_init(void);  // runtime/benchopt.c (opt, replay)

void control_game_init(void) {
    static const ControlCmd player[] = {
        {"state", "", "Frame number, uptime, fps and hour", cmd_state, CONTROL_PLAYER | CONTROL_READ},
        {"pos", "", "Show the position and copy it as a line for goto or an issue", cmd_pos, CONTROL_PLAYER | CONTROL_READ},
        {"camera", "", "Show the camera position and direction", cmd_camera, CONTROL_PLAYER | CONTROL_READ},
        {"gameopt", "<id> [value]", "Read or set one of the game's own options (game_flags.h)", cmd_gameopt, 0},
        {"version", "", "Show the game version and system", cmd_version, CONTROL_PLAYER | CONTROL_READ},
        {"report", "", "Build an issue report and copy it", cmd_report, CONTROL_PLAYER},
    };
    control_register(player, (int)(sizeof player / sizeof *player));
    control_settings_init();  // (get for everyone, set only in developer mode)
    bench_control_init();
    if (!control_enabled()) return;
    static const ControlCmd dev[] = {
        {"time", "[freeze | unfreeze | set <0-24> | <0-24>]", "Show or change the hour of the day", cmd_time, 0},
        {"shot", "<file>", "Save a screenshot as PNG", cmd_shot, 0},
        {"goto", "<x> <y> <z> | <swr:1 line> | <place>", "Go to coordinates, a place from pos or report, or a shrine, Korok, tower, stable, village by number or name", cmd_goto, 0},
        {"places", "[<kind>] [words]", "List the places goto knows (shrine, tower, stable, village, landmark, korok)", cmd_places, 0},
        {"tp", "<x> <y> <z> | <swr:1 line> | <place>", "Same as goto", cmd_goto, 0},
        {"bloodmoon", "", "The game's own blood moon: its cutscene, and the monsters and materials back", cmd_bloodmoon, 0},
    };
    control_register(dev, (int)(sizeof dev / sizeof *dev));
    control_prof_init();
    benchopt_control_init();
    control_input_init();
    control_mem_init();
    control_cells_init();
    control_fly_init();
    control_items_init();
    control_tp_init();
    rupees_control_init();
    collectibles_control_init();
    weather_control_init();
}
