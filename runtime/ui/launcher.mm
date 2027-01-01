// Start screen, shown before the game boots, in two modes (runtime/main.c picks):
// - setup: a plain start whose game files aren't set up yet (or whose game code was built for another version of
//   Savage Wind). Only the game files page: nothing of the game ships with Savage Wind, so the user picks the folder
//   with their own extracted game files (exefs/ and romfs/), we check the main module is an NSO of a supported version,
//   copy the files, build the game's data image and recompile the game code - then the game starts.
// - configuration ("Savage Wind Configuration", --config): PLAY, SETTINGS, GAME FILES (set up, set up again,
//   delete), QUIT, the game-files status at the lower left.
// Once the game files are ready a plain start goes straight into the game. Skipped with --play,
// SAVAGEWIND_NO_LAUNCHER=1, or any scripted test run (SAVAGEWIND_INPUT): tests boot straight in. Quit to Start Screen
// in game comes back here, to the configuration screen, without leaving the process (runtime/main.c reboots the game).
// The background: runtime/ui/splash.mm.
#ifdef __APPLE__
#import <AppKit/NSEvent.h>
#endif
#ifdef SW_METAL
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <atomic>

#include "i18n.h"
#include "launch_flags_ui.h"
#include "file_size_cache.h"
#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "saves_tab.h"
#include "splash.h"
#include "ui_theme.h"
#include "mods.h"
#ifdef SW_METAL
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
#endif
#include "imgui_impl_sdl3.h"
#include "../sheikah_cursor.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <zlib.h>
#include "nup.h"
#include "platform.h"
#include "paths.h"
#include "gamebuild.h"
#include "gamelib.h"
// (runtime/gamelib.c; declared here, not in gamelib.h, which is part of the game code library's id)
// True when game_dir's library has this build's id but its file can't be loaded: cut short or overwritten (an
// interrupted build, a disk or a security program; #1084: error 193 at Play). gamelib_present is false for it.
extern "C" bool gamelib_damaged(const char *game_dir);
#include "game_versions.h"
#include "dlc_check.h"
#include "game_file_check.h"
#include "dlss_fetch.h"
#include "xess_fetch.h"
#include "cli.h"
#include "gamefs.h"
#include "nup_mount.h"
#include "nup_convert.h"
#include "services/save_convert.h"
#include "services/save_profiles.h"
#include "romfs_build.h"
#include "copy_update.h"
#include "problem_report.h"
#include "post_update.h"
#include "steam_shortcuts.h"
#include "settings.h"
#include "control.h"
#include "color_grade.h"
#include "pc_cursor.h"
#include "input_bind.h"
#include "window_size.h"
#ifndef SW_METAL
#include "nvn/precompile.h"
#endif
void controls_bindings_draw(float scale);  // ui/controls_ui.mm
void ui_window_init(void);
bool ui_window_init_cli(void);
void vk_cache_path(char *out, size_t n, const char *name);
SDL_Window *ui_window(void);
#ifdef SW_METAL
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void ui_window_init_hidden(void);
void ui_window_show(void);
void ui_window_show_before_picture(void);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
void rec_drain(void);  // (runtime/nvn/vulkan/record.c)
void rec_queue_lock(void);
void rec_queue_unlock(void);
#endif
}
#ifdef SW_METAL
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// (test) BGRA texture -> PNG (the game renderer's saver isn't up yet before the game boots)
static void save_png(id<MTLTexture> tex, const char *path) {
    size_t w = tex.width, h = tex.height;
    std::vector<uint8_t> px(w * h * 4);
    [tex getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {  // (NULL when the file can't be created, e.g. its folder isn't there: CFRelease(NULL) traps)
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    } else fprintf(stderr, "[launcher] can't write %s\n", path);
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

// The version this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read it).
#define SAVAGEWIND_VERSION "0.7.3-beta.1"
// A nightly build (Makefile NIGHTLY, .github/workflows/nightly.yml): this version plus the build's UTC time,
// "0.7.0-beta.1-nightly.202611281530". Everything that names this build uses SW_VERSION.
#ifdef SW_NIGHTLY
#define SW_VERSION SAVAGEWIND_VERSION "-nightly." SW_NIGHTLY
#else
#define SW_VERSION SAVAGEWIND_VERSION
#endif
extern "C" const char *rt_version(void) { return SW_VERSION; }  // (the title screen's version line: fs.c)

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs
static FileSizeCache g_file_size;

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// The main module's NSO header: "NSO0" magic, build id (the first 8 of its 32 bytes, as hex) at 0x40. false: not an NSO.
static bool nso_build_id(const std::string &main_path, std::string *hex) {
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return false;
    uint8_t h[0x48] = {0};
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n != sizeof h || memcmp(h, "NSO0", 4)) return false;
    if (hex) {
        char b[17];
        for (int i = 0; i < 8; i++) snprintf(b + 2 * i, 3, "%02x", h[0x40 + i]);
        *hex = b;
    }
    return true;
}

// The game versions this build sets up (runtime/game_versions.h), told by the main module's build id (its first 8
// bytes; tools/sw_probe.py prints it). A known version that isn't supported yet is refused with its own message. The
// RomFS that goes with it is checked before the setup copies anything: its System/Version.txt, and how many files it
// has with the update applied over the base game and their sizes added up (check_romfs).
struct GameVersion {
    const char *name, *id;
    bool supported;
    unsigned romfs_files;            // (0: not counted)
    unsigned long long romfs_bytes;  // (0: not counted)
};
static const GameVersion VERSIONS[] = {
#define GAME_VERSION_ENTRY(v, id, ok, files, bytes) {v, id, ok, files, bytes},
    GAME_VERSIONS(GAME_VERSION_ENTRY)
#undef GAME_VERSION_ENTRY
};
static const GameVersion *main_version(const std::string &id) {
    for (const GameVersion &v : VERSIONS)
        if (*v.id && id == v.id) return &v;
    return nullptr;
}
static bool supported_main(const std::string &id) {
    const GameVersion *v = main_version(id);
    return v && v->supported;
}

// The texts that name versions have a %s: NOT_SUPPORTED_YET's is the game files' version, the others' the supported
// ones ("1.8.2", "1.8.2 / 1.9.0"). trv: tr with that filled in.
static const char *const NOT_SUPPORTED = "Game files aren't version %s";
static const char *const NOT_SUPPORTED_YET = "Version %s isn't supported yet";
static std::string g_files_version;  // (a known version not supported yet: the game files')
static std::string supported_versions() {
    std::string s;
    for (const GameVersion &v : VERSIONS)
        if (v.supported) s += (s.empty() ? "" : " / ") + std::string(v.name);
    return s;
}
static std::string trv(const std::string &key) {
    std::string s = tr(key.c_str()), arg = key == NOT_SUPPORTED_YET ? g_files_version : supported_versions();
    for (size_t at = s.find("%s"); at != std::string::npos; at = s.find("%s", at + arg.size())) s.replace(at, 2, arg);
    return s;
}

// Files under dir; the count stops at `enough` (a whole RomFS has tens of thousands: no need to walk them all)
static unsigned count_files(const std::string &dir, unsigned enough, unsigned n = 0) {
    struct Count { const std::string &dir; unsigned enough, n; } c = {dir, enough, n};
    gf_list(dir.c_str(), [](void *ctx, const char *name, bool folder, uint64_t) {
        Count *k = (Count *)ctx;
        if (k->n >= k->enough) return false;
        if (folder) k->n = count_files(k->dir + "/" + name, k->enough, k->n);
        else k->n++;
        return true;
    }, &c);
    return c.n;
}

// Files under dir and their sizes added up, added to *files and *bytes
static void tally_files(const std::string &dir, unsigned *files, unsigned long long *bytes) {
    struct Tally { const std::string &dir; unsigned *files; unsigned long long *bytes; } t = {dir, files, bytes};
    gf_list(dir.c_str(), [](void *ctx, const char *name, bool folder, uint64_t size) {
        Tally *k = (Tally *)ctx;
        if (folder) tally_files(k->dir + "/" + name, k->files, k->bytes);
        else ++*k->files, *k->bytes += (unsigned long long)size;
        return true;
    }, &t);
}

// The cutscene videos: all 30 in Movie/. A RomFS without that folder (left out when it was extracted, or lost copying
// it) passed the file count, 30 short of ~41,000, and the game crashed at the first pre-rendered cutscene, the Great
// Plateau Tower's (#292): such files are incomplete, before the setup copies them and before a start plays them.
static const unsigned MOVIE_FILES = 30;
static bool movies_complete(const std::string &romfs) { return count_files(romfs + "/Movie", MOVIE_FILES) >= MOVIE_FILES; }

// The RomFS of version v, update applied? "" = yes, else what was found, said to the player (in the menu language).
// A common mistake used to pass this far and the game then failed with no explanation: the update's ExeFS with the
// cartridge's RomFS, which says its own older version, or with the update's RomFS alone, which has far fewer files.
// (sums false: the files' total size is left to copy_source_intact, which names the files that are wrong)
static std::string check_romfs(const std::string &romfs, const GameVersion &v, bool sums = true) {
    char found[64] = "";
    if (GfFile *f = gf_open((romfs + "/System/Version.txt").c_str())) {
        int64_t got = gf_pread(f, found, sizeof found - 1, 0);
        size_t n = got > 0 ? (size_t)got : 0;
        gf_close(f);
        found[n] = 0;
        char *a = found, *b = found + n;  // (trimmed: a byte order mark, spaces, line ends)
        if (!strncmp(a, "\xEF\xBB\xBF", 3)) a += 3;
        while (a < b && isspace((unsigned char)*a)) a++;
        while (b > a && isspace((unsigned char)b[-1])) *--b = 0;
        memmove(found, a, strlen(a) + 1);
    }
    // Every file and every byte: an extraction a few files short, or with some cut short, is incomplete (#472), and the
    // game fails on the first of them it reads. More is fine (a RomFS with the DLC merged into it).
    unsigned files = 0;
    unsigned long long bytes = 0;
    if (!strcmp(found, v.name) && v.romfs_files) tally_files(romfs, &files, &bytes);  // (only for the right version)
    fprintf(stderr, "[launcher] romfs: version \"%s\", %u files, %llu bytes (%s wants \"%s\", %u, %llu)\n", found, files,
            bytes, v.id, v.name, v.romfs_files, v.romfs_bytes);
    char msg[400] = "";
    if (!*found) snprintf(msg, sizeof msg, "%s", tr("It has no System/Version.txt."));
    else if (strcmp(found, v.name)) {
        for (char *c = found; *c; c++)  // (shown as text: printable, and no % - trv fills those in)
            if ((unsigned char)*c < 0x20 || (unsigned char)*c > 0x7e || *c == '%') *c = '?';
        snprintf(msg, sizeof msg, tr("Its System/Version.txt says %s."), found);
    } else if (files < v.romfs_files)
        snprintf(msg, sizeof msg, tr("It has %u files; with the update applied it has %u."), files, v.romfs_files);
    else if (sums && bytes < v.romfs_bytes)
        snprintf(msg, sizeof msg, tr("Its files add up to %llu MB; with the update applied they are %llu MB."), bytes >> 20,
                 v.romfs_bytes >> 20);
    return msg;
}

// The copied game files alone ("" = there), without the game code built from them.
static const char *const PLACE_MISSING = "The game files' folder can't be found";
static const char *const NUP_GONE = "The NUP file isn't where it was";
static const char *const NUP_OTHER = "The NUP file has changed";
static const char *const NUP_BAD = "The NUP file is damaged";
static std::string check_copied_files(const std::string &root) {
    if (rt_game_place_missing(root.c_str())) return PLACE_MISSING;  // (a disk that isn't connected: not "no game files")
    if (!file_exists(root + "/exefs/main")) return "No game files";
    std::string id;
    if (!nso_build_id(root + "/exefs/main", &id)) return "Game files unreadable (exefs/main is not an NSO)";
    if (!supported_main(id)) {
        const GameVersion *v = main_version(id);
        if (v) g_files_version = v->name;
        return v ? NOT_SUPPORTED_YET : NOT_SUPPORTED;
    }
    switch (nup_mount(root.c_str())) {  // (the rest may be in the player's .nup)
    case NUP_MOUNT_MISSING: return NUP_GONE;
    case NUP_MOUNT_CHANGED: return NUP_OTHER;
    case NUP_MOUNT_BAD: return NUP_BAD;
    default: break;
    }
    if (!gf_is_dir((root + "/romfs").c_str())) return "Game data missing";
    if (!movies_complete(root + "/romfs")) return "Game files incomplete";
    return "";
}

// An older version's data image: the game reads the romfs/ folder itself now (runtime/romfs_image.h), 15 GB back
static void remove_old_image(const std::string &root) {
    if (file_exists(root + "/romfs.bin") && check_copied_files(root).empty() &&
        rt_remove_game_file(root.c_str(), "romfs.bin"))
        fprintf(stderr, "[launcher] removed the old game data image (romfs.bin)\n");
}

// A RomFS with the DLC merged into it (#188, #242, #1070): some guides copy the DLC's RomFS over the game's. The game
// then finds the DLC's versions of the main map and the events where it expects its own, with no DLC unlocked: the
// Divine Beasts' loading screens never end. Savage Wind doesn't build the game code from such a copy and says why.
static const char *const DLC_MERGED = "The DLC is merged into romfs";

// "" = ready to play, else what is wrong
static std::string check_game_files(const std::string &root) {
    std::string why = check_copied_files(root);
    if (why.empty() && rt_romfs_dlc_merged((root + "/romfs").c_str())) return DLC_MERGED;
    if (why.empty() && !gamelib_present(root.c_str())) {  // (a library with another id: an update of Savage Wind, or
        if (!file_exists(root + "/" GAMELIB_NAME)) return "Game code not built yet";  // a PC with another kind of CPU)
        if (gamelib_damaged(root.c_str())) return "Game code damaged";  // (#1084: error 193 at Play)
        return gamelib_other_cpu(root.c_str()) ? "Game code built for another CPU" : "Game code built for another version";
    }
    return why;
}

// (runtime/main.c) a plain start goes straight into the game when this is true
extern "C" bool launcher_game_ready(const char *root) {
    remove_old_image(root);
    return check_game_files(root).empty();
}

#ifdef __APPLE__
// (runtime/main.c) macOS: Option held while the app opens asks for the configuration screen - what "Savage Wind
// Configuration.exe" is on Windows and the desktop entry's action on Linux. The Mac way (as Photos or Steam ask for
// their library with it), and no second app to install.
extern "C" bool launcher_config_key_held(void) { return (NSEvent.modifierFlags & NSEventModifierFlagOption) != 0; }
#endif

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/. They're copied into the data root (APFS
// clones / hard links where the file system allows); the game reads romfs/ in place (runtime/romfs_image.h).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_dest;          // the place picked for the copy: the folder it becomes (runtime/paths.h); "": as it is
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown
static bool g_confirm_setup;        // game-files page: "Set up game files again?" shown (#1079)

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    if (failed) fprintf(stderr, "[launcher] FAILED: %s | %s\n", s.c_str(), hint.c_str());
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// (check_game_files' DLC_MERGED: what to do about it)
static void set_dlc_merged_failure(void) {
    set_job("The game files are set up wrong", true,
            "The DLC is merged into the game's romfs folder, so Savage Wind doesn't build the game code from it: with "
            "the DLC merged, the Divine Beasts' loading screens never end and the DLC isn't unlocked. Extract the base "
            "game + update RomFS and the two DLC into separate folders, then choose Set up game files with them.");
}

// (the place the player chose for the game files: a disk that isn't connected, usually)
static std::string plain_text(std::string t) {  // (a path shown as text: trv fills % in)
    for (char &c : t) if (c == '%' || (unsigned char)c < 0x20) c = '?';
    return t;
}
static void set_place_missing_failure(void) {
    set_job(PLACE_MISSING, true, plain_text(g_root) + "\n\n" +
            tr("If they are on a disk that isn't connected, connect it and start Savage Wind again. To set them up "
               "somewhere else, choose the folder with your copy of the game and another place for the game files."));
}

// (the .nup the game is played from: runtime/nup_mount.h)
static void set_nup_status_failure(const std::string &st) {
    set_job(st, true, plain_text(nup_mount_path()) + "\n\n" + tr(st == NUP_GONE
        ? "Savage Wind plays the game straight from that file. If it is on a disk that isn't connected, connect it and start "
          "Savage Wind again. If you moved or renamed it, choose it again and set up: it takes a moment, nothing is built again."
        : st == NUP_OTHER
        ? "Another file has taken its place, and Savage Wind plays only from the one it checked. Choose the NUP file to use and "
          "set up the game files again."
        : "It can't be read whole: a copy of it that didn't finish, or a disk with errors. Copy it again, or make "
          "it again from your own dump."));
}

// Setup failures: a short headline and what to do next (also SAVAGEWIND_LAUNCHER_SHOT=<f>:fail<1-9>, screenshots)
enum {
    FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_NOT_SUPPORTED,
    FAIL_NOT_YET, FAIL_ROMFS
};
static void set_romfs_failure(const GameVersion &v, const std::string &found);
static void set_failure(int k) {
    static const char *const head[] = {"", "No game files found in that folder", "Those files can't be used",
                                       "Setup didn't finish", "The game's main module can't be read", "Game files incomplete",
                                       "The game code didn't build", "Not version %s", NOT_SUPPORTED_YET};
    static const char *const hint[] = {
        "",
        "Choose the folder that holds the extracted game files (exefs and romfs).",
        "Choose the folder that holds the extracted game files (exefs and romfs), not a game package.",
        "Make sure there's enough free space for a copy of the game files and try again.",
        "exefs/main must be the decrypted, extracted main module (an NSO file).",
        "Some files are missing. Choose the folder again; if it happens again, extract the game again.",
        "Make sure there's enough free space and try again. The log has the details.",
        "Savage Wind needs the game updated to version %s: the %s ExeFS and the RomFS with the update merged "
        "in. Update the game on your console, extract it again and choose that folder.",
        "Savage Wind plays version %s for now. If you kept a copy of the game at that version, choose its folder."};
    if (k >= 1 && k <= 8) set_job(head[k], true, hint[k]);
    if (k == FAIL_ROMFS) {  // (screenshots: a cartridge's RomFS)
        char found[200];
        snprintf(found, sizeof found, tr("Its System/Version.txt says %s."), "1.0.0");
        set_romfs_failure(VERSIONS[0], found);
    }
}

// The chosen RomFS isn't the one for the ExeFS's version: what was found, and to extract it again with the update
// applied. (Already in the menu language: the version goes into the texts.)
static void set_romfs_failure(const GameVersion &v, const std::string &found) {
    char head[200], hint[700];
    snprintf(head, sizeof head, tr("The RomFS isn't version %s with the update applied"), v.name);
    snprintf(hint, sizeof hint, tr("Savage Wind needs the RomFS of version %s with the update applied over the base "
                                   "game. Extract the RomFS again that way and choose that folder."), v.name);
    set_job(head, true, found + " " + hint);
}

// A status that names the game files' version: its failure
static int version_failure(const std::string &st) {
    return st == NOT_SUPPORTED ? FAIL_NOT_SUPPORTED : st == NOT_SUPPORTED_YET ? FAIL_NOT_YET : 0;
}

// What keeps the game from starting, said on the game files page as a setup failure is (nothing when there are simply
// no game files yet: the page is the welcome then)
static void explain_status(const std::string &st) {
    if (st.empty() || st == "No game files") return;
    if (st == DLC_MERGED)
        set_dlc_merged_failure();
    else if (st == PLACE_MISSING)
        set_place_missing_failure();
    else if (st == NUP_GONE || st == NUP_OTHER || st == NUP_BAD)
        set_nup_status_failure(st);
    else if (st == "Game code built for another version")
        set_job("The game code was built for another version of Savage Wind", true,
                "Savage Wind was updated: choose Set up game files to build the game code again from your copy of the "
                "game. This takes a few minutes.");
    else if (st == "Game code built for another CPU")  // (runtime/gamelib.h: the game folder came from another PC)
        set_job("The game code was built for another kind of CPU", true,
                "This PC's CPU needs the game code built for it: choose Set up game files to build it again from your "
                "copy of the game. This takes a few minutes.");
    else if (st == "Game code not built yet")
        set_job("The game code isn't built yet", true,
                "Choose Set up game files to build it from your copy of the game. This takes a few minutes.");
    else if (st == "Game code damaged")  // (gamelib_damaged)
        set_job("The game code file is damaged", true,
                "It can't be loaded: its building was interrupted, or a security program changed it. Choose Set up "
                "game files to build it again from your copy of the game. This takes a few minutes.");
    else set_failure(st.find("NSO") != std::string::npos ? FAIL_VERSION
                     : version_failure(st) ? version_failure(st) : FAIL_MISSING);
}

// exefs: the folder with main and main.npdm; romfs: a folder named romfs, or one holding System/Version.txt (the
// game's data root: some tools name it after the game); dlc: the RomFS folders of downloadable content
// (System/AocVersion.txt and no Version.txt; dumps keep them next to the game's, and "dlc1" sorts before "main").
// Found in the picked folder or a few levels below it (extraction tools nest them).
static bool is_romfs_dir(const std::string &dir) {
    size_t sl = dir.find_last_of("/\\");
    std::string n = sl == std::string::npos ? dir : dir.substr(sl + 1);
    for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
    return n == "romfs" || file_exists(dir + "/System/Version.txt");
}
static bool is_dlc_romfs(const std::string &dir) {
    return file_exists(dir + "/System/AocVersion.txt") && !file_exists(dir + "/System/Version.txt");
}
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs,
                      std::vector<std::string> &dlc, std::vector<std::string> &nups, bool &unusable) {
    if (depth > 4) return;
    // (Savage Wind's own copy, kept beside the player's: theirs is the one to set up from)
    if (depth > 0 && dir.size() > strlen(RT_PLACE_NAME) &&
        !dir.compare(dir.size() - strlen(RT_PLACE_NAME), std::string::npos, RT_PLACE_NAME)) return;
    // (an ExeFS has only files: one holding a copy of the RomFS as well was taken for the RomFS, "exefs" sorting before
    // "romfs", and setup said the DLC was merged into the game's romfs folder while romfs/ was fine, #1594)
    if (file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) {
        // (a folder named romfs with the ExeFS's files in it too, beside the ExeFS found before it: the RomFS, #1767)
        size_t sl = dir.find_last_of("/\\");
        std::string n = sl == std::string::npos ? dir : dir.substr(sl + 1);
        for (auto &ch : n) ch = (char)tolower((unsigned char)ch);
        if (!exefs.empty() && romfs.empty() && n == "romfs" && file_exists(dir + "/System/Version.txt")) { romfs = dir; return; }
        if (exefs.empty()) exefs = dir;
        if (file_exists(dir + "/System/Version.txt"))
            fprintf(stderr, "[launcher] %s holds RomFS files as well (System/Version.txt): they are not the game's RomFS\n",
                    dir.c_str());
        return;
    }
    if (is_dlc_romfs(dir)) { dlc.push_back(dir); return; }            // (a DLC's own tree)
    if (romfs.empty() && is_romfs_dir(dir)) { romfs = dir; return; }  // (not searched further: the game's own tree)
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".nup") nups.push_back(dir + "/" + n);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") unusable = true;
        if (is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, dlc, nups, unusable);
}

// progress (the overlay's bar): the romfs copy (bytes)
static std::atomic<unsigned long long> g_done, g_total;
// The bar: copying is the first tenth, building the game code (runtime/gamebuild.c) the rest
static std::atomic<float> g_build_frac{-1};  // -1: not building
static bool g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static void setup_progress(uint64_t done, uint64_t) { g_done = done; }
static void build_progress(double f, const char *step) {
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float b = g_build_frac, f = b >= 0 ? (g_copy_skipped ? b : 0.1f + 0.9f * b) : t ? 0.1f * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Why the game code didn't build, from what the builder and the compiler said (runtime/gamebuild.c): what the player
// can do about it, with the reason itself under it for a bug report.
static bool said(const std::string &low, std::initializer_list<const char *> words) {
    for (const char *w : words)
        if (low.find(w) != std::string::npos) return true;
    return false;
}
// Windows' app control blocked one of our programs (#2000): the start screen's hint, and the error box when it is the game
// code's library at Play (platform/windows.c plat_fatal_notice).
extern "C" const char *launcher_app_control_text(void) {
    return tr("Smart App Control, part of Windows' security, only lets programs run that are signed or that "
              "Microsoft already knows. Savage Wind isn't signed, and its game code is built on each PC from your "
              "own copy of the game, so that can't be signed either. There is no list of exceptions: while it is "
              "on, Savage Wind can't run on this PC. Turning it off is your decision. It protects the whole PC, not "
              "only from this program, and older versions of Windows can't turn it back on without being installed "
              "again. On a work or school PC, the block can also come from its administrator.");
}

static void set_build_failure(const char *why) {
    std::string low = why, detail = why;
    for (auto &c : low) c = (char)tolower((unsigned char)c);
    for (auto &c : detail) if (c == '%' || (unsigned char)c < 0x20) c = ' ';  // (shown as text: trv fills % in)
    const char *head = "The game code didn't build";
    const char *hint;
    // (the builder's own libraries can be blocked too: then its log has Windows' text, or Python's number)
    if (said(low, {"windows app control", "application control policy", "winerror 4551"})) {
        set_job("Windows blocked Savage Wind", true, std::string(launcher_app_control_text()) + "\n\n" + tr("Details:") + " " + detail);
        return;
    }
    if (said(low, {"no space", "disk full", "nospaceleft", "not enough space", "enospc", "file system is full"}))
        head = "The disk is full", hint = "Building the game code ran out of disk space. Free at least 5 GB on this disk and choose Set up game files.";
    else if (said(low, {"out of memory", "outofmemory", "cannot allocate", "bad_alloc", "not enough memory", "memoryerror"}))
        head = "This PC ran out of memory", hint = "Building the game code needs a lot of RAM. Close your browser and other programs and choose Set up game files.";
    else if (said(low, {"missing from this copy", "didn't start"}))
        head = "A part of Savage Wind is missing", hint = "The compiler or the code generator (the zig and swgen folders) is missing or was blocked. An antivirus is the usual cause: add this folder as an exclusion, then get the release again.";
    else if (said(low, {"of different versions"}))
        head = "Savage Wind's files don't match", hint = "Some files in this folder are from another version. This usually happens when an update was extracted while Savage Wind was running. Close it, extract the whole release again over this folder, then choose Set up game files.";
    else if (said(low, {"access is denied", "accessdenied", "permission denied", "being used by another"}))
        head = "A file was blocked", hint = "Windows or an antivirus blocked a file while building. Add this folder as an exclusion in your antivirus and choose Set up game files.";
    else if (said(low, {"code modules can't be loaded"}))
        head = "The game files can't be read", hint = "exefs/ in your copy of the game looks damaged. Extract the game again (version %s) and choose that folder.";
    else
        hint = "Something unexpected stopped the build. Choose Set up game files to try again. If it happens again, report it with savagewind.log.";
    set_job(head, true, trv(hint) + "\n\n" + tr("Details:") + " " + detail);
}

// Building the game code takes room for the generated code, the objects and the compiler's caches
static bool room_for_build(void) {
    static const unsigned long long NEED = 5ull << 30;  // (measured: 1.5 GB at the peak, shaders included)
    std::error_code ec;
    std::filesystem::space_info si = std::filesystem::space(rt_data_root(), ec);
    if (const char *t = getenv("SAVAGEWIND_TEST_FREE_GB")) si.available = strtoull(t, NULL, 10) << 30;
    if (ec || si.available >= NEED) return true;
    char hint[400];
    snprintf(hint, sizeof hint, tr("Building the game code needs about %.0f GB free on this disk and there are %.1f GB. Free some space and choose Set up game files."),
             NEED / 1073741824.0, si.available / 1073741824.0);
    set_job("Not enough free disk space", true, hint);
    return false;
}

// The disk a path is on (the nearest folder of it that exists); false: unknown
static bool disk_of(std::string p, dev_t *dev) {
    for (struct stat st;;) {
        if (!stat(p.c_str(), &st)) { *dev = st.st_dev; return true; }
        size_t sl = p.find_last_of("/\\");
        if (sl == std::string::npos || !sl) return false;
        p = p.substr(0, sl == 2 && p[1] == ':' ? 3 : sl);
        if (sl == 2 && stat(p.c_str(), &st)) return false;
    }
}
static std::string absolute_path(const std::string &p) {
    bool abs = !p.empty() && (p[0] == '/' || p[0] == '\\' || (p.size() > 1 && p[1] == ':'));
    return abs ? p : std::string(rt_data_root()) + "/" + p;
}

// Room for the game files in the folder `to` before anything is deleted or copied. reused: what is there now and goes
// first. The game code is built on the data root's disk: its room counts when that is the same one.
static bool room_for_copy(unsigned long long bytes, const std::string &to, unsigned long long reused) {
    std::string dir = absolute_path(to);
    dev_t a, b;
    unsigned long long need = bytes + (256ull << 20);
    if (disk_of(dir, &a) && disk_of(rt_data_root(), &b) && a == b) need += 2ull << 30;
    std::error_code ec;
    std::filesystem::path at(dir);
    while (!std::filesystem::exists(at, ec) && at.has_parent_path() && at != at.parent_path()) at = at.parent_path();
    std::filesystem::space_info si = std::filesystem::space(at, ec);
    if (const char *t = getenv("SAVAGEWIND_TEST_FREE_GB")) si.available = strtoull(t, NULL, 10) << 30, ec.clear();
    if (ec || si.available + reused >= need) return true;
    char hint[500];
    snprintf(hint, sizeof hint, tr("The game files need about %.0f GB free on that disk and there are %.1f GB. Free some "
                                   "space, or choose another place for the game files."),
             need / 1073741824.0, si.available / 1073741824.0);
    set_job("Not enough free disk space", true, hint);
    return false;
}

// Savage Wind's folder for the copy, made when it isn't there (a place the player chose: with its marker)
static bool make_root(const std::string &root) {
    const size_t n = strlen(RT_PLACE_NAME);
    if (root.size() > n && !root.compare(root.size() - n, n, RT_PLACE_NAME)) return rt_place_create(root.c_str());
    mkdir(root.c_str(), 0755);
    return is_dir(root);
}

// The copied game files against a clean dump's sizes and CRC-32s (runtime/game_file_check.h), once per setup, before the
// game code is built from them: a damaged copy stops here, naming the file, instead of crashing the game later (#1536).
// Mods never go into these files (the Mods tab, SWMM+ and the HD packs are applied in memory), so only the player's own
// copy is checked; a mod copied into romfs/ (a Cemu habit) is named as a file the game doesn't have. Files there with a
// name the game doesn't have, such as what the base game had and the update dropped, are left out and don't stop it (gfc_unused, #1847).
static bool leave_out(void *version, const char *rel) { return gfc_unused((const char *)version, rel); }
static void check_progress(uint64_t done, uint64_t total) { g_total = total, g_done = done; }
// (path: the file, or the folder and how many of its files)
// Every file with a problem, by kind: the message names them all, not one per setup (#1699)
struct BadFiles {
    std::vector<std::string> extra, damaged, different;  // (different: gfc_media, which alone doesn't stop the setup)
    static void add(void *ctx, GfcResult what, const char *rel) {
        BadFiles *b = (BadFiles *)ctx;
        if (what == GFC_EXTRA) b->extra.push_back(plain_text(rel));
        else if (what == GFC_DAMAGED) b->damaged.push_back(plain_text(rel));
        else if (what == GFC_DIFFERENT) b->different.push_back(plain_text(rel));
    }
};
static std::string file_list(const std::vector<std::string> &files, const size_t SHOWN = 20) {
    std::string list;
    for (size_t i = 0; i < files.size() && i < SHOWN; i++) list += files[i] + "\n";
    if (files.size() > SHOWN) {
        char more[160];
        snprintf(more, sizeof more, tr("... and %d more"), (int)(files.size() - SHOWN));
        list += std::string(more) + "\n";
    }
    return list + "\n";
}
// What is wrong with these files of one kind, and what to do about it
static void file_problem(const std::vector<std::string> &files, bool extra, std::string *head, std::string *hint) {
    char h[800];
    if (files.size() == 1)
        snprintf(h, sizeof h, tr(extra ? "A file that isn't the game's: %s" : "A game file is damaged: %s"), files[0].c_str());
    else snprintf(h, sizeof h, tr(extra ? "%d files that aren't the game's" : "%d game files are damaged"), (int)files.size());
    *head = h;
    if (files.size() == 1)
        *hint = trv(extra ? "Mods go in the Mods tab, never into the game files. Remove that file from the folder you set up from (or "
                            "extract the game again), then choose Set up game files."
                          : "It isn't the game's own: damaged when the game was dumped or copied, or changed by a mod. Copy that file "
                            "again from your dump (or dump the game again), then choose Set up game files. Mods go in the Mods tab, "
                            "never into the game files.");
    else
        *hint = file_list(files) +
                trv(extra ? "Mods go in the Mods tab, never into the game files. Remove those files from the folder you set up from "
                            "(or extract the game again), then choose Set up game files."
                          : "They aren't the game's own: damaged when the game was dumped or copied, or changed by a mod. Copy those "
                            "files again from your dump (or dump the game again), then choose Set up game files. Mods go in the Mods "
                            "tab, never into the game files.");
}
// The videos and songs with other contents (gfc_media): told once the game files are ready (different_note), and to go on
static std::vector<std::string> g_different;  // (the last check's: the setup's thread, then the page's)
static bool g_different_due;                  // (to be shown; guarded by g_lock)
static std::string different_text(size_t shown) {
    return std::string(tr("These videos or songs aren't the ones Savage Wind knows:")) + "\n" + file_list(g_different, shown) +
           tr("You can play: only that scene may look wrong, or that song sound wrong.");
}
static unsigned different_crc(void) {  // (settings.different_files)
    uLong crc = crc32(0, NULL, 0);
    for (auto &f : g_different) crc = crc32(crc, (const Bytef *)f.c_str(), (uInt)f.size() + 1);
    return g_different.empty() ? 0 : (unsigned)crc | 1;
}
static void set_file_failure(GfcResult r, const std::string &path, BadFiles bad) {
    if (r == GFC_DAMAGED && bad.damaged.empty()) bad.damaged.push_back(path);  // (a NUP file's: one path)
    if (r == GFC_EXTRA && bad.extra.empty()) bad.extra.push_back(path);
    std::string head, hint;
    if (r == GFC_DAMAGED || r == GFC_EXTRA) {
        if (!bad.damaged.empty()) file_problem(bad.damaged, false, &head, &hint);
        if (!bad.extra.empty()) {
            std::string h, t;
            file_problem(bad.extra, true, &h, &t);
            if (head.empty()) head = h, hint = t;
            else hint += "\n\n" + h + "\n" + t;
        }
        if (!bad.different.empty())
            hint += std::string("\n\n") + tr("These videos or songs differ too, but they don't stop the setup:") + "\n" + file_list(bad.different);
        set_job(head, true, hint);
        return;
    }
    char h[800];
    snprintf(h, sizeof h, tr(r == GFC_MISSING ? "Game files are missing: %s" : "A game file can't be read: %s"), path.c_str());
    set_job(h, true, trv(r == GFC_MISSING
        ? "Your copy lacks some of the game's files (the number in brackets). Extract the game again (version %s, "
          "with the update applied) and choose that folder."
        : "The disk or an antivirus kept it from being read. Check the disk, add this folder as an exclusion in your "
          "antivirus, and choose Set up game files."));
}
static bool files_intact(const std::string &root, const char *version, bool dlc);
static bool game_files_intact(void) {
    std::string id;
    const GameVersion *v = nso_build_id(g_root + "/exefs/main", &id) ? main_version(id) : NULL;
    if (!v) return true;  // (check_copied_files says what is wrong with exefs/main)
    return files_intact(g_root, v->name, rt_dlc_check(g_root.c_str()).state == RT_DLC_READY);
}
static bool files_intact(const std::string &root, const char *version, bool dlc) {
    set_job("Checking every game file...");
    g_done = 0, g_total = 0;
    char path[600] = "";
    BadFiles bad;
    GfcResult r = gfc_check(root.c_str(), version, dlc, check_progress, path, sizeof path, BadFiles::add, &bad);
    g_different = bad.different;
    if (r == GFC_OK || r == GFC_NO_TABLE) return true;
    set_file_failure(r, plain_text(path), bad);
    return false;
}

// The folder chosen, before 15 GB are copied from it: the files with another size, missing, or not the game's. What only the
// contents tell, game_files_intact finds in the copy.
static bool copy_source_intact(const std::string &romfs, const GameVersion &v) {
    char path[600] = "";
    BadFiles bad;
    GfcResult r = gfc_check_sizes(romfs.c_str(), v.name, path, sizeof path, BadFiles::add, &bad);
    if (r == GFC_OK) return true;
    if (r == GFC_NO_TABLE) {
        std::string found = check_romfs(romfs, v);
        if (found.empty()) return true;
        set_romfs_failure(v, found);
    } else set_file_failure(r, plain_text(path), bad);
    return false;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so)
static bool build_game_code(bool checked = false) {  // (checked: every file was, just now)
    if (rt_romfs_dlc_merged((g_root + "/romfs").c_str())) {
        fprintf(stderr, "[launcher] game code not built: the DLC is merged into romfs\n");
        set_dlc_merged_failure();
        return false;
    }
    if (!checked && !game_files_intact()) return false;
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    GameBuildOpts o = {build_progress, cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1};
    char why[800] = "";
    g_build_frac = 0;
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        set_build_failure(why);
    }
    return ok;
}

extern "C" const char *renderer_gpu_name(void);  // (vulkan/device.c; NULL before the device is chosen)

// ------------------------------------------------------------------ shader precompilation (runtime/nvn/precompile.h)
// After a setup when its option is on (the setup page's PRECOMPILE ALL SHADERS, settings.precompile_shaders), or on
// its own from the game files page of the configuration screen. The progress overlay shows it; Esc / B stops it
// (what is done stays in the caches).
#ifndef SW_METAL
static ShaderPrecompile g_pc;
extern "C" void vk_pso_prewarm_stop(void);  // (vulkan/exec.c)
static std::atomic<bool> g_precompiling{false}, g_pc_only{false}, g_pc_exit{false};

static void run_precompile(void) {
    atomic_store(&g_pc.state, SP_IDLE);
    atomic_store(&g_pc.done, 0);
    atomic_store(&g_pc.total, 0);
    atomic_store(&g_pc.cancel, false);
    g_precompiling = true;
    set_job("Precompiling shaders...");
    bool ok = shader_precompile_run(&g_pc, (g_root + "/romfs").c_str());
    g_precompiling = false;
    while (g_pc_exit) SDL_Delay(1000);  // (stop_precompiling: the program ends here, setup isn't taken for finished)
    if (ok) set_job("Shaders precompiled.");
    else if (atomic_load(&g_pc.state) == SP_CANCELLED) set_job("Shader precompilation stopped.");
    else {
        fprintf(stderr, "[launcher] shader precompilation: %s\n", g_pc.why);
        set_job("The shaders couldn't be precompiled", true, "The game runs all the same: shaders then compile the first "
                "time they are drawn. The log has the details.");
    }
}

// --prepare: the shaders are made by a process of their own (prepare_shaders, below), once the game files are ready
static bool g_shaders_apart, g_shaders_due;

static void *precompile_thread(void *) {
    run_precompile();
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// The overlay's step line while precompiling: the step and its count
static std::string precompile_line(void) {
    int st = atomic_load(&g_pc.state), d = atomic_load(&g_pc.done), t = atomic_load(&g_pc.total);
    const char *what = st == SP_READING ? "Reading the shader archives..." : st == SP_COMPILING ? "Translating and compiling shaders..."
                     : st == SP_PIPELINES ? "Building pipelines..." : "Precompiling shaders...";
    std::string line = tr(what);
    if ((st == SP_COMPILING || st == SP_PIPELINES) && t > 0) {
        char n[64];
        snprintf(n, sizeof n, "  %d / %d", d, t);
        line += n;
    }
    return line;
}
#endif

static std::atomic<bool> g_stay_on_setup{false}, g_dlc_checking{false};

// ------------------------------------------------------------------ NVIDIA DLSS (runtime/dlss_fetch.h)
// NVIDIA's libraries for Video > Upscaler and Video > Frame generation's NVIDIA DLSS, downloaded from NVIDIA's own
// repository after a setup when its option is on (the setup page's DOWNLOAD NVIDIA DLSS, settings.dlss_download), or
// on their own from the game files page. Not needed to play: a failed download leaves DLSS greyed out, nothing else.
static const char k_dlss_text[] = "For NVIDIA DLSS in Video > Upscaler and Video > Frame generation, on NVIDIA RTX "
                                   "graphics cards: downloads NVIDIA's DLSS libraries (66 MB) from NVIDIA's own "
                                   "repository on GitHub. They are NVIDIA's, under NVIDIA's licence, and not part of "
                                   "Savage Wind.";
static std::atomic<bool> g_dlss_fetching{false};
static std::atomic<float> g_dlss_frac{0};
static void dlss_progress(uint64_t done, uint64_t total) { g_dlss_frac = total ? (float)((double)done / (double)total) : 0; }
static bool run_dlss_fetch(void) {
    g_dlss_frac = 0;
    g_dlss_fetching = true;
    set_job("Downloading NVIDIA DLSS...");
    char why[300];
    bool ok = dlss_fetch_run(dlss_progress, why, sizeof why);
    g_dlss_fetching = false;
    if (!ok) fprintf(stderr, "[launcher] NVIDIA DLSS: %s\n", why);
    return ok;
}
// Intel's library for Video > Upscaler's Intel XeSS (runtime/xess_fetch.h), the same way: after a setup when its option
// is on (DOWNLOAD INTEL XESS, settings.xess_download), or on its own from the game files page. Offered where an Intel
// graphics card is.
static const char k_xess_text[] = "For Intel XeSS in Video > Upscaler, on Intel graphics cards: downloads "
                                   "Intel's XeSS library (78 MB) from Intel's own repository on GitHub. It is Intel's, "
                                   "under Intel's licence, and not part of Savage Wind.";
static std::atomic<bool> g_xess_fetching{false};
static std::atomic<float> g_xess_frac{0};
static void xess_progress(uint64_t done, uint64_t total) { g_xess_frac = total ? (float)((double)done / (double)total) : 0; }
static bool run_xess_fetch(void) {
    g_xess_frac = 0;
    g_xess_fetching = true;
    set_job("Downloading Intel XeSS...");
    char why[300];
    bool ok = xess_fetch_run(xess_progress, why, sizeof why);
    g_xess_fetching = false;
    if (!ok) fprintf(stderr, "[launcher] Intel XeSS: %s\n", why);
    return ok;
}
static void *xess_fetch_thread(void *) {
    if (run_xess_fetch()) set_job("Intel XeSS downloaded.");
    else set_job("Intel XeSS couldn't be downloaded", true, "The game runs without it. Check the internet connection and "
                 "try again. The log has the details.");
    pthread_mutex_lock(&g_lock);
    g_stay_on_setup = true;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}
static void *dlss_fetch_thread(void *) {
    if (run_dlss_fetch()) set_job("NVIDIA DLSS downloaded.");
    else set_job("NVIDIA DLSS couldn't be downloaded", true, "The game runs without it. Check the internet connection and "
                 "try again. The log has the details.");
    pthread_mutex_lock(&g_lock);
    g_stay_on_setup = true;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// Linux: the update runs in this program (runtime/post_update.h). It comes back only if it failed.
// Add to Steam (runtime/steam_shortcuts.h): waits for Steam to close, so on a thread of its own
static std::atomic<bool> g_steam_busy{false};
static void *steam_thread(void *) {
    char why[700] = "";
    bool ok = steam_add_savage_wind(why, sizeof why);
    for (char *c = why; *c; c++)
        if (*c == '%') *c = ' ';  // (shown as text: trv fills % in)
    if (ok) set_job(tr("Added to Steam: Savage Wind (straight into the game) and Savage Wind Configuration."));
    else set_job(tr("Couldn't add Savage Wind to Steam"), true, why);
    g_steam_busy = false;
    return NULL;
}

static void *update_thread(void *) {
    char title[200] = "", what[900] = "";
    update_apply_here(title, sizeof title, what, sizeof what);
    for (char *c = what; *c; c++)
        if (*c == '%') *c = ' ';  // (shown as text: trv fills % in)
    set_job(title, true, what);
    g_stay_on_setup = true;
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static bool stay_on_setup_finished(void) {  // (a check, shader precompilation or failed setup: the game files page stays)
    bool stay = g_stay_on_setup.exchange(false);
#ifndef SW_METAL
    stay |= g_pc_only.exchange(false);
#endif
    return stay;
}

// ---- downloadable content (runtime/services/fs.c, runtime/dlc_check.c): each DLC's RomFS is copied to aoc<index>/ and
// mounted by the game as on the console. On the Switch the first DLC (01007EF00011F001, The Master Trials) holds the
// data of both; the second's RomFS has only its version: the one with more files is 1, and the game unlocks the DLC
// content only when it finds both (#470, #497).
static const int DLC_MAX = RT_DLC_MAX;
#define AOC_DIR "aoc%d"
#define AOC_IMAGE "aoc%d.bin"  // (images older setups built: removed with the folder)
static RtDlcCheck g_dlc;       // guarded by g_lock when updated from a worker thread
static std::string aoc_name(const char *fmt, int i) {
    char n[32];
    snprintf(n, sizeof n, fmt, i);
    return n;
}
static std::string aoc_version(const std::string &dir) {
    char v[32] = "";
    if (FILE *f = fopen((dir + "/System/AocVersion.txt").c_str(), "rb")) {
        size_t n = fread(v, 1, sizeof v - 1, f);
        fclose(f);
        v[n] = 0;
        for (char *c = v; *c; c++)
            if (!isprint((unsigned char)*c)) { *c = 0; break; }
    }
    return v;
}

static std::string dlc_folders_list(unsigned mask) {
    std::string list;
    for (int i = 1; i <= DLC_MAX; i++)
        if (mask & (1u << (i - 1))) list += (list.empty() ? "" : " + ") + std::to_string(i);
    return list;
}

static std::string dlc_value_text(const RtDlcCheck &c) {
    switch (c.state) {
    case RT_DLC_NONE: return tr("Not set up");
    case RT_DLC_READY: return dlc_folders_list(c.present_mask) + " (" + c.version + ")";
    case RT_DLC_ONLY_ONE: return tr("1 of 2");
    case RT_DLC_WRONG_VERSION: {
        char b[64];
        snprintf(b, sizeof b, tr("Version %s"), c.version);
        return b;
    }
    default: return tr("Not ready");
    }
}

static void dlc_problem_text(const RtDlcCheck &c, std::string *head, std::string *hint) {
    char b[512];
    switch (c.state) {
    case RT_DLC_ONLY_ONE:
        *head = tr("Only one of the two DLC is set up");
        *hint = tr("The game unlocks the DLC content only when it finds both DLC in separate folders (aoc1 and aoc2). "
                   "Extracting both into one folder leaves only one.");
        break;
    case RT_DLC_SWAPPED:
        *head = tr("The two DLC folders are swapped");
        *hint = tr("aoc1 must hold the first DLC's RomFS (about 1.4 GB) and aoc2 the second's (System/AocVersion.txt).");
        break;
    case RT_DLC_WRONG_VERSION:
        *head = tr("The DLC isn't version 3.0");
        snprintf(b, sizeof b,
                 tr("Its System/AocVersion.txt says %s. Savage Wind needs Switch DLC version 3.0, updated on your "
                    "console and extracted again."),
                 c.version[0] ? c.version : "?");
        *hint = b;
        break;
    case RT_DLC_MERGED:
        *head = tr("The DLC is merged into the game's romfs");
        *hint = tr("The game unlocks the DLC only when aoc1 and aoc2 are in their own folders, apart from romfs. "
                   "Extract the base game + update RomFS and the two DLC into separate folders and set them up again.");
        break;
    case RT_DLC_MISNAMED:
        *head = tr("DLC folder isn't named aoc1 / aoc2");
        snprintf(b, sizeof b,
                 tr("Found a DLC RomFS in %s, which the game doesn't read in place. Name the two DLC folders aoc1 and "
                    "aoc2, or set them up from here."),
                 c.detail[0] ? c.detail : "?");
        *hint = b;
        break;
    default:
        *head = tr("Downloadable content incomplete");
        if (c.nested)
            *hint = tr("The DLC's files are inside a subfolder: System/AocVersion.txt must be right inside aoc1/System/ "
                       "and aoc2/System/.");
        else {
            snprintf(b, sizeof b, tr("Missing or unreadable: %s. Extract both DLC again in separate folders and set them up."),
                     c.detail[0] ? c.detail : "aoc1");
            *hint = b;
        }
        break;
    }
}

static void dlc_log(const RtDlcCheck &c) {
    static RtDlcState last_state = (RtDlcState)-1;
    static std::string last_detail;
    std::string cur = std::string(c.version) + "|" + c.detail + (c.nested ? "|1" : "|0");
    if (c.state == last_state && cur == last_detail) return;
    last_state = c.state, last_detail = cur;
    if (c.state == RT_DLC_NONE) return;
    if (c.state == RT_DLC_READY)
        fprintf(stderr, "[launcher] dlc: ready (aoc1 + aoc2, version \"%s\")\n", c.version);
    else
        fprintf(stderr, "[launcher] dlc: %s (mask=0x%x version=\"%s\" detail=\"%s\"%s)\n", rt_dlc_state_name(c.state),
                c.present_mask, c.version, c.detail, c.nested ? " nested" : "");
}

static void refresh_dlc(void) {
    RtDlcCheck c = rt_dlc_check(g_root.c_str());
    pthread_mutex_lock(&g_lock);
    g_dlc = c;
    pthread_mutex_unlock(&g_lock);
    dlc_log(c);
}

static void *dlc_check_thread(void *) {
    g_dlc_checking = true;
    set_job("Checking downloadable content...");
    RtDlcCheck c = rt_dlc_verify(g_root.c_str());
    g_dlc_checking = false;
    pthread_mutex_lock(&g_lock);
    g_dlc = c;
    pthread_mutex_unlock(&g_lock);
    dlc_log(c);
    if (c.state == RT_DLC_READY) {
        fprintf(stderr, "[launcher] dlc verified: %u files, %llu bytes (version \"%s\")\n", c.files,
                (unsigned long long)c.bytes, c.version);
        char ok[256];
        snprintf(ok, sizeof ok, tr("Downloadable content verified: %u files, %llu MB (version %s)."), c.files,
                 (unsigned long long)(c.bytes >> 20), c.version);
        set_job(ok);
    } else if (c.state == RT_DLC_NONE) {
        set_job("No downloadable content is set up.");
    } else {
        std::string head, hint;
        dlc_problem_text(c, &head, &hint);
        set_job(head, true, hint);
    }
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void remove_dlc(const std::string &root) {
    for (int i = 1; i <= DLC_MAX; i++) {
        rt_remove_game_file(root.c_str(), aoc_name(AOC_DIR, i).c_str());
        rt_remove_game_file(root.c_str(), aoc_name(AOC_IMAGE, i).c_str());
    }
}

static unsigned long long dlc_bytes(const std::vector<std::string> &dlc) {
    unsigned long long n = 0;
    for (auto &d : dlc) n += romfs_dir_bytes(d.c_str());
    return n;
}

// The DLCs' folders in the order they go into aoc1, aoc2...: the one with the data first
static std::vector<std::string> dlc_order(const std::vector<std::string> &dlc) {
    std::vector<std::pair<unsigned, std::string>> by_files;
    for (auto &d : dlc) by_files.push_back({count_files(d, ~0u), d});
    std::stable_sort(by_files.begin(), by_files.end(), [](auto &a, auto &b) { return a.first > b.first; });
    std::vector<std::string> out;
    for (auto &d : by_files) out.push_back(d.second);
    return out;
}

// Copies the DLCs' RomFS folders in place of the ones set up before (the game reads each from its folder, as its
// own romfs/). false: failed (the DLC set up so far is removed again)
static bool setup_dlc(std::vector<std::string> dlc) {
    dlc = dlc_order(dlc);
    remove_dlc(g_root);
    for (size_t i = 0; i < dlc.size() && (int)i < DLC_MAX; i++) {
        const std::string &d = dlc[i], n = aoc_name(AOC_DIR, (int)i + 1);
        std::string to = g_root + "/" + n;
        if (file_exists(to) || rt_is_link(to.c_str())) {  // (still there: a link, left alone - never copied into)
            fprintf(stderr, "[launcher] DLC: %s/%s is in the way (a link?)\n", g_root.c_str(), n.c_str());
            remove_dlc(g_root);
            return false;
        }
        fprintf(stderr, "[launcher] DLC %zu: %s (%u files, version \"%s\")\n", i + 1, d.c_str(), count_files(d, ~0u),
                aoc_version(d).c_str());
        if (!romfs_copy_tree(d.c_str(), (g_root + "/" + n).c_str(), setup_progress)) { remove_dlc(g_root); return false; }
    }
    return true;
}

// path is folder or something inside it?
static bool path_inside(const std::string &path, const std::string &folder) {
    char a[4096], b[4096];
    if (!rt_real_path(path.c_str(), a, sizeof a) || !rt_real_path(folder.c_str(), b, sizeof b)) return false;
    size_t n = strlen(b);
    return !strncmp(a, b, n) && (a[n] == '/' || a[n] == '\\' || !a[n]);
}

// One DLC folder chosen on its own, the other one set up before (each picked in turn, #1565): the chosen one goes in
// its own folder (the DLC with the data in aoc1, the one-file second DLC in aoc2) and the other one stays. Every choice
// used to replace all of them, the one chosen always in aoc1, so only the last one was ever set up.
static bool setup_one_dlc(const std::string &d) {
    if (path_inside(d, g_root)) return true;  // (Savage Wind's own copy: already in place)
    bool data = count_files(d, 2) > 1;
    std::string a1 = g_root + "/" + aoc_name(AOC_DIR, 1), a2 = g_root + "/" + aoc_name(AOC_DIR, 2);
    // (the one-file DLC that such a choice put in aoc1 before: to aoc2, where it belongs, beside the one with the data)
    if (data && is_dir(a1) && !rt_is_link(a1.c_str()) && count_files(a1, 2) <= 1 && !file_exists(a2) &&
        !rt_is_link(a2.c_str()) && rename(a1.c_str(), a2.c_str()) != 0)
        fprintf(stderr, "[launcher] DLC: moving %s to %s failed\n", a1.c_str(), a2.c_str());
    int slot = data ? 1 : 2;
    std::string n = aoc_name(AOC_DIR, slot), to = g_root + "/" + n;
    rt_remove_game_file(g_root.c_str(), n.c_str());
    rt_remove_game_file(g_root.c_str(), aoc_name(AOC_IMAGE, slot).c_str());
    if (file_exists(to) || rt_is_link(to.c_str())) {  // (still there: a link, left alone - never copied into)
        fprintf(stderr, "[launcher] DLC: %s/%s is in the way (a link?)\n", g_root.c_str(), n.c_str());
        return false;
    }
    fprintf(stderr, "[launcher] DLC %d: %s (%u files, version \"%s\")\n", slot, d.c_str(), count_files(d, ~0u),
            aoc_version(d).c_str());
    if (!romfs_copy_tree(d.c_str(), to.c_str(), setup_progress)) {
        rt_remove_game_file(g_root.c_str(), n.c_str());
        return false;
    }
    return true;
}

// The copy of the last time brought up to date in place (runtime/copy_update.h), for --prepare: a launcher that calls it at
// each update hands the same folder each time (#1971). checked: every file of the copy was found right. false: a fresh
// copy is needed - another version of the game, a copy that isn't a plain folder of ours, or it failed (held: at that file,
// which a program has open).
static bool g_update_copy;  // (set by launcher_prepare)
struct CopyWant { const char *version; int dlc; CopyUpdate *u; };  // (dlc: ready to be checked by the table; -1: not looked at yet)
static bool update_copy(const std::string &exefs, const std::string &romfs, std::vector<std::string> dlc, const char *version, bool *checked, std::string *held) {
    *checked = false;
    std::string main = g_root + "/exefs/main", id;
    unsigned counts[3];
    if (!version || !gfc_table_info(version, counts) || !is_dir(g_root + "/romfs") ||
        file_exists(g_root + "/" NUP_RECORD) || file_exists(g_root + "/romfs.bin")) return false;
    if (file_exists(main)) {  // (none: an update that was stopped; it goes on)
        const GameVersion *v = nso_build_id(main, &id) ? main_version(id) : NULL;
        if (!v || strcmp(v->name, version)) return false;
    }
    std::vector<std::string> names;
    for (int i = 1; i <= DLC_MAX; i++) {
        if (file_exists(g_root + "/" + aoc_name(AOC_IMAGE, i))) return false;
        names.push_back(aoc_name(AOC_DIR, i));
    }
    dlc = dlc_order(dlc);
    for (auto &d : dlc) if (path_inside(d, g_root)) return false;
    std::vector<CopyPart> parts = {{"exefs", exefs.c_str(), NULL, NULL}, {"romfs", romfs.c_str(), leave_out, (void *)version}};  // i18n-skip
    for (size_t i = 0; i < names.size(); i++) parts.push_back({names[i].c_str(), i < dlc.size() ? dlc[i].c_str() : NULL, NULL, NULL});
    const bool all_linked = rt_is_link(g_root.c_str());
    for (auto &p : parts) p.keep = all_linked || rt_is_link((g_root + "/" + p.name).c_str());
    CopyWant want = {version, -1, NULL};
    CopyUpdateJob job = {};
    job.root = g_root.c_str(), job.parts = parts.data(), job.nparts = (int)parts.size(), job.last = "exefs/main";
    job.changing = [](void *) {  // (as before a fresh copy: the game code is built again after the full check)
        const char *code = rt_game_code_dir(g_root.c_str());
        if (rt_is_link(g_root.c_str())) return true;  // (nothing is changed behind it; its game code is made again all the same)
        set_job("Copying the game files...");
        return rt_remove_game_file(code, GAMELIB_NAME) && rt_remove_game_file(code, GAMELIB_NAME ".id");
    };
    job.known = [](void *ctx, const char *rel) {
        CopyWant *w = (CopyWant *)ctx;
        unsigned at;
        uint32_t size;
        if (w->dlc < 0) w->dlc = rt_dlc_check(g_root.c_str()).state == RT_DLC_READY;
        return !strncmp(rel, "romfs/", 6) ? gfc_entry(w->version, 1, rel + 6, &at, &size)
             : w->dlc > 0 && !strncmp(rel, "aoc1/", 5) && gfc_entry(w->version, 2, rel + 5, &at, &size);
    };
    job.check = [](void *ctx, CopyUpdate *u) {
        CopyWant *w = (CopyWant *)ctx;
        w->u = u;
        set_job("Checking every game file...");
        g_done = 0, g_total = 0;
        g_different.clear();
        char path[600] = "";
        return gfc_check(g_root.c_str(), w->version, rt_dlc_check(g_root.c_str()).state == RT_DLC_READY, check_progress, path, sizeof path,
                         [](void *c, GfcResult what, const char *rel) {
                             if (what == GFC_DIFFERENT) g_different.push_back(plain_text(rel));
                             copy_update_wrong(((CopyWant *)c)->u, rel, what == GFC_DIFFERENT);
                         }, w) == GFC_OK;
    };
    job.progress = check_progress;
    job.ctx = &want;
    CopyUpdateResult r;
    bool ok = copy_update(&job, &r);
    fprintf(stderr, "[launcher] the copy of the game files there is: %u files, %u copied (%llu MB), %u deleted%s\n", r.files, r.copied,
            (unsigned long long)(r.bytes >> 20), r.deleted, !ok ? "; a fresh copy is needed" : r.checked ? ", all of them checked" : "");
    for (int i = (int)dlc.size() + 1; ok && i <= DLC_MAX; i++) rt_remove_game_file(g_root.c_str(), names[i - 1].c_str());  // (empty folders)
    *checked = r.checked;
    if (!ok) *held = r.held;
    return ok;
}

// The game files' folder, or one of those in it, is a link the player made: the names behind it can be their only ones,
// so nothing there is replaced or deleted (SW 0.7.3 put new files in the place of theirs). It works as long as nothing has
// to change: the game plays from it, and a set up from the same files goes through.
static bool player_link(bool dlc_only = false) {
    char path[1200], to[1200];
    return rt_player_link(g_root.c_str(), dlc_only, path, sizeof path, to, sizeof to);
}
static bool refuse_player_link(bool dlc_only = false) {
    char path[1200], to[1200];
    if (!rt_player_link(g_root.c_str(), dlc_only, path, sizeof path, to, sizeof to)) return false;
    fprintf(stderr, "[launcher] %s is a link to %s: nothing was changed there\n", path, to);
    set_job("The game files' folder is a link", true, plain_text(path) + "\n" + plain_text(to) + "\n\n" +
            tr("It leads to a folder that isn't Savage Wind's, so nothing in it was changed. Choose another place for the game "
               "files, or remove the link and set them up again."));
    return true;
}
// DLC chosen on its own, with such a link: is the one there the same already? (Read whole and compared.)
static bool dlc_is_there(std::vector<std::string> dlc) {
    dlc = dlc_order(dlc);
    std::vector<std::string> names;
    std::vector<CopyPart> parts;
    for (size_t i = 0; i < dlc.size() && (int)i < DLC_MAX; i++)
        names.push_back(aoc_name(AOC_DIR, dlc.size() == 1 && count_files(dlc[0], 2) <= 1 ? 2 : (int)i + 1));
    for (size_t i = 0; i < names.size(); i++) parts.push_back({names[i].c_str(), dlc[i].c_str(), NULL, NULL, true});
    CopyUpdateJob job = {};
    job.root = g_root.c_str(), job.parts = parts.data(), job.nparts = (int)parts.size(), job.last = "";
    job.changing = [](void *) { return true; };
    job.known = [](void *, const char *) { return false; };
    job.check = [](void *, CopyUpdate *) { return true; };
    job.progress = check_progress;
    CopyUpdateResult r;
    return copy_update(&job, &r);
}

// ---- a NUP file instead of a folder (runtime/nup.h)
static bool is_nup(const std::string &p) {
    if (p.size() < 5) return false;
    std::string ext = p.substr(p.size() - 4);
    for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
    return ext == ".nup" && !is_dir(p);
}

// The files of one set: the one chosen and, when the game was packed in several, <name>.update.<n>.nup and
// <name>.dlc.nup beside it
static std::vector<std::string> nup_set(const std::string &file) {
    std::vector<std::string> out{file}, more;
    size_t sl = file.find_last_of("/\\");
    std::string dir = sl == std::string::npos ? "." : file.substr(0, sl + 1), name = file.substr(sl == std::string::npos ? 0 : sl + 1);
    std::string stem = name.substr(0, name.size() - 4);
    if (DIR *d = opendir(dir.c_str())) {
        while (struct dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (!n.compare(0, stem.size() + 8, stem + ".update.") || n == stem + ".dlc.nup")
                if (is_nup(dir + n)) more.push_back(dir + n);
        }
        closedir(d);
    }
    std::sort(more.begin(), more.end());
    if (more.size() > 7) more.resize(7);
    out.insert(out.end(), more.begin(), more.end());
    return out;
}

// A game file that can't be replaced because a program has it open: it stays as it was
static void set_held_failure(const std::string &path) {
    set_job("A game file is in use", true, plain_text(path) + "\n\n" +
            tr("Another program has this file open. Close that program, then choose Set up game files again. If you don't know "
               "which one it is, restart the PC first."));
}
static void set_copy_failure(void) {
    if (*romfs_copy_held()) set_held_failure(romfs_copy_held());
    else set_failure(FAIL_COPY);
}
// Before anything of the copy there is deleted: is a file in it open in a program? Windows won't delete that one, and the
// copy was left half gone
static bool copy_can_go(const std::string &root, bool dlc_only) {
    for (const char *d : {"exefs", "romfs", "aoc1", "aoc2"}) {  // i18n-skip
        std::string p = root + "/" + d;
        char held[1200];
        if ((dlc_only && *d != 'a') || rt_is_link(p.c_str()) || !gf_held(p.c_str(), held, sizeof held)) continue;
        fprintf(stderr, "[launcher] a program has %s open: nothing was changed\n", held);
        set_held_failure(held);
        return false;
    }
    return true;
}
// Once the older copy is deleted: a link left there is the player's own, and the files behind it are too
static bool copy_no_link(const std::string &root) {
    for (const char *d : {"exefs", "romfs"}) {  // i18n-skip  (the DLC's: setup_dlc)
        std::string p = root + "/" + d;
        if (!rt_is_link(p.c_str())) continue;
        fprintf(stderr, "[launcher] %s is a link: nothing is written through it\n", p.c_str());
        set_job("That place can't be used for the game files", true, plain_text(p) + "\n\n" +
                tr("Savage Wind couldn't make its folder there, or a folder with that name that isn't its own is in "
                   "the way. Choose another place for the game files."));
        return false;
    }
    return true;
}

static void set_nup_failure(NupResult r, const char *found) {
    std::string what = plain_text(found);
    char head[800];
    const GameVersion *v;
    RtDlcCheck dc;
    fprintf(stderr, "[launcher] NUP: problem %d %s\n", (int)r, found);
    switch (r) {
    case NUP_NOT_NUP:
        set_job("That isn't a NUP file", true, "Choose a .nup file, or the folder that holds the extracted game files (exefs and romfs).");
        return;
    case NUP_VERSION:
        set_job("This NUP file is of a kind Savage Wind can't read", true,
                "Savage Wind reads version 1 of the format, not compressed in any newer way. Make it again as that one, or "
                "choose the folder that holds the extracted game files.");
        return;
    case NUP_NO_GAME:
        set_job("The game isn't in that NUP file", true,
                "It needs the exefs and romfs of version %s, with the update merged or in the same file.");
        return;
    case NUP_OTHER_VERSION:
        if (!what.compare(0, 6, "romfs ")) {  // i18n-skip
            snprintf(head, sizeof head, tr("Its System/Version.txt says %s."), what.c_str() + 6);
            set_romfs_failure(VERSIONS[0], head);
            return;
        }
        v = main_version(what);
        if (v) g_files_version = v->name;
        set_failure(v ? FAIL_NOT_YET : FAIL_NOT_SUPPORTED);
        return;
    case NUP_DLC_MERGED: set_dlc_merged_failure(); return;
    case NUP_DAMAGED: case NUP_MISSING: case NUP_EXTRA: set_file_failure(r == NUP_DAMAGED ? GFC_DAMAGED : r == NUP_MISSING ? GFC_MISSING : GFC_EXTRA, what, {}); return;
    case NUP_ONE_DLC:
        set_job("The NUP file has only one of the two DLC", true,
                "The game uses the DLC only when it finds both. Use a NUP file with both of them, or with none.");
        return;
    case NUP_DLC_VERSION: {
        memset(&dc, 0, sizeof dc);
        dc.state = RT_DLC_WRONG_VERSION;
        snprintf(dc.version, sizeof dc.version, "%s", what.c_str());
        std::string h, hint;
        dlc_problem_text(dc, &h, &hint);
        set_job(h, true, hint);
        return;
    }
    case NUP_WRITE: set_failure(FAIL_COPY); return;
    case NUP_HELD: set_held_failure(g_root + "/" + found); return;
    default:
        set_job("The NUP file is damaged", true, what + "\n\n" +
                tr("It can't be read whole: a copy of it that didn't finish, or a disk with errors. Copy it again, or make "
                   "it again from your own dump."));
        return;
    }
}

// The .nup the game is played from has the DLC: another copy of it has nothing to add
static bool dlc_in_nup(void) { return nup_mount(g_root.c_str()) == NUP_MOUNT_OK && gf_mounted((g_root + "/aoc1").c_str()); }
// Only the .nup is wrong (not there, or another one): the ExeFS beside nup.txt is the game's
static bool nup_lost(void) {
    std::string st = check_copied_files(g_root);
    return st == NUP_GONE || st == NUP_OTHER || nup_mount_fallback(NULL, 0) != NUP_MOUNT_NONE;  // (or played from the extracted copy beside it)
}
#define NUP_CHECK "nup-check"
static bool folder_kept(void);

static void *extract_thread(void *) {
    std::string src, dest;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    dest = g_dest;
    pthread_mutex_unlock(&g_lock);
    // Another place for the game files (#1687's idea): the new copy is made, checked and its game code built before the
    // old one goes. With no folder chosen to set up from, it is made from the old one: a move.
    const std::string old_root = g_root;
    const bool by_player = !src.empty();
    g_different.clear();
    bool moving = !dest.empty() && dest != old_root, moved = false, from_old = false;
    bool old_good = moving && check_copied_files(old_root).empty();
    if (moving && src.empty() && old_good) src = old_root, from_old = true;
    const bool two = from_old && folder_kept();  // (played from a .nup, the extracted copy kept: which one is to be moved?)
    char recorded[NUP_RECORD_MAX][1100];  // (moving what is played from a .nup: that stays where it is)
    int nrecorded = from_old && gf_mounted((old_root + "/romfs").c_str()) ? nup_record_paths(old_root.c_str(), recorded, NUP_RECORD_MAX) : 0;
    g_done = 0, g_total = 0, g_build_frac = -1, g_copy_skipped = false;
    std::string exefs, romfs;
    std::vector<std::string> dlc, nups;
    Nup *nup = NULL;  // (the source is a NUP file: what is in it, below)
    NupContents in_nup = {};
    const char *version = NULL;  // (the folder's, once its exefs/main says it)
    bool unusable = false;  // (game packages rather than its files)
    NupRun run = {};
    run.progress = setup_progress;
    bool dlc_only = false;  // (the shaders precompiled are the game's: nothing new to precompile)
    bool new_version = post_update_pending(SW_VERSION);  // (runtime/post_update.h: a release's first start)
    if (two) {
        set_job("There is an extracted copy beside the NUP file", true, "Moving the game files would delete it. Choose Delete the extracted copy, or Back "
                "to a folder, and then move them.");
        goto done;
    }
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        g_copy_skipped = true;
        if (new_version) {  // what a wrong copy of the game would only show as a crash later (the RomFS of another version)
            std::string id;
            const GameVersion *v = nso_build_id(g_root + "/exefs/main", &id) ? main_version(id) : NULL;
            set_job("Checking the game files...");
            std::string found = v ? check_romfs(g_root + "/romfs", *v) : "";
            if (!found.empty()) { set_romfs_failure(*v, found); goto done; }
        }
        if (!new_version || !gamelib_present(g_root.c_str())) {  // (the same game code as the last version: nothing to build)
            if (!room_for_build() || !build_game_code()) goto done;
        } else fprintf(stderr, "[launcher] update: the game code is already right for this version\n");
        goto check;
    }
    if (src.empty() && rt_game_place_missing(old_root.c_str())) { set_place_missing_failure(); goto done; }
    if (src.empty()) {  // (nothing chosen, and the .nup of the game files there are isn't right)
        std::string st = check_copied_files(old_root);
        if (st == NUP_GONE || st == NUP_OTHER || st == NUP_BAD) { set_nup_status_failure(st); goto done; }
    }
    set_job("Looking for the game files...");
    if (is_nup(src)) nups.push_back(src);
    else find_game(src, 0, exefs, romfs, dlc, nups, unusable);
    for (std::string *p : {&exefs, &romfs}) {  // (extracted/'s links to the place, rt_game_links_update: what they lead to)
        char real[1100];
        if (!p->empty() && rt_is_link(p->c_str()) && rt_real_path(p->c_str(), real, sizeof real)) *p = real;
    }
    for (auto &d : dlc) {
        char real[1100];
        if (rt_is_link(d.c_str()) && rt_real_path(d.c_str(), real, sizeof real)) d = real;
    }
    if (nrecorded) exefs.clear(), romfs.clear(), nups.assign(1, recorded[0]);  // (the DLC may be folders beside it)
    if (nups.size() == 1 && exefs.empty() && romfs.empty() && (dlc.empty() || nrecorded)) {  // (chosen, or the only thing in the folder)
        std::vector<std::string> set = nrecorded ? std::vector<std::string>(recorded, recorded + nrecorded) : nup_set(nups[0]);
        std::vector<const char *> paths;
        for (auto &p : set) paths.push_back(p.c_str()), fprintf(stderr, "[launcher] NUP: %s\n", p.c_str());
        char found[700] = "";
        NupResult r;
        set_job("Reading the NUP file...");
        nup = nup_open(paths.data(), (int)paths.size(), &r, found, sizeof found);
        if (nup) r = nup_plan(nup, &in_nup, found, sizeof found);
        if (r != NUP_OK) { set_nup_failure(r, found); goto done; }
        for (auto &p : set)  // (setting up deletes these folders first, with the player's file in them)
            for (const std::string &root : {g_root, dest})
                for (const char *d : {"/exefs", "/romfs", "/aoc1", "/aoc2"})
                    if (!root.empty() && path_inside(p, root + d)) {
                        set_job("That folder is inside Savage Wind's game files", true,
                                "Setting up again replaces those files. Move the folder you extracted the game to out of there, "
                                "or choose another copy.");
                        goto done;
                    }
        fprintf(stderr, "[launcher] NUP: game %s, DLC %s, %u files, %llu MB\n", in_nup.game ? in_nup.version : "no",
                in_nup.dlc ? "3.0" : "no", in_nup.files, (unsigned long long)(in_nup.bytes >> 20));
        if (!in_nup.game) {  // the DLC alone: added to the game files set up, as from a folder
            if (!check_copied_files(g_root).empty()) {
                set_job("Set up the game files first", true, "Choose the folder with the game files (exefs and romfs) and set "
                        "them up, then the one with the downloadable content.");
                goto done;
            }
            if (dlc_in_nup()) goto have_dlc;
            if (player_link(true) && rt_dlc_check(g_root.c_str()).state == RT_DLC_READY) goto have_dlc;  // (the same version, there already)
            if (refuse_player_link(true) || !room_for_copy(in_nup.bytes, g_root, 0)) goto done;
            if (!copy_can_go(g_root, true)) goto done;
            g_total = in_nup.bytes;
            set_job("Setting up the downloadable content...");
            remove_dlc(g_root);
            r = nup_extract(nup, g_root.c_str(), NULL, &run, NULL, found, sizeof found);
            if (r != NUP_OK) { remove_dlc(g_root); set_nup_failure(r, found); goto done; }
        have_dlc:
            g_copy_skipped = dlc_only = true;
            goto check;
        }
        // The game files set up are from this same .nup, which was moved or renamed: only where it is changes
        if (!moving && nup_lost() && nup_record_same(g_root.c_str(), nup) && gamelib_present(g_root.c_str())) {
            bool ok = nup_record_write(g_root.c_str(), nup, is_dir(g_root + "/romfs"));
            fprintf(stderr, "[launcher] NUP: the same one in another place%s\n", ok ? "" : ", but nup.txt can't be written");
            if (!ok) { set_failure(FAIL_COPY); goto done; }
            nup_unmount();
            g_copy_skipped = true;
            goto check;
        }
        if (!moving && player_link()) {  // (behind a link of the player's: from this same .nup already, or not at all)
            if (!check_copied_files(g_root).empty() || !nup_record_same(g_root.c_str(), nup)) { refuse_player_link(); goto done; }
            g_copy_skipped = true;
            if (!gamelib_present(g_root.c_str()) && !build_game_code()) goto done;
            goto check;
        }
        // Every file in it, before the game files there are go
        if (!nup_mount_check(NUP_CHECK, nup)) { set_nup_failure(NUP_UNREADABLE, set[0].c_str()); goto done; }
        bool intact = files_intact(NUP_CHECK, in_nup.version, in_nup.dlc);
        nup_unmount();
        if (!intact) goto done;
    }
    if (exefs.empty() && romfs.empty() && !dlc.empty()) {  // DLC alone: added to the game files set up
        if (!check_copied_files(g_root).empty()) {
            set_job("Set up the game files first", true, "Choose the folder with the game files (exefs and romfs) and set "
                    "them up, then the one with the downloadable content.");
            goto done;
        }
        if (player_link(true) && !(dlc.size() == 1 && path_inside(dlc[0], g_root)) && !dlc_in_nup()) {
            set_job("Checking the game files...");
            if (!dlc_is_there(dlc)) { refuse_player_link(true); goto done; }
            g_copy_skipped = dlc_only = true;
            goto check;
        }
        if (!copy_can_go(g_root, true)) goto done;
        g_total = dlc_bytes(dlc);
        set_job("Setting up the downloadable content...");
        if (!dlc_in_nup() && !(dlc.size() == 1 ? setup_one_dlc(dlc[0]) : setup_dlc(dlc))) { set_copy_failure(); goto done; }
        g_copy_skipped = dlc_only = true;
        goto check;
    }
    if (!nup && nups.size() > 1 && exefs.empty() && romfs.empty()) {
        set_job("There is more than one NUP file in that folder", true, "Choose the .nup file itself.");
        goto done;
    }
    if (!nup && (exefs.empty() || romfs.empty())) { set_failure(unusable ? FAIL_UNUSABLE : FAIL_NOT_FOUND); goto done; }
    if (!nup) {
        std::string id;
        if (!nso_build_id(exefs + "/main", &id)) { set_failure(FAIL_VERSION); goto done; }
        fprintf(stderr, "[launcher] main build id %s\n", id.c_str());
        if (!supported_main(id)) {  // (before copying 15 GB)
            const GameVersion *v = main_version(id);
            if (v) g_files_version = v->name;
            set_failure(v ? FAIL_NOT_YET : FAIL_NOT_SUPPORTED);
            goto done;
        }
        set_job("Checking the game files...");
        const GameVersion *v = main_version(id);
        std::string found = check_romfs(romfs, *v, false);  // (the RomFS that goes with that ExeFS)
        if (!found.empty()) { set_romfs_failure(*v, found); goto done; }
        if (!movies_complete(romfs)) {
            fprintf(stderr, "[launcher] romfs: Movie/ has fewer than the game's %u videos\n", MOVIE_FILES);
            set_failure(FAIL_MISSING);
            goto done;
        }
        if (rt_romfs_dlc_merged(romfs.c_str())) {  // (before copying 15 GB)
            fprintf(stderr, "[launcher] romfs: the DLC is merged into %s\n", romfs.c_str());
            set_dlc_merged_failure();
            goto done;
        }
        if (!copy_source_intact(romfs, *v)) goto done;
        version = v->name;
    }
    {
        unsigned long long rbytes = nup ? 0 : romfs_dir_bytes(romfs.c_str()), all = rbytes + dlc_bytes(dlc);
        for (int i = 0; nup && i < nup_files(nup); i++)  // (a .nup stays where it is, but for the ExeFS)
            if (!strncmp(nup_file_path(nup, i), "exefs/", 6)) all += nup_file_size(nup, i);  // i18n-skip
        const std::string to = moving ? dest : old_root;
        if (!moving && dest.empty() && rt_game_place_missing(to.c_str())) { set_place_missing_failure(); goto done; }
        dev_t from_disk, to_disk;
        // (from one of these folders itself: that one isn't deleted and copied)
        bool own = !nup && (path_inside(exefs, to) || path_inside(romfs, to));
        bool linked = !nup && disk_of(absolute_path(romfs), &from_disk) && disk_of(absolute_path(to), &to_disk) && from_disk == to_disk;
        const bool link = !moving && player_link();
        // (on the same disk the files are hard links or clones where it can: no room of their own)
        if (!linked && !own && !link && !room_for_copy(all, to, rt_game_files_size(to.c_str()))) goto done;
        if (moving && !own && !copy_can_go(to, false)) goto done;
        if (!make_root(to)) {
            set_job("That place can't be used for the game files", true, plain_text(to) + "\n\n" +
                    tr("Savage Wind couldn't make its folder there, or a folder with that name that isn't its own is in "
                       "the way. Choose another place for the game files."));
            goto done;
        }
        if (moving) {
            if (!own) {
                rt_remove_game_files(to.c_str());  // (before it is the folder in use: the old copy's game code stays)
                make_root(to);
            }
            rt_set_game_dir(to.c_str());
            g_root = to, moved = true;
            fprintf(stderr, "[launcher] game files: from now on in %s (were in %s)\n", to.c_str(), old_root.c_str());
        }
        // (the picked folder can't be inside Savage Wind's own copy: setting up again deletes that first)
        if (own && gf_mounted((g_root + "/romfs").c_str())) {  // (the extracted copy kept beside a .nup)
            set_job("The game is played from the NUP file now.", true, "To play from this extracted copy again, choose Back to a folder.");
            goto done;
        }
        if (own) {
            // Choosing the copy itself (a portable folder whose extracted/ is the player's own, #590): nothing to copy,
            // only the game code to build, as Set up does with no folder chosen.
            if (!path_inside(exefs, g_root + "/exefs") || !path_inside(romfs, g_root + "/romfs") ||
                !check_copied_files(g_root).empty()) {
                set_job("That folder is inside Savage Wind's game files", true,
                        "Setting up again replaces those files. Move the folder you extracted the game to out of there, "
                        "or choose another copy.");
                goto done;
            }
            bool dlc_in_place = false;  // (setup_dlc deletes the aoc folders first: never from themselves)
            for (auto &d : dlc) dlc_in_place |= path_inside(d, g_root);
            g_copy_skipped = true;
            bool dlc_right = dlc.empty() || dlc_in_place;
            if (!dlc_right && player_link(true)) {
                if (!dlc_is_there(dlc)) { refuse_player_link(true); goto done; }
                dlc_right = true;
            }
            if (!dlc_right) {
                if (!copy_can_go(g_root, true)) goto done;
                g_total = dlc_bytes(dlc);
                set_job("Setting up the downloadable content...");
                if (!setup_dlc(dlc)) { set_copy_failure(); goto done; }
            }
            if (!build_game_code()) goto done;
            goto check;
        }
        bool checked = false;
        std::string held;
        if ((g_update_copy || link) && !nup && !moving && update_copy(exefs, romfs, dlc, version, &checked, &held)) {
            if (!(checked && gamelib_present(g_root.c_str())) && !build_game_code(checked)) goto done;
            goto check;
        }
        if (!held.empty()) { set_held_failure(held); goto done; }  // (a fresh copy would stop at it too)
        if (link) { refuse_player_link(); goto done; }
        if (!moved && !copy_can_go(g_root, false)) goto done;
        nup_unmount();
        if (nup && !moved && gamelib_present(g_root.c_str())) {  // (the game code is right for these files, checked above)
            for (const char *n : {"exefs", "romfs", "romfs.bin", NUP_RECORD}) rt_remove_game_file(g_root.c_str(), n);  // i18n-skip
            remove_dlc(g_root);
        } else if (!moved) rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
        make_root(g_root);
        if (!copy_no_link(g_root)) goto done;
        g_total = rbytes;
        if (!nup) set_job("Copying the game files...");
        if (nup) {
            char found[700];
            NupResult r = nup_extract(nup, g_root.c_str(), "exefs", NULL, NULL, found, sizeof found);  // i18n-skip
            if (r != NUP_OK) { set_nup_failure(r, found); goto done; }
            if (!nup_record_write(g_root.c_str(), nup, false)) { set_failure(FAIL_COPY); goto done; }
            NupMountState m = nup_mount(g_root.c_str());
            if (m != NUP_MOUNT_OK) {
                set_nup_status_failure(m == NUP_MOUNT_MISSING ? NUP_GONE : m == NUP_MOUNT_CHANGED ? NUP_OTHER : NUP_BAD);
                goto done;
            }
        } else if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
            !romfs_copy_tree_but(romfs.c_str(), (g_root + "/romfs").c_str(), version ? leave_out : NULL, (void *)version, setup_progress)) {
            set_copy_failure();
            goto done;
        }
        if (!dlc.empty()) {
            set_job("Setting up the downloadable content...");
            if (!setup_dlc(dlc)) { set_copy_failure(); goto done; }
        }
        if ((moved || nup) && gamelib_present(g_root.c_str())) {  // (moved: the game code stays where it is, right for these files)
            if (!nup && !game_files_intact()) goto done;
        } else if (!build_game_code(nup != NULL)) goto done;
    }
check:
    {
        std::string why = check_game_files(g_root);
#ifndef SW_METAL
        if (why.empty() && !dlc_only && (g_settings.precompile_shaders || new_version) && shader_precompile_available()) {
            if (g_shaders_apart) g_shaders_due = true;
            else run_precompile();  // (a new version: always, the caches were emptied at its start)
        }
#endif
        if (why.empty()) post_update_finish(SW_VERSION);
        if (why.empty() && g_settings.dlss_download && dlss_fetch_offered() && !dlss_fetch_present())
            run_dlss_fetch();  // (not needed to play: the game files are ready either way)
        if (why.empty() && g_settings.xess_download && xess_fetch_offered() && !xess_fetch_present())
            run_xess_fetch();  // (the same for Intel's)
        RtDlcCheck dc = rt_dlc_check(g_root.c_str());
        pthread_mutex_lock(&g_lock);
        g_dlc = dc;
        pthread_mutex_unlock(&g_lock);
        dlc_log(dc);
        if (!why.empty())
            set_failure(why.find("NSO") != std::string::npos ? FAIL_VERSION
                        : version_failure(why) ? version_failure(why) : FAIL_MISSING);
        else if (dlc_only && dc.state != RT_DLC_READY) {
            std::string head, hint;
            dlc_problem_text(dc, &head, &hint);
            set_job(head, true, hint);
        } else {
            set_job(dlc_only ? "Downloadable content ready." : "Game files ready.", false, g_different.empty() ? "" : different_text(20));
            pthread_mutex_lock(&g_lock);
            g_different_due = !g_different.empty() && (by_player || different_crc() != g_settings.different_files);
            pthread_mutex_unlock(&g_lock);
        }
    }
done:
    if (nup) nup_unmount(), nup_close(nup);
    if (moved) {
        if (!g_job_failed) {
            snprintf(g_settings.game_files_dir, sizeof g_settings.game_files_dir, "%s", g_root == RT_GAME_DIR_DEFAULT ? "" : g_root.c_str());
            settings_save();
            // The old copy goes, only if it is Savage Wind's own: never a source checkout's extracted/, nor a folder
            // the player chose to set up from (a portable extracted/ that is their only one, #590)
            bool ours = old_root != RT_GAME_DIR_DEFAULT || post_update_shipped();
            if (ours && (from_old || !path_inside(src, old_root))) {
                bool ok = rt_remove_game_files(old_root.c_str());
                fprintf(stderr, "[launcher] old copy of the game files in %s: %s\n", old_root.c_str(), ok ? "deleted" : "not deleted");
            } else fprintf(stderr, "[launcher] old copy of the game files left in %s\n", old_root.c_str());
        } else if (old_good) {  // (back to the copy there was; the unfinished one goes)
            std::string bad = g_root;
            rt_set_game_dir(old_root.c_str());
            g_root = old_root;
            if (!path_inside(src, bad)) rt_remove_game_files(bad.c_str());
            fprintf(stderr, "[launcher] game files: back in %s\n", old_root.c_str());
        } else {  // (none before: the next try goes on there)
            snprintf(g_settings.game_files_dir, sizeof g_settings.game_files_dir, "%s", g_root == RT_GAME_DIR_DEFAULT ? "" : g_root.c_str());
            settings_save();
        }
    }
    rt_game_links_update();
    pthread_mutex_lock(&g_lock);
    if (moved && !g_job_failed) g_dest.clear();
    if (g_job_failed) {
        g_stay_on_setup = true;
        if (new_version) post_update_mark_failed(SW_VERSION);
    }
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// ------------------------------------------------------------------ the folder to a NUP file, and back (runtime/nup_convert.h)
static std::atomic<bool> g_converting{false}, g_conv_cancel{false};
static std::atomic<int> g_conv_step;
static std::atomic<uint64_t> g_conv_t0;
static std::string g_conv_file;     // the .nup to make; "": back to a folder (set before the thread starts)
static bool g_conv_ok;              // (after it: done)
static std::atomic<int> g_ask_copy{0};  // 1: converted, and the extracted copy can go: the page asks; 2: asks once more

static void conv_step(NupStep s) {
    static const char *const text[] = {"Checking the game files...", "Packing the game files...", "Extracting the game files...",
                                       "Reading the NUP file...", "Comparing every file..."};
    g_done = 0, g_total = 0;
    g_conv_step = s;
    if (s != NUP_STEP_LIST && s != NUP_STEP_COMPARE) g_conv_t0 = SDL_GetTicks();
    set_job(text[s]);
}
// How far it is, 0 to 1, and in *left the minutes it still takes (-1: not known yet)
static float conv_progress(int *left) {
    static const float from[] = {0, 0, 0, 0, 0.7f};  // (comparing takes less than half as long as the step before)
    int s = g_conv_step;
    unsigned long long d = g_done, t = g_total;
    float part = t ? (float)((double)d / (double)t) : 0, f = from[s] + part * (s == NUP_STEP_COMPARE ? 0.3f : 0.7f);
    if (s == NUP_STEP_LIST) f = 0;
    uint64_t t0 = g_conv_t0;
    double el = t0 ? (SDL_GetTicks() - t0) / 1000.0 : 0;
    *left = f < 0.02f || el < 5 ? -1 : (int)ceil(el * (1 - f) / f / 60);
    return f > 0.99f ? 0.99f : f;
}
static bool conv_stopped(void) { return g_conv_cancel; }

// Played from a .nup, with an extracted copy beside it: the folders themselves, not what the .nup serves in their place
static bool folder_kept(void) { return *nup_mount_path() && gf_mounted((g_root + "/romfs").c_str()) && is_dir(g_root + "/romfs"); }
// ...which is Savage Wind's to delete: the rule of an old copy after a move (extract_thread), and never through a link
static bool folder_ours(void) {
    return (g_root != RT_GAME_DIR_DEFAULT || post_update_shipped()) && !rt_is_link(g_root.c_str()) && !rt_is_link((g_root + "/romfs").c_str());
}
// It may be the only one there is: a portable extracted/ is where the player's own files were from the start (#590), and nothing
// tells it from a copy the setup made. In a place chosen for the game files it is always a copy.
static bool folder_only_copy(uint64_t freed) { return g_root == RT_GAME_DIR_DEFAULT && freed > 100000000; }

// What deleting it frees, found out once on a thread of its own (48,000 files to look at)
enum { FREED_UNKNOWN, FREED_LOOKING, FREED_KNOWN };
static std::atomic<int> g_freed_state{FREED_UNKNOWN};
static std::atomic<uint64_t> g_freed;
static void *freed_thread(void *) {
    uint64_t n = 0;
    plat_thread_background();
    bool ok = nup_folder_freed(g_root.c_str(), NULL, &n);
    fprintf(stderr, "[nup] deleting the extracted copy would free %.2f GB%s\n", n / 1e9, ok ? "" : " or more");
    g_freed = n, g_freed_state = FREED_KNOWN;
    return NULL;
}
static bool freed_known(void) {
    if (g_freed_state == FREED_KNOWN) return true;
    if (g_freed_state == FREED_UNKNOWN) {
        g_freed_state = FREED_LOOKING;
        pthread_t t;
        pthread_create(&t, NULL, freed_thread, NULL);
        pthread_detach(t);
    }
    return false;
}
static bool game_running(void) {  // (it holds its saves' lock)
    char dir[1100];
    ScLock *l = NULL;
    sp_active_save_dir(NULL, dir, sizeof dir);
    bool busy = sc_lock_take(dir, &l) == SC_LOCK_BUSY;
    sc_lock_drop(l);
    return busy;
}

// What the .nup of these game files comes to: the game's files are always the same ones, and so is their .nup
static double nup_file_gb(bool dlc) { return dlc ? 14.7 : 13.4; }
static std::string nup_default_dir(void) {  // where the game files are: beside extracted/, or in the place the player chose
    if (g_root == RT_GAME_DIR_DEFAULT) return rt_data_root();
    size_t sl = g_root.find_last_of("/\\");
    return sl == std::string::npos ? rt_data_root() : g_root.substr(0, sl);
}
// A name nothing has in that folder
static std::string nup_new_file(const std::string &dir, bool dlc) {
    std::string base = dir + (dir.empty() || dir.back() == '/' || dir.back() == '\\' ? "" : PLAT_EXE_SUFFIX[0] ? "\\" : "/") + (dlc ? "BOTW-1.9.0-DLC" : "BOTW-1.9.0");  // i18n-skip
    std::string f = base + ".nup";
    for (int i = 2; i < 100 && (file_exists(f) || file_exists(f + ".part")); i++) f = base + "-" + std::to_string(i) + ".nup";
    return f;
}
static double free_gb(const std::string &dir) {  // -1: unknown
    std::error_code ec;
    std::filesystem::space_info si = std::filesystem::space(dir, ec);
    if (const char *t = getenv("SAVAGEWIND_TEST_FREE_GB")) return atof(t);
    return ec ? -1 : si.available / 1e9;
}
static bool room_for_nup(const std::string &dir, double gb) {
    double have = free_gb(dir);
    if (have < 0 || have >= gb + 0.3) return true;
    char hint[400];
    snprintf(hint, sizeof hint, tr("This needs about %.1f GB free on that disk and there are %.1f GB. Free some space or choose a folder on another disk."), gb + 0.3, have);
    set_job("Not enough free disk space", true, hint);
    return false;
}

static void set_nup_dir_refused(void) {
    set_job("The NUP file can't go in that folder", true, "Choose a folder that exists, on a disk that is connected, and not the game files' own.");
}
static void set_nup_inside(void) {
    set_job("The NUP file is inside the game files' own folder", true,
            "It would be deleted with the files there. Move the NUP file to another folder and choose it again with Set up game files.");
}
static void set_convert_failure(NupResult r, const std::string &found, BadFiles &bad, bool back) {
    static const char *const same = "Nothing has changed: the game is played from the same files as before.";
    std::string what = plain_text(found), head, hint;
    char h[800];
    fprintf(stderr, "[nup] %s: problem %d %s\n", back ? "back to a folder" : "converting", (int)r, found.c_str());
    switch (r) {
    case NUP_CANCELLED: set_job("Stopped. Nothing has changed."); return;
    case NUP_EXTRA: case NUP_DAMAGED: case NUP_MISSING: {
        if (back) break;
        if (r == NUP_MISSING) snprintf(h, sizeof h, tr("Game files are missing: %s"), what.c_str()), head = h;
        if (r == NUP_DAMAGED && bad.damaged.empty()) bad.damaged.push_back(what);
        if (r == NUP_EXTRA && bad.extra.empty()) bad.extra.push_back(what);
        for (int extra = 0; extra < 2; extra++) {
            const std::vector<std::string> &files = extra ? bad.extra : bad.damaged;
            if (files.empty()) continue;
            if (files.size() == 1) snprintf(h, sizeof h, tr(extra ? "A file that isn't the game's: %s" : "A game file is damaged: %s"), files[0].c_str());
            else snprintf(h, sizeof h, tr(extra ? "%d files that aren't the game's" : "%d game files are damaged"), (int)files.size());
            if (head.empty()) head = h;
            else hint += std::string(h) + "\n";
            if (files.size() > 1) hint += file_list(files);
        }
        set_job(head, true, hint + trv("Only the game's own files are packed: all of version %s, alone or with both DLC, and nothing else. Take out "
                                       "what isn't the game's (mods go in the Mods tab), or set the game files up again. ") + tr(same));
        return;
    }
    case NUP_DLC_MERGED: set_dlc_merged_failure(); return;
    case NUP_ONE_DLC: case NUP_DLC_VERSION: {
        RtDlcCheck dc = rt_dlc_check(g_root.c_str());
        dlc_problem_text(dc, &head, &hint);
        set_job(head, true, hint);
        return;
    }
    case NUP_FULL: set_job("The disk is full", true, tr("What was made so far is deleted. Free some space or choose a folder on another disk.") + std::string(" ") + tr(same)); return;
    case NUP_FILE_LIMIT:
        set_job("That disk can't hold a file this large", true, tr("It is formatted as FAT32, whose files can't be over 4 GB. Choose a folder on another disk.") + std::string(" ") + tr(same));
        return;
    case NUP_EXISTS: set_job("There is already a file with that name", true, what + (what.empty() ? "" : "\n\n") + tr("It is never replaced. Choose another folder or another name.")); return;
    case NUP_WRITE:
        set_job("The files couldn't be written", true, tr("Savage Wind can't write there, or an antivirus keeps it from doing it. Choose another folder, or add this one as an exclusion.") + std::string(" ") + tr(same));
        return;
    case NUP_NO_MEMORY: set_job("This PC ran out of memory", true, tr("Close your browser and other programs and try again.") + std::string(" ") + tr(same)); return;
    case NUP_BUSY: set_job("Another Savage Wind is converting the game files", true); return;
    case NUP_INSIDE:
        if (back) set_nup_inside();
        else set_nup_dir_refused();
        return;
    case NUP_DIFFERENT:
        if (back && folder_kept())
            set_job("The extracted copy isn't the same as the NUP file", true, what + "\n\n" + tr("It has changed since it was packed. Delete the extracted copy, then choose Back to a folder: it is made again from the NUP file.") + " " + tr(same));
        else
            set_job("What was written isn't the same when it is read back", true, what + "\n\n" + tr("The disk or the memory of this PC has errors. What was made is deleted.") + " " + tr(same));
        return;
    default: break;
    }
    set_nup_failure(r, found.c_str());
}

static void *convert_thread(void *) {
    char found[700] = "";
    BadFiles bad;
    const std::string file = g_conv_file;
    const bool back = file.empty();
    NupRun run = {};
    run.progress = check_progress, run.cancelled = conv_stopped, run.thread_start = plat_thread_background;
    NupResult r;
    plat_thread_background();
    if (back) r = nup_back_to_folder(g_root.c_str(), &run, conv_step, found, sizeof found);
    else {
        std::string id;
        const GameVersion *v = nso_build_id(g_root + "/exefs/main", &id) ? main_version(id) : NULL;
        r = nup_convert(g_root.c_str(), v ? v->name : "", file.c_str(), &run, conv_step, found, sizeof found, BadFiles::add, &bad);
    }
    if (r == NUP_OK) {
        nup_unmount();
        NupMountState m = nup_mount(g_root.c_str());
        fprintf(stderr, "[nup] %s: done (%d) %s\n", back ? "back to a folder" : "converted", (int)m, file.c_str());
        set_job(back ? "The game is played from the extracted folder again. The NUP file is still there." : "The game is played from the NUP file now.");
        if (!back && folder_kept() && folder_ours()) g_ask_copy = 1;
        g_freed_state = FREED_UNKNOWN;
        rt_game_links_update();
    } else set_convert_failure(r, r == NUP_EXISTS ? file : found, bad, back);
    pthread_mutex_lock(&g_lock);
    g_conv_ok = r == NUP_OK;
    g_stay_on_setup = true;
    g_converting = false;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}
static pthread_t start_converting(const std::string &file) {
    g_conv_file = file, g_conv_cancel = false, g_conv_ok = false, g_conv_step = 0, g_conv_t0 = 0, g_done = 0, g_total = 0;
    g_ask_copy = 0;
    g_file_size.set_suspended(true);
    pthread_mutex_lock(&g_lock);
    g_busy = true;
    pthread_mutex_unlock(&g_lock);
    g_converting = true;
    pthread_t t;
    pthread_create(&t, NULL, convert_thread, NULL);
    return t;
}
// Closing the program meanwhile: it stops first, so that what is half made goes now and not at the next start
static void stop_converting(void) {
    g_conv_cancel = true;
    for (int i = 0; i < 100 && g_converting; i++) SDL_Delay(50);
}
// The same for the shader precompile: cut short by the exit, the next one took it for a crash of the driver (precompile.c
// inflight) - one compile at a time, and no pipelines after three. (15 s: it gives up on a stuck compile after 10)
static void stop_precompiling(SDL_Window *hide) {
#ifndef SW_METAL
    if (!g_precompiling) return;
    g_pc_exit = true;
    atomic_store(&g_pc.cancel, true);
    if (hide) SDL_HideWindow(hide);  // (closed for the player: it answers nothing meanwhile)
    vk_pso_prewarm_stop();  // (on AMD's compiler the precompile waits for this start's pre-warm too)
    for (int i = 0; i < 300 && g_precompiling; i++) SDL_Delay(50);
#else
    (void)hide;
#endif
}
// The extracted copy, once the game is played from a .nup with the same files
static bool delete_extracted_copy(void) {
    if (game_running()) {
        set_job("The game is running", true, "Close it first: it may be reading those files.");
        return false;
    }
    bool ok = folder_kept() && folder_ours() && nup_delete_folder(g_root.c_str());
    fprintf(stderr, "[nup] the extracted copy in %s: %s\n", g_root.c_str(), ok ? "deleted" : "not deleted");
    if (ok) set_job("The extracted copy is deleted. The game is played from the NUP file.");
    else if (nup_inside_folder(g_root.c_str())) set_nup_inside();
    else set_job("The extracted copy couldn't be deleted", true, "Another program may be using its files.");
    rt_game_links_update();
    return ok;
}

// ------------------------------------------------------------------ command line (runtime/cli.h: savagewind <command>)
// What the start screen does, without a window, for scripts and other launchers. json: one JSON object per line on
// stdout (progress, then the result); otherwise lines on stdout in the menu language. The exit status says whether it
// worked.
static void cli_str(const std::string &s) { cli_json_str(cli_out, s.c_str()); }

// The setup's stage now: copy (with bytes), build (the game code) or shaders
static const char *setup_stage(void) {
#ifndef SW_METAL
    if (g_precompiling) return "shaders";
#endif
    return g_build_frac >= 0 ? "build" : "copy";
}

// Where the copy goes, for the next setup: parent, a folder the player picked ("" or the data root: extracted/ in it).
// false: not a folder Savage Wind can make its own in.
static bool choose_place(const std::string &parent) {
    char dir[sizeof g_settings.game_files_dir];
    std::string to = RT_GAME_DIR_DEFAULT;
    std::error_code ec;
    if (!parent.empty() && !std::filesystem::equivalent(parent, rt_data_root(), ec)) {
        if (!is_dir(parent) || !rt_place_dir(parent.c_str(), dir, sizeof dir)) return false;
        to = dir;
    }
    pthread_mutex_lock(&g_lock);
    g_dest = to;
    pthread_mutex_unlock(&g_lock);
    return true;
}

// Deletes the copy of the game files. A place the player chose is forgotten with it, so that a start without it isn't
// taken for a disk that went away; it stays chosen for a setup done now.
static bool delete_game_files(void) {
    std::string was = g_root;
    if (nup_inside_game_files(g_root.c_str())) {  // (the player's own file, moved in there)
        fprintf(stderr, "[launcher] the game files stay: the .nup is inside them\n");
        return false;
    }
    nup_unmount();  // (a .nup is only forgotten: the player's own file)
    if (!rt_remove_game_files(g_root.c_str())) return false;
    if (was == rt_game_dir() && was != RT_GAME_DIR_DEFAULT) {
        rt_set_game_dir("");
        g_settings.game_files_dir[0] = 0;
        settings_save();
        g_root = RT_GAME_DIR_DEFAULT;
        pthread_mutex_lock(&g_lock);
        if (g_dest.empty()) g_dest = was;
        pthread_mutex_unlock(&g_lock);
        saves_tab_set_game_files(rt_game_dir());
        g_file_size.reset(g_root);
    }
    return true;
}

// savagewind setup [<folder>]: sets the game files up from that folder (no folder: builds the game code again from
// the copy already set up), as Set up game files does. 0: the game files are ready; 130: stopped (Ctrl+C). Stopping
// leaves an unfinished copy that status reports and the next setup replaces; quitting ends the compilers (gamebuild.c).
extern "C" int launcher_setup_cli(const char *root, const char *src, const char *to, bool json) {
    g_root = root;
    if (to && !choose_place(to)) { fprintf(cli_out, "savagewind setup: the game files can't go in %s\n", to); return 2; }
    saves_tab_set_game_files(root);
    g_src = src ? src : "";
    g_busy = true;
    cli_catch_stop();
#ifndef SW_METAL
    // The device first, as the start screen has one: without it the precompile translated the global memory shaders
    // for no device's switches and built no pipelines, precompiled.txt said so, and the first start precompiled again
    // (a start past the start screen played on them: frames of 1-2 s as they were translated again).
    if (shader_precompile_available() && !getenv("SAVAGEWIND_PRECOMPILE_NO_PIPELINES") && !ui_window_init_cli())
        fprintf(stderr, "[launcher] no display: shaders precompiled without a device (the first start finishes them)\n");
#endif
    pthread_t t;
    pthread_create(&t, NULL, extract_thread, NULL);
    std::string last_job;
    int last_pct = -1;
    const char *last_stage = "";
    for (bool busy = true; busy;) {
        if (cli_stop_requested()) {
            stop_precompiling(NULL);
            const char *stopped = tr("Stopped. Set up again to finish.");
            if (json) fprintf(cli_out, "{\"event\":\"done\",\"ok\":false,\"stopped\":true,\"message\":\"Stopped\",\"hint\":\"\"}\n");
            else fprintf(cli_out, "%s\n", stopped);
            fflush(cli_out);
            exit(130);
        }
        pthread_mutex_lock(&g_lock);
        busy = g_busy;
        std::string job = g_job;
        pthread_mutex_unlock(&g_lock);
        int pct = (int)(extract_progress() * 100);
        const char *stage = setup_stage();
        if (busy && (job != last_job || pct != last_pct || stage != last_stage)) {
            if (json) {
                fprintf(cli_out, "{\"event\":\"progress\",\"stage\":\"%s\",\"percent\":%d", stage, pct);
                if (!strcmp(stage, "copy")) fprintf(cli_out, ",\"done\":%llu,\"total\":%llu", (unsigned long long)g_done, (unsigned long long)g_total);
                fprintf(cli_out, ",\"step\":");
                cli_str(job);
                fprintf(cli_out, ",\"text\":");
                cli_str(tr(job.c_str()));
                fprintf(cli_out, "}\n");
            } else if (job != last_job) fprintf(cli_out, "%s\n", tr(job.c_str()));
            fflush(cli_out);
            last_job = job, last_pct = pct, last_stage = stage;
        }
        if (busy) SDL_Delay(250);
    }
    pthread_join(t, NULL);
    std::string why = check_game_files(g_root);
    bool ok = why.empty() && !g_job_failed;
    if (json) {
        fprintf(cli_out, "{\"event\":\"done\",\"ok\":%s,\"message\":", ok ? "true" : "false");
        cli_str(g_job);
        fprintf(cli_out, ",\"hint\":");
        cli_str(g_job_hint);
        fprintf(cli_out, ",\"text\":");
        cli_str(tr(g_job.c_str()));
        fprintf(cli_out, "}\n");
    } else {
        fprintf(cli_out, "%s\n", tr(g_job.c_str()));
        if (!g_job_hint.empty()) fprintf(cli_out, "%s\n", tr(g_job_hint.c_str()));
    }
    fflush(cli_out);
#if defined(_WIN32) || defined(__linux__)
    plat_exit_status = ok ? 0 : 1;  // (with a graphics device up, the exit goes through plat_terminate)
#endif
    return ok ? 0 : 1;
}

// savagewind convert-nup [<file.nup> | <folder>] [--delete-folder] and unpack-nup: what the game files page does. 0: done;
// 130: stopped (Ctrl+C), and nothing has changed.
extern "C" int launcher_convert_cli(const char *root, const char *to, bool back, bool delete_folder, bool yes, bool json) {
    g_root = root;
    saves_tab_set_game_files(root);
    std::string why = check_copied_files(g_root), file;
    bool mounted = gf_mounted((g_root + "/romfs").c_str()), dlc = rt_dlc_check(root).state == RT_DLC_READY, ran = false;
    cli_catch_stop();
    if (!why.empty()) set_job(why, true);
    else if (back && !mounted) set_job("The game isn't played from a NUP file", true);
    else if (!back && mounted) set_job("The game is played from the NUP file now.", true, plain_text(nup_mount_path()));
    else {
        std::string dir = to && is_dir(to) ? to : "";
        if (!back) file = to && dir.empty() ? to : nup_new_file(dir.empty() ? nup_default_dir() : dir, dlc);
        size_t sl = file.find_last_of("/\\");
        if (room_for_nup(back ? absolute_path(g_root) : sl == std::string::npos ? "." : file.substr(0, sl + 1), back ? (folder_kept() ? 0 : dlc ? 16.6 : 15.2) : nup_file_gb(dlc))) {
            ran = true;
            pthread_t t = start_converting(file);
            std::string last_job;
            int last_pct = -1;
            for (bool busy = true; busy;) {
                if (cli_stop_requested()) g_conv_cancel = true;
                pthread_mutex_lock(&g_lock);
                busy = g_busy;
                std::string job = g_job;
                pthread_mutex_unlock(&g_lock);
                int left, pct = (int)(conv_progress(&left) * 100);
                static const char *const stage[] = {"check", "pack", "unpack", "read", "compare"};
                if (busy && (job != last_job || pct != last_pct)) {
                    if (json) {
                        fprintf(cli_out, "{\"event\":\"progress\",\"stage\":\"%s\",\"percent\":%d,\"done\":%llu,\"total\":%llu,\"step\":", stage[g_conv_step],
                                pct, (unsigned long long)g_done, (unsigned long long)g_total);
                        cli_str(job);
                        fprintf(cli_out, ",\"text\":");
                        cli_str(tr(job.c_str()));
                        fprintf(cli_out, "}\n");
                    } else if (job != last_job) fprintf(cli_out, "%s\n", tr(job.c_str()));
                    fflush(cli_out);
                    last_job = job, last_pct = pct;
                }
                if (busy) SDL_Delay(100);
            }
            pthread_join(t, NULL);
        }
    }
    bool ok = ran && g_conv_ok, stopped = ran && !ok && g_conv_cancel;
    if (ok && !back && delete_folder) {
        uint64_t freed = 0;
        nup_folder_freed(root, NULL, &freed);
        if (folder_only_copy(freed) && !yes) {
            set_job("The game is played from the NUP file now.", false, tr("The extracted copy is still there.") + std::string(" ") +
                    tr("This may be your only extracted copy of the game. If you delete it, the NUP file becomes the only one.") + " (--yes)");  // i18n-skip
        } else ok = delete_extracted_copy();
    }
    if (json) {
        fprintf(cli_out, "{\"event\":\"done\",\"ok\":%s,\"stopped\":%s,\"file\":", ok ? "true" : "false", stopped ? "true" : "false");
        cli_str(file);
        fprintf(cli_out, ",\"message\":");
        cli_str(g_job);
        fprintf(cli_out, ",\"hint\":");
        cli_str(g_job_hint);
        fprintf(cli_out, ",\"text\":");
        cli_str(trv(g_job));
        fprintf(cli_out, "}\n");
    } else {
        fprintf(cli_out, "%s\n", trv(g_job).c_str());
        if (!g_job_hint.empty()) fprintf(cli_out, "%s\n", trv(g_job_hint).c_str());
        if (ok && !back) fprintf(cli_out, "%s\n", file.c_str());
    }
    fflush(cli_out);
    return ok ? 0 : stopped ? 130 : 1;
}

// savagewind verify: every check there is, in full - the files and their version, every RomFS file and byte, the
// movies, the game code and the DLC read through. 0: all fine.
extern "C" int launcher_verify_cli(const char *root, bool json) {
    g_root = root;
    std::string files = check_copied_files(g_root), id, romfs, version;
    const GameVersion *v = nso_build_id(g_root + "/exefs/main", &id) ? main_version(id) : NULL;
    if (v) version = v->name;
    if (files.empty() && v) romfs = check_romfs(g_root + "/romfs", *v);
    bool movies = files.empty() && movies_complete(g_root + "/romfs");
    bool code = gamelib_present(root);
    RtDlcCheck dc = rt_dlc_verify(root);
    std::string dlc_head, dlc_hint;
    bool dlc_ok = dc.state == RT_DLC_NONE || dc.state == RT_DLC_READY;
    if (!dlc_ok) dlc_problem_text(dc, &dlc_head, &dlc_hint);
    bool ok = files.empty() && v && romfs.empty() && movies && code && dlc_ok;
    if (json) {
        fprintf(cli_out, "{\"ok\":%s,\"version\":", ok ? "true" : "false");
        cli_str(version);
        fprintf(cli_out, ",\"files\":");
        cli_str(files);
        fprintf(cli_out, ",\"romfs\":");
        cli_str(romfs);
        fprintf(cli_out, ",\"movies\":%s,\"game_code\":%s,\"dlc\":\"%s\",\"dlc_problem\":", movies ? "true" : "false",
                code ? "true" : "false", rt_dlc_state_name(dc.state));
        cli_str(dlc_head);
        fprintf(cli_out, "}\n");
    } else {
        // (terminal text: English, as the log; one fprintf a row)
        std::string game = files.empty() ? version : tr(files.c_str());
        std::string dlc = dlc_ok ? rt_dlc_state_name(dc.state) : dlc_head + (dlc_hint.empty() ? "" : " - " + dlc_hint);
        fprintf(cli_out, "%-12s %s: %s\n", "Game files", files.empty() ? "ok" : "PROBLEM", game.c_str());
        if (files.empty()) {
            fprintf(cli_out, "%-12s %s%s%s\n", "RomFS", romfs.empty() ? "ok" : "PROBLEM", romfs.empty() ? "" : ": ", romfs.c_str());
            fprintf(cli_out, "%-12s %s\n", "Movies", movies ? "ok" : "PROBLEM: some are missing");
        }
        fprintf(cli_out, "%-12s %s\n", "Game code", code ? "ok" : "PROBLEM: not built for this version (savagewind setup)");
        fprintf(cli_out, "%-12s %s: %s\n", "DLC", dlc_ok ? "ok" : "PROBLEM", dlc.c_str());
    }
    fflush(cli_out);
    return ok ? 0 : 1;
}

// savagewind status: whether the game files are set up and the game code built, their version and the DLC.
// 0: ready to play.
extern "C" int launcher_status_cli(const char *root, bool json) {
    g_root = root;
    std::string why = check_game_files(g_root), id, version;
    if (nso_build_id(g_root + "/exefs/main", &id))
        if (const GameVersion *v = main_version(id)) version = v->name;
    RtDlcCheck dlc = rt_dlc_check(root);
    const char *dlc_state = rt_dlc_state_name(dlc.state);
    if (json) {
        fprintf(cli_out, "{\"ready\":%s,\"problem\":", why.empty() ? "true" : "false");
        cli_str(why);
        fprintf(cli_out, ",\"game_files\":");
        cli_str(root);
        fprintf(cli_out, ",\"version\":");
        cli_str(version);
        fprintf(cli_out, ",\"main_build_id\":");
        cli_str(id);
        fprintf(cli_out, ",\"dlc\":");
        cli_str(dlc_state);
        fprintf(cli_out, ",\"nup\":");
        cli_str(nup_mount_path());
        fprintf(cli_out, ",\"savage_wind\":");
        cli_str(rt_version());
        fprintf(cli_out, "}\n");
    } else {
        fprintf(cli_out, "Savage Wind %s\n", rt_version());
        fprintf(cli_out, "Game files:  %s\n", root);
        if (*nup_mount_path()) fprintf(cli_out, "NUP file:    %s\n", nup_mount_path());
        fprintf(cli_out, "Version:     %s\n", version.empty() ? "-" : version.c_str());
        fprintf(cli_out, "DLC:         %s\n", dlc_state);
        fprintf(cli_out, "Ready:       %s\n", why.empty() ? "yes" : why.c_str());
    }
    return why.empty() ? 0 : 1;
}

// savagewind delete --yes: what Delete game files does (the copy and the game code built from it; never the saves).
extern "C" int launcher_delete_cli(const char *root) {
    g_root = root;
    struct stat st;
    if (stat(root, &st) != 0) {
        fprintf(cli_out, "No game files to delete.\n");
        return 0;
    }
    double gb = rt_game_files_size(root) / 1e9;
    bool ok = delete_game_files();
    fprintf(cli_out, ok ? "Deleted the game files (%.1f GB).\n" : "The game files couldn't be deleted (%.1f GB).\n", gb);
    if (!ok && nup_inside_game_files(root)) {
        set_nup_inside();
        fprintf(cli_out, "%s\n%s\n", tr(g_job.c_str()), tr(g_job_hint.c_str()));
    }
    return ok ? 0 : 1;
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static std::string trim_folder_path(const char *s) {
    std::string p = s ? s : "";
    while (!p.empty() && (p.front() == ' ' || p.front() == '\t' || p.front() == '\r' || p.front() == '\n')) p.erase(p.begin());
    while (!p.empty() && (p.back() == ' ' || p.back() == '\t' || p.back() == '\r' || p.back() == '\n')) p.pop_back();
    if (p.size() >= 2 && ((p.front() == '"' && p.back() == '"') || (p.front() == '\'' && p.back() == '\'')))
        p = p.substr(1, p.size() - 2);
    return p;
}

// Changing the selected folder invalidates any result from the previous setup.
static void select_game_folder(const std::string &path) {
    pthread_mutex_lock(&g_lock);
    g_src = path;
    if (!g_busy) {
        g_job.clear();
        g_job_hint.clear();
        g_job_failed = false;
    }
    pthread_mutex_unlock(&g_lock);
}

static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files) {
        const char *err = SDL_GetError();
        if (err && err[0]) fprintf(stderr, "[launcher] folder dialog error: %s\n", err);
        set_job("Folder picker failed to open", true, "Type or paste the folder path below instead.");
        return;
    }
    if (!files[0]) return;
    select_game_folder(files[0]);
}

static void select_place(const std::string &parent) {
    if (choose_place(parent)) set_job("");
    else set_job("That place can't be used for the game files", true,
                 "Choose a folder that exists, with a short path, on a disk that is connected. Savage Wind makes its own folder in it.");
}

static void SDLCALL picked_nup(void *, const char *const *files, int) {
    if (!files) {
        set_job("File picker failed to open", true, "Type or paste the path of the .nup file below instead.");
        return;
    }
    if (files[0]) select_game_folder(files[0]);
}

static void SDLCALL picked_place(void *, const char *const *files, int) {
    if (!files) {
        set_job("Folder picker failed to open", true, "Type or paste the folder path below instead.");
        return;
    }
    if (files[0]) select_place(files[0]);
}

// The folder for a new .nup ("": where the game files are)
static bool g_nup_ask;
static std::string g_nup_dir;
static void select_nup_dir(const std::string &dir) {
    if (!dir.empty() && (!is_dir(dir) || path_inside(dir, g_root))) {
        set_nup_dir_refused();
        return;
    }
    g_nup_dir = dir.empty() ? "" : absolute_path(dir);
    set_job("");
}
static void SDLCALL picked_nup_dir(void *, const char *const *files, int) {
    if (!files) set_job("Folder picker failed to open", true, "Type or paste the folder path below instead.");
    else if (files[0]) select_nup_dir(files[0]);
}

// ------------------------------------------------------------------ the user's own Nintendo fonts (not shipped)
// runtime/hle/pl.c loads fonts/ first, else a close substitute (Hiragino Sans). Import copies recognized files only.
static const char *FONT_STD[] = {"nintendo_udsg-r_std_003.bfttf", "nintendo_udsg-r_std_003.ttf",
                                 "nintendo_udsgr_std_003.ttf", "nintendo_udsgr_std_003.bfttf"};
static const char *FONT_EXT[] = {"nintendo_ext_003.bfttf", "nintendo_ext_003.ttf"};
static std::vector<std::string> g_font_picks;
static std::string g_font_msg;

static bool have_font(const char *const *names, int n) {
    for (int i = 0; i < n; i++)
        if (file_exists(std::string("fonts/") + names[i])) return true;
    return false;
}

static void SDLCALL picked_fonts(void *, const char *const *files, int) {
    if (!files) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; files[i]; i++) g_font_picks.push_back(files[i]);
    pthread_mutex_unlock(&g_lock);
}

static void import_fonts() {
    pthread_mutex_lock(&g_lock);
    std::vector<std::string> picks;
    picks.swap(g_font_picks);
    pthread_mutex_unlock(&g_lock);
    if (picks.empty()) return;
    mkdir("fonts", 0755);
    int ok = 0, skipped = 0;
    for (auto &src : picks) {
        // (the file dialog's paths have backslashes on Windows: the name is what follows either kind of separator)
        std::string base = src.substr(src.find_last_of("/\\") + 1), low = base;
        for (auto &c : low) c = (char)tolower(c);
        bool known = false;
        for (auto n : FONT_STD) known |= low == n;
        for (auto n : FONT_EXT) known |= low == n;
        if (!known) { skipped++; continue; }
        FILE *in = fopen(src.c_str(), "rb"), *out = fopen(("fonts/" + low).c_str(), "wb");
        if (in && out) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            ok++;
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    char m[300];
    if (skipped) snprintf(m, sizeof m, tr("%d font file(s) imported, %d not recognized. Used from the next game start."), ok, skipped);
    else snprintf(m, sizeof m, tr("%d font file(s) imported. Used from the next game start."), ok);
    g_font_msg = m;
}

static void remove_fonts() {
    for (auto n : FONT_STD) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_EXT) unlink((std::string("fonts/") + n).c_str());
    g_font_msg = tr("Imported fonts removed: the substitute font is used.");
}

// ------------------------------------------------------------------ screen
// SWMM+'s layout and look (ui_theme.h): a header with the name, a sidebar of pages - Home, Game files, Saves, Mods, the
// settings pages (runtime/ui/menu.mm draws those, as in the in-game menu), General at the bottom - the page, and a
// status bar.
static ImFont *g_font_title, *g_font_menu, *g_font_small;
static UiFonts g_ui;           // (g_font_small: its body, g_font_menu: its semibold, g_font_title: its bold)
static float g_layout_u = 2;   // the layout unit of the last frame (the fonts are built for it)
static bool g_theme_fonts;     // the fonts are ui_theme.h's (else Fira Sans: never built again for another unit)
enum Page { MAIN, SETTINGS, SETUP };  // the page's kind: Home, a settings page (runtime/ui/menu.mm), Game files
enum { NAV_HOME = -10, NAV_FILES = -11, NAV_GENERAL = -12 };  // the start screen's own pages (settings pages: menu.mm's ids)
static int g_refocus = MAIN;  // (unused since the sidebar: kept for the older pages' code)

// A big menu line: gold + a marker when focused / hovered (keyboard, gamepad or mouse), grey when disabled
static bool g_menu_small;  // sub pages: buttons in the small font
int menu_settings_pages(UiNavPage *out, int max);                                                    // menu.mm
int menu_page_goto_take(void);  // menu.mm: the page a result of the Search page opens, or -999
void menu_page_draw(int id, float scale, ImFont *font, ImFont *font_big, ImFont *font_semi, bool enter, bool game_running,  // menu.mm
                    void (*before)(int id, float scale));
void menu_tabs_focus(bool first_tab);

// SWMM+, the mod manager: found where its installers put it (an SWMM+ folder in the data folder or beside it - a portable copy;
// Programs\SWMM for the user; Program Files\SWMM), or SAVAGEWIND_SWMM (test). Not found: Home offers its download page.
#define SWMM_RELEASES_URL "https://github.com/Revivedx/SWMMPlus/releases"
static std::string swmm_find(bool now_ = false) {
    static uint64_t next;
    static std::string found;
    uint64_t now = SDL_GetTicks();
    if (now < next && !now_) return found;  // (looked again every few seconds: installed while this screen is open)
    next = now + 3000;
    found.clear();
    std::vector<std::string> c;
    if (const char *e = getenv("SAVAGEWIND_SWMM")) c.push_back(e);
    std::string root = rt_data_root();
    // (a portable copy beside Savage Wind's own folder: <parent>/SWMM+ next to <parent>/Savage Wind)
    std::string parent = root.substr(0, root.find_last_of("/\\") == std::string::npos ? 0 : root.find_last_of("/\\"));
#ifdef _WIN32
    c.push_back(root + "/SWMM+/swmm.exe");
    if (!parent.empty()) c.push_back(parent + "/SWMM+/swmm.exe");
    if (const char *la = getenv("LOCALAPPDATA")) c.push_back(std::string(la) + "/Programs/SWMM/swmm.exe");
    if (const char *pf = getenv("ProgramFiles")) c.push_back(std::string(pf) + "/SWMM/swmm.exe");
#else
    c.push_back(root + "/SWMM+/swmm");
    if (!parent.empty()) c.push_back(parent + "/SWMM+/swmm");
    if (const char *h = getenv("HOME")) c.push_back(std::string(h) + "/.local/bin/swmm");
    c.push_back("/usr/local/bin/swmm");
    c.push_back("/usr/bin/swmm");
#endif
    for (const std::string &p : c)
        if (file_exists(p)) { found = p; break; }
    return found;
}

// Opens SWMM+ on its own (its Launch starts Savage Wind with the mods, straight into the game: runtime/main.c
// SWMM_LAUNCHED): a program of its own that stays when Configuration closes (platform.h plat_start_program); a portable
// copy (its config folder beside it) keeps its settings there. True when it started.
static bool swmm_start(const std::string &exe) {
    std::string dir = exe.substr(0, exe.find_last_of("/\\"));
    bool portable = is_dir(dir + "/config");
    const char *argv[] = {exe.c_str(), portable ? "--portable" : NULL, NULL};  // (i18n-skip: an argument)
    bool ok = plat_start_program(argv);
    fprintf(stderr, "[launcher] %s SWMM+ (%s)\n", ok ? "started" : "couldn't start", exe.c_str());
    return ok;
}

// Going to SWMM+ closes Configuration (only one of the two edits the settings at a time; the mods deployed there load
// with Play here, or with SWMM+'s own Launch): a SWMM+ button asks first. g_swmm_ask: the SWMM+ to open once the player says yes.
static std::string g_swmm_ask, g_swmm_error;
static std::string swmm_settings_path(const std::string &exe);
static void swmm_setup_folder(const std::string &file, bool take_over);
static void swmm_question(float s) {
    if (g_swmm_ask.empty()) return;
    if (!ImGui::IsPopupOpen("##to_swmm")) ImGui::OpenPopup("##to_swmm");
    float u = s * 2;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 440 * u), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22 * u, 18 * u));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(UI_RAISED));
    bool open = ImGui::BeginPopupModal("##to_swmm", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                          ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!open) return;
    ImGui::PushFont(g_ui.semibold);
    ImGui::SetWindowFontScale(16.0f / 14);
    ImGui::TextUnformatted(tr("Open SWMM+?"));
    ImGui::SetWindowFontScale(1);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 4 * u));
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_TEXT_DIM), "%s",
                       tr("Savage Wind Configuration will close and SWMM+ will open. Add or change your mods there; Play "
                          "here loads them."));
    if (!g_swmm_error.empty()) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_RED), "%s", g_swmm_error.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 10 * u));
    const char *yes = tr("Open SWMM+"), *no = tr("Cancel");
    float bw_yes = ImGui::CalcTextSize(yes).x + 32 * u, bw_no = ImGui::CalcTextSize(no).x + 24 * u;
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw_yes - bw_no - 8 * u);
    bool cancel = ui_button(no, UI_BTN_SECONDARY, u, NULL, ImVec2(bw_no, 32 * u));
    ImGui::SameLine(0, 8 * u);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    bool go = ui_button(yes, UI_BTN_PRIMARY, u, ICON_EXTERNAL, ImVec2(bw_yes, 32 * u)) || getenv("SAVAGEWIND_LAUNCHER_SWMM_GO");
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) cancel = true;
    if (go && !cancel) {
        settings_save();
        swmm_setup_folder(swmm_settings_path(g_swmm_ask), true);  // (SWMM+ manages this folder)
        if (swmm_start(g_swmm_ask)) {
            fprintf(stderr, "[launcher] Configuration closes for SWMM+\n");
            exit(0);
        }
        g_swmm_error = tr("SWMM+ couldn't be started.");
    }
    if (cancel) g_swmm_ask.clear(), g_swmm_error.clear(), ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Install SWMM+ (Home, the Mods page): a question first - SWMM+ is a program of its own, by Savage Wind's creator, and
// mods can break the game - then SWMM+'s own installer from its latest release (install.ps1: the user's Programs\SWMM;
// install.sh: ~/.local/share/swmm, ~/.local/bin/swmm), run hidden while a dialog waits for it. Installed, SWMM+ is set up
// for this folder - its settings.yml names this savagewind.exe, written only when it has none - and Configuration starts
// again, which then finds it. macOS: its download page (the installer covers Windows and Linux). SAVAGEWIND_SWMM_INSTALL
// (test): the installer's command line instead.
#define SWMM_LATEST "https://github.com/Revivedx/SWMMPlus/releases/latest/download/"  // (i18n-skip: a URL)
enum { SWMM_INSTALL_NONE, SWMM_INSTALL_ASK, SWMM_INSTALL_RUNNING, SWMM_INSTALL_FAILED };
static int g_swmm_install;
static PlatProc g_swmm_proc;
static uint64_t g_swmm_started;

// ---- SWMM+'s mods with Play
// SWMM+ deploys the mods turned on in it into one merged folder (switch_config: deploy_config: output in its
// settings.yml, laid out for Savage Wind) and names them in savagewind-mods.txt there (runtime/mods.c). Its Launch
// starts Savage Wind with that folder as SAVAGEWIND_ROMFS_OVERLAY; Play does the same, so SWMM+ is opened only to add
// or change mods. Mods turned off in SWMM+: its list names none, and Play loads none.
static std::string swmm_settings_path(const std::string &exe) {
    std::string dir = exe.substr(0, exe.find_last_of("/\\"));
    if (is_dir(dir + "/config")) return dir + "/config/settings.yml";  // (a portable copy: its settings beside it)
#ifdef _WIN32
    const char *ad = getenv("APPDATA");
    return ad && *ad ? std::string(ad) + "\\SWMM\\settings.yml" : "";  // (i18n-skip: a path)
#else
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) return std::string(x) + "/SWMM/settings.yml";  // (i18n-skip: a path)
    return h && *h ? std::string(h) + "/.config/SWMM/settings.yml" : "";  // (i18n-skip: a path)
#endif
}

// switch_config: deploy_config: output in SWMM+'s settings.yml ("" when unset), in the block layout SWMM+ writes
static std::string swmm_deploy_dir(const std::string &file) {
    FILE *f = file.empty() ? NULL : fopen(file.c_str(), "rb");
    if (!f) return "";
    char line[4096];
    int depth = 0;  // 1: inside switch_config, 2: inside its deploy_config
    std::string out;
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        size_t ind = l.find_first_not_of(' ');
        if (ind == std::string::npos || l[ind] == '#') continue;
        std::string key = l.substr(ind);
        if (ind == 0) depth = key == "switch_config:" ? 1 : 0;  // (i18n-skip: a key)
        else if (depth >= 1 && ind == 2) depth = key == "deploy_config:" ? 2 : 1;  // (i18n-skip: a key)
        else if (depth == 2 && ind == 4 && !key.compare(0, 7, "output:")) {  // (i18n-skip: a key)
            std::string v = key.substr(7), s;
            v.erase(0, v.find_first_not_of(' '));
            if (v.size() >= 2 && v[0] == '\'' && v.back() == '\'') {  // ('' is one quote)
                for (size_t i = 1; i + 1 < v.size(); i++) {
                    s += v[i];
                    if (v[i] == '\'' && v[i + 1] == '\'') i++;
                }
                v = s;
            } else if (v.size() >= 2 && v[0] == '"' && v.back() == '"') {  // (\\ is one backslash)
                for (size_t i = 1; i + 1 < v.size(); i++) {
                    if (v[i] == '\\' && i + 2 < v.size()) i++;
                    s += v[i];
                }
                v = s;
            } else if (v == "null" || v == "~")  // (i18n-skip: YAML)
                v.clear();
            out = v;
            break;
        }
    }
    fclose(f);
    return out;
}

// The mods SWMM+ deployed for this game: its folder and their names (none: no SWMM+, nothing deployed, or all off)
struct SwmmMods {
    std::string dir;
    std::vector<std::string> names;
};
static SwmmMods swmm_mods_read(const std::string &exe) {
    SwmmMods m;
    std::string dir = exe.empty() ? "" : swmm_deploy_dir(swmm_settings_path(exe));
    FILE *f = dir.empty() ? NULL : fopen((dir + "/savagewind-mods.txt").c_str(), "rb");  // (i18n-skip: a file)
    if (!f) return m;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && isspace((unsigned char)l.back())) l.pop_back();
        size_t a = l.find_first_not_of(' ');
        if (a == std::string::npos || l[a] == '#') continue;
        l = l.substr(a);
        size_t cut = std::min(l.find(" ("), l.find(" ["));  // (its name and version: "Linkle Mod 1.0.1 (packaged) [...]")
        if (cut != std::string::npos) l.resize(cut);
        m.names.push_back(l);
    }
    fclose(f);
    if (!m.names.empty()) m.dir = dir;
    return m;
}
static const SwmmMods &swmm_mods(void) {  // (looked at again every few seconds: changed in SWMM+ while this is open)
    static uint64_t next;
    static SwmmMods m;
    uint64_t now = SDL_GetTicks();
    if (now >= next) next = now + 5000, m = swmm_mods_read(swmm_find());
    return m;
}

// (runtime/ui/mods_tab.mm, Configuration's Mods page) the folder SWMM+ deployed its mods to, "" when none
extern "C" const char *launcher_swmm_mods_dir(void) { return swmm_mods().dir.c_str(); }

// (runtime/main.c, before each boot) the mods SWMM+ deployed, for this run, as its Launch gives them. A run SWMM+
// started has them already, and an overlay set by hand stays.
extern "C" void launcher_swmm_mods_apply(void) {
    static bool ours;  // SAVAGEWIND_ROMFS_OVERLAY was set here, at an earlier boot of this process
    const char *cur = getenv("SAVAGEWIND_ROMFS_OVERLAY");
    if (cur && *cur && !ours) return;
    SwmmMods m = g_settings.swmm_mods ? swmm_mods_read(swmm_find(true)) : SwmmMods();  // (off on the Mods page: none)
    if (m.dir.empty()) {
        if (ours) unsetenv("SAVAGEWIND_ROMFS_OVERLAY"), ours = false;
        return;
    }
    ours = setenv("SAVAGEWIND_ROMFS_OVERLAY", m.dir.c_str(), 1) == 0;
    fprintf(stderr, "[launcher] SWMM+'s mods with this run: %d (%s)\n", (int)m.names.size(), m.dir.c_str());
}

// This Savage Wind's program, as SWMM+ is to start it (a Linux AppImage: the AppImage, not its mounted inside)
static std::string swmm_game_exe(void) {
    if (const char *ai = getenv("APPIMAGE"); ai && *ai) return ai;
    char exe[4096];
    return plat_exe_path(exe, sizeof exe) ? exe : "";
}

// SWMM+'s settings (file: swmm_settings_path - its config folder, %APPDATA%\SWMM on Windows, $XDG_CONFIG_HOME/SWMM or
// ~/.config/SWMM elsewhere) name this Savage Wind (savage_wind.executable; SWMM+ fills in the rest itself when it
// starts, from the game files beside it): a new file with that alone, or, in one SWMM+ already wrote, its empty
// "executable: null" filled in (or the entry or the section added when there is none). take_over (SWMM+ opened from
// this Configuration): another Savage Wind it names becomes this one, so SWMM+ manages the folder it was opened from
// (a folder moved or deleted showed "Savage Wind isn't set up", another one got the mods); installing keeps it.
static bool swmm_same_exe(std::string v, const std::string &exe) {
    if (v.size() >= 2 && v.front() == '\'' && v.back() == '\'') {  // (YAML single quotes: a quote doubled)
        std::string u;
        for (size_t i = 1; i + 1 < v.size(); i++) { u += v[i]; if (v[i] == '\'' && v[i + 1] == '\'') i++; }
        v = u;
    } else if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    if (v.size() != exe.size()) return false;
    for (size_t i = 0; i < v.size(); i++) {
        char a = v[i] == '\\' ? '/' : v[i], b = exe[i] == '\\' ? '/' : exe[i];
#ifdef _WIN32
        a = (char)tolower((unsigned char)a), b = (char)tolower((unsigned char)b);
#endif
        if (a != b) return false;
    }
    return true;
}
static void swmm_setup_folder(const std::string &file, bool take_over) {
    std::string exe = swmm_game_exe();
    if (file.empty() || exe.empty()) return;
    std::string dir = file.substr(0, file.find_last_of("/\\"));
    std::string quoted;  // (YAML single quotes: backslashes as they are, a quote doubled)
    for (char ch : exe) quoted += ch == '\'' ? std::string("''") : std::string(1, ch);
    static const char key[] = "  executable:";  // (i18n-skip: what SWMM+ writes)
    std::string line = "  executable: '" + quoted + "'", text;  // (i18n-skip: a file)
    if (FILE *f = fopen(file.c_str(), "rb")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
        fclose(f);
    }
    size_t sw = text.compare(0, 12, "savage_wind:") ? text.find("\nsavage_wind:") : 0;  // (i18n-skip: a file)
    std::string out;
    if (sw == std::string::npos)  // (a new file, or one without the section)
        out = text + (text.empty() || text.back() == '\n' ? "" : "\n") + "savage_wind:\n" + line + "\n";  // (i18n-skip)
    else {
        size_t end = text.find('\n', sw + 1), at = std::string::npos;  // (end: the section's name line's; at: the entry's)
        for (size_t p = end; p != std::string::npos && p + 1 < text.size() && text[p + 1] == ' '; p = text.find('\n', p + 1))
            if (!text.compare(p + 1, sizeof key - 1, key)) { at = p; break; }
        if (end == std::string::npos) out = text + "\n" + line + "\n";
        else if (at == std::string::npos) out = text.substr(0, end + 1) + line + "\n" + text.substr(end + 1);
        else {
            size_t eol = text.find('\n', at + 1);
            std::string v = text.substr(at + sizeof key, (eol == std::string::npos ? text.size() : eol) - at - sizeof key);
            while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
            while (!v.empty() && v.front() == ' ') v.erase(0, 1);
            if (swmm_same_exe(v, exe)) return;
            bool named = !v.empty() && v != "null" && v != "~";  // (i18n-skip: YAML's empty values)
            if (named && !take_over) {
                fprintf(stderr, "[launcher] SWMM+ settings kept (they name a Savage Wind already): %s\n", file.c_str());
                return;
            }
            if (named) fprintf(stderr, "[launcher] SWMM+ named another Savage Wind: %s\n", v.c_str());  // (i18n-skip: a log line)
            out = text.substr(0, at + 1) + line + (eol == std::string::npos ? "\n" : text.substr(eol));
        }
    }
    SDL_CreateDirectory(dir.c_str());
    FILE *f = fopen(file.c_str(), "wb");
    if (!f) { fprintf(stderr, "[launcher] couldn't write SWMM+'s settings: %s\n", file.c_str()); return; }
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    fprintf(stderr, "[launcher] SWMM+ set up for %s (%s)\n", exe.c_str(), file.c_str());
}

static bool swmm_install_start(void) {
#if defined(__APPLE__)
    return false;
#else
    std::string log = std::string(rt_data_root()) + "/swmm-install.log";  // (i18n-skip: a file)
    const char *test = getenv("SAVAGEWIND_SWMM_INSTALL");
#ifdef _WIN32
    const char *sys = getenv("SystemRoot");
    std::string ps = std::string(sys && *sys ? sys : "C:\\Windows") + "\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";  // (i18n-skip: a path)
    std::string cmd = test ? test : "irm '" SWMM_LATEST "install.ps1' | iex";  // (i18n-skip: a command)
    const char *argv[] = {ps.c_str(), "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", cmd.c_str(), NULL};  // (i18n-skip)
#else
    std::string cmd = test ? test : "u='" SWMM_LATEST "install.sh'; if command -v curl >/dev/null 2>&1; "  // (i18n-skip)
                                    "then curl --proto '=https' -LsSf \"$u\"; else wget -qO- \"$u\"; fi | sh";  // (i18n-skip)
    const char *argv[] = {"/bin/sh", "-c", cmd.c_str(), NULL};  // (i18n-skip: a command)
#endif
    g_swmm_proc = plat_spawn(argv, log.c_str(), false, false);
    g_swmm_started = SDL_GetTicks();
    fprintf(stderr, "[launcher] SWMM+ installer %s (log: %s)\n", g_swmm_proc ? "started" : "couldn't start", log.c_str());
    return g_swmm_proc != 0;
#endif
}

// Done: SWMM+ set up, and Configuration again (a program of its own, as SWMM+ is: platform.h plat_start_program)
static void swmm_install_finish(void) {
    swmm_setup_folder(swmm_settings_path(swmm_find(true)), false);
    settings_save();
    std::string exe = swmm_game_exe();
    const char *argv[] = {exe.c_str(), "--config", NULL};  // (i18n-skip: an argument)
    if (!exe.empty() && plat_start_program(argv)) {
        fprintf(stderr, "[launcher] SWMM+ installed: Configuration starts again\n");
        exit(0);
    }
    fprintf(stderr, "[launcher] SWMM+ installed; Configuration couldn't start again\n");
    g_swmm_install = SWMM_INSTALL_NONE;  // (SWMM+ is found now: its buttons open it)
}

static void swmm_install_dialog(float s) {
    if (g_swmm_install == SWMM_INSTALL_NONE) return;
    if (!ImGui::IsPopupOpen("##swmm_install")) ImGui::OpenPopup("##swmm_install");
    float u = s * 2;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.85f, 520 * u), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22 * u, 18 * u));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(UI_RAISED));
    bool open = ImGui::BeginPopupModal("##swmm_install", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                               ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!open) return;
    if (g_swmm_install == SWMM_INSTALL_RUNNING) {  // (the installer's end: found where it puts SWMM+, or failed)
        int rc = plat_proc_wait(g_swmm_proc, false);
        if (rc >= 0) {
            fprintf(stderr, "[launcher] SWMM+ installer ended (%d)\n", rc);
            if (rc == 0 && !swmm_find(true).empty()) swmm_install_finish();
            else g_swmm_install = SWMM_INSTALL_FAILED;
        }
    }
    const char *title = g_swmm_install == SWMM_INSTALL_ASK ? tr("Install SWMM+?")
                      : g_swmm_install == SWMM_INSTALL_RUNNING ? tr("Installing SWMM+...") : tr("SWMM+ couldn't be installed");
    ImGui::PushFont(g_ui.semibold);
    ImGui::SetWindowFontScale(16.0f / 14);
    ImGui::TextUnformatted(title);
    ImGui::SetWindowFontScale(1);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 4 * u));
    ImGui::PushTextWrapPos(0);
    ImVec4 dim = ImGui::ColorConvertU32ToFloat4(UI_TEXT_DIM);
    bool cancel = false, go = false, page = false;
    if (g_swmm_install == SWMM_INSTALL_ASK) {
        ImGui::TextColored(dim, "%s", tr("SWMM+ (Savage Wind Mod Manager) is a separate program, made by Savage Wind's "
                                         "creator. It installs BNPs and GameBanana mods, converts Wii U mods and mods made "
                                         "for other Switch versions, and starts the game with them."));
        ImGui::Dummy(ImVec2(0, 4 * u));
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_YELLOW), "%s",
                           tr("Mods change the game: they can break it, crash it or damage your saves. Back up your saves "
                              "first. Before you report a bug, turn your mods off: if it still happens, report it to Savage "
                              "Wind; if a mod causes it, report it on SWMM+'s GitHub page."));
        ImGui::Dummy(ImVec2(0, 4 * u));
        ImGui::TextColored(dim, "%s", tr("Savage Wind Configuration will download the latest SWMM+ from its GitHub page, "
                                         "install it for your user, set it up for this Savage Wind folder, and then open "
                                         "again."));
    } else if (g_swmm_install == SWMM_INSTALL_RUNNING) {
        ImGui::TextColored(dim, "%s", tr("Downloading and installing. Savage Wind Configuration opens again when it's done."));
        ImGui::Dummy(ImVec2(0, 8 * u));
        float t = (float)((SDL_GetTicks() - g_swmm_started) % 1600) / 1600.0f;  // (no size known: a sweep)
        ui_progress(t, ImGui::GetContentRegionAvail().x, u);
    } else {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_RED), "%s",
                           tr("Check your internet connection and try again, or download SWMM+ from its page. "
                              "swmm-install.log in the Savage Wind folder says what went wrong."));
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 10 * u));
    if (g_swmm_install != SWMM_INSTALL_RUNNING) {
        bool ask = g_swmm_install == SWMM_INSTALL_ASK;
        const char *yes = ask ? tr("Install SWMM+") : tr("Download page"), *no = tr("Cancel");
        float bw_yes = ImGui::CalcTextSize(yes).x + 44 * u, bw_no = ImGui::CalcTextSize(no).x + 24 * u;
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw_yes - bw_no - 8 * u);
        cancel = ui_button(no, UI_BTN_SECONDARY, u, NULL, ImVec2(bw_no, 32 * u));
        ImGui::SameLine(0, 8 * u);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        bool b = ui_button(yes, UI_BTN_PRIMARY, u, ask ? ICON_DOWNLOAD : ICON_EXTERNAL, ImVec2(bw_yes, 32 * u)) ||
                 (ask && getenv("SAVAGEWIND_LAUNCHER_SWMM_GO"));
        (ask ? go : page) = b;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) cancel = true;
    }
    if (go && !cancel) {
        settings_save();
        g_swmm_install = swmm_install_start() ? SWMM_INSTALL_RUNNING : SWMM_INSTALL_FAILED;
    }
    if (page) SDL_OpenURL(SWMM_RELEASES_URL);
    if (cancel || page) g_swmm_install = SWMM_INSTALL_NONE, ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// The Install SWMM+ buttons: the question above (macOS: SWMM+'s download page)
static void swmm_install_ask(void) {
#if defined(__APPLE__)
    SDL_OpenURL(SWMM_RELEASES_URL);
#else
    g_swmm_install = SWMM_INSTALL_ASK;
#endif
}

// The Mods page's card about SWMM+ (start screen only): installed - open it; not installed - not needed (mods go in the
// mods folder by hand), but recommended: it converts Wii U mods and mods made for other Switch versions, and installs
// BNPs
static void swmm_card(int id, float scale) {
    if (id != 12) return;
    float u = scale * 2;
    std::string exe = swmm_find();
    ui_card_begin("##swmm", u);
    float inner = ImGui::GetContentRegionAvail().x;
    ImVec2 p = ImGui::GetCursorScreenPos();
    float box = 48 * u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + box, p.y + box), exe.empty() ? IM_COL32(0x23, 0x26, 0x2B, 255) : IM_COL32(0x0F, 0x2A, 0x3D, 255),
                      10 * u);
    ImGui::PushFont(g_ui.body);
    ImGui::SetWindowFontScale(1.6f);
    ImVec2 is = ImGui::CalcTextSize(ICON_PUZZLE);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(p.x + (box - is.x) * 0.5f, p.y + (box - is.y) * 0.5f),
                exe.empty() ? UI_TEXT_DIM : UI_ACCENT_LIGHT, ICON_PUZZLE);
    ImGui::SetWindowFontScale(1);
    ImGui::PopFont();
    const char *btn = exe.empty() ? tr("Install SWMM+") : tr("Open SWMM+");
    float bw = ImGui::CalcTextSize(btn).x + ImGui::CalcTextSize(ICON_DOWNLOAD).x + 44 * u;
    ImGui::SetCursorScreenPos(ImVec2(p.x + box + 16 * u, p.y));
    ImGui::BeginGroup();
    ImGui::PushFont(g_ui.semibold);
    ImGui::SetWindowFontScale(15.0f / 14);
    ImGui::TextUnformatted("SWMM+");  // (i18n-skip: its name)
    ImGui::SetWindowFontScale(1);
    ImGui::PopFont();
    ImGui::SameLine(0, 10 * u);
    if (exe.empty()) {
        ui_pill(tr("Not installed"), UI_TONE_GREY, u);
        ImGui::SameLine(0, 6 * u);
        ui_pill(tr("Recommended"), UI_TONE_BLUE, u);
    } else ui_pill(tr("Installed"), UI_TONE_GREEN, u);
    ImGui::PushTextWrapPos(p.x - ImGui::GetWindowPos().x + inner - bw - 16 * u);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_TEXT_DIM), "%s",
                       tr(exe.empty() ? "Not needed: you can put mods in the mods folder by hand. Recommended, because it "
                                        "converts Wii U mods and mods made for other Switch versions, and installs BNPs."
                                      : "Savage Wind Mod Manager: installs BNPs and GameBanana mods, merges them, and starts "
                                        "the game with them."));
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    float bottom = fmaxf(ImGui::GetCursorScreenPos().y, p.y + box);
    ImGui::SetCursorScreenPos(ImVec2(p.x + inner - bw, p.y + (fmaxf(box, bottom - p.y) - 32 * u) * 0.5f));
    if (ui_button(btn, UI_BTN_PRIMARY, u, exe.empty() ? ICON_DOWNLOAD : ICON_EXTERNAL, ImVec2(bw, 32 * u))) {
        if (exe.empty()) swmm_install_ask();
        else g_swmm_ask = exe;  // (asked first: Configuration closes)
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, bottom));
    ImGui::Dummy(ImVec2(0, 0));
    ui_card_end();
    ImGui::Dummy(ImVec2(0, 8 * u));
}

// ---- Better controllers (Home): Proofeek's Xbox and PlayStation button packs in one click. SWMM+ does the work
// (swmm controllers install|remove|status, app/src/controllers.rs): it downloads the pack from its author's GameBanana
// page, converts it on this PC, keeps its button icons and deploys it, so Play loads it with SWMM+'s other mods. Nothing
// of the packs is shipped (CC BY-NC-ND 4.0). glyphs.c moves the pack's icons to the player's bindings. Without SWMM+,
// Install installs SWMM+ first (Configuration opens again after it).
struct PadPack { const char *key, *name, *page; };
static const PadPack k_pad_packs[2] = {
    {"xbox", "Ultimate Xbox UI", "https://gamebanana.com/mods/373804"},  // (i18n-skip: names and URLs)
    {"ps5", "Ultimate PS5 UI", "https://gamebanana.com/mods/406620"},  // (i18n-skip)
};
enum { BC_NONE, BC_STATUS, BC_INSTALL, BC_REMOVE };
static struct {
    PlatProc proc;
    int job, pack;
    uint64_t next_read;
    float progress;  // (download share, -1: not known yet)
    bool known, installed[2], enabled[2];
    std::string exe, error;
} g_bc;

static std::string bc_log_path(void) { return std::string(rt_data_root()) + "/swmm-controllers.log"; }  // (i18n-skip: a file)

static std::string bc_log_read(void) {
    std::string out;
    FILE *f = fopen(bc_log_path().c_str(), "rb");
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() < (1u << 20)) out.append(buf, n);
    fclose(f);
    return out;
}

static bool bc_start(int job, int pack) {
    std::string exe = swmm_find(true);
    if (exe.empty()) return false;
    swmm_setup_folder(swmm_settings_path(exe), false);  // (SWMM+ knows this Savage Wind)
    const char *verb = job == BC_STATUS ? "status" : job == BC_INSTALL ? "install" : "remove";  // (i18n-skip: arguments)
    std::string dir = exe.substr(0, exe.find_last_of("/\\") == std::string::npos ? 0 : exe.find_last_of("/\\"));
    std::vector<const char *> argv = {exe.c_str()};
    if (is_dir(dir + "/config")) argv.push_back("--portable");  // (i18n-skip: a portable copy, as swmm_open)
    argv.insert(argv.end(), {"controllers", verb});  // (i18n-skip: arguments)
    if (pack >= 0) argv.push_back(k_pad_packs[pack].key);
    argv.push_back(NULL);
    g_bc.proc = plat_spawn(argv.data(), bc_log_path().c_str(), false, false);
    g_bc.job = g_bc.proc ? job : BC_NONE;
    g_bc.pack = pack;
    g_bc.exe = exe;
    g_bc.progress = -1;
    if (job != BC_STATUS) g_bc.error.clear();
    fprintf(stderr, "[launcher] better controllers: %s %s %s\n", verb, pack >= 0 ? k_pad_packs[pack].key : "",
            g_bc.proc ? "started" : "couldn't start");
    return g_bc.proc != 0;
}

// The status JSON ({"ps5": {"installed": true, "enabled": true, ...}, "xbox": {...}})
static void bc_parse_status(const std::string &t) {
    for (int i = 0; i < 2; i++) {
        size_t at = t.find(std::string("\"") + k_pad_packs[i].key + "\"");
        size_t end = at == std::string::npos ? at : t.find('}', at);
        std::string obj = at == std::string::npos ? "" : t.substr(at, end == std::string::npos ? std::string::npos : end - at);
        g_bc.installed[i] = obj.find("\"installed\":true") != std::string::npos;  // (i18n-skip: JSON)
        g_bc.enabled[i] = obj.find("\"enabled\":true") != std::string::npos;  // (i18n-skip: JSON)
    }
    g_bc.known = t.find('{') != std::string::npos;
}

// Each frame on Home: the job's end, its download progress; the status once SWMM+ is found
static void bc_poll(void) {
    if (g_bc.job == BC_NONE) {
        std::string exe = swmm_find();
        if (!exe.empty() && (!g_bc.known || exe != g_bc.exe) && g_bc.error.empty()) bc_start(BC_STATUS, -1);
        return;
    }
    int rc = plat_proc_wait(g_bc.proc, false);
    uint64_t now = SDL_GetTicks();
    if (rc < 0) {
        if (g_bc.job == BC_INSTALL && now >= g_bc.next_read) {  // (the last "progress done total" line)
            g_bc.next_read = now + 250;
            std::string t = bc_log_read();
            size_t at = t.rfind("progress ");  // (i18n-skip: SWMM+'s output)
            unsigned long long done = 0, total = 0;
            if (at != std::string::npos && sscanf(t.c_str() + at + 9, "%llu %llu", &done, &total) == 2 && total)  // (i18n-skip)
                g_bc.progress = (float)((double)done / (double)total);
        }
        return;
    }
    std::string t = bc_log_read();
    int job = g_bc.job;
    g_bc.job = BC_NONE;
    g_bc.proc = 0;
    fprintf(stderr, "[launcher] better controllers: job %d ended (%d)\n", job, rc);
    if (job == BC_STATUS) {
        if (rc == 0) bc_parse_status(t);
        else g_bc.known = true, g_bc.error = "SWMM+ " + std::to_string(rc);  // (i18n-skip: an exit code; an SWMM+ without the command: older)
        return;
    }
    if (rc != 0) {  // (SWMM+'s last line that isn't progress: what went wrong, in English)
        std::string last;
        size_t pos = 0;
        while (pos < t.size()) {
            size_t eol = t.find('\n', pos);
            std::string line = t.substr(pos, (eol == std::string::npos ? t.size() : eol) - pos);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty() && line.compare(0, 9, "progress ")) last = line;  // (i18n-skip: SWMM+'s output)
            pos = eol == std::string::npos ? t.size() : eol + 1;
        }
        g_bc.error = last.empty() ? "SWMM+ " + std::to_string(rc) : last;  // (i18n-skip: an exit code)
    }
    bc_start(BC_STATUS, -1);
}

static void better_controllers_card(float u, float w, bool busy) {
    bc_poll();
    std::string exe = swmm_find();
    ui_card_begin("##controllers", u, w);
    float inner = ImGui::GetContentRegionAvail().x;
    ImVec4 dim = ImGui::ColorConvertU32ToFloat4(UI_TEXT_DIM), muted = ImGui::ColorConvertU32ToFloat4(UI_MUTED);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s", ICON_GAMEPAD);
    ImGui::SameLine(0, 12 * u);
    ImGui::BeginGroup();
    ImGui::PushFont(g_ui.semibold);
    ImGui::TextUnformatted(tr("Better controllers"));
    ImGui::PopFont();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner - 40 * u);
    ImGui::SetWindowFontScale(12.0f / 14);
    ImGui::TextColored(muted, "%s", tr("Xbox and PlayStation button icons for the game's menus and prompts, made by "
                                       "Proofeek. They follow your button bindings."));
    ImGui::SetWindowFontScale(1);
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    ImGui::Dummy(ImVec2(0, 4 * u));
    bool running = g_bc.job == BC_INSTALL || g_bc.job == BC_REMOVE;
    for (int i = 0; i < 2; i++) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x - 16 * u, p.y), ImVec2(p.x + inner + 16 * u, p.y), UI_BORDER);
        ImGui::Dummy(ImVec2(0, 8 * u));
        ImGui::PushID(i);
        bool on = g_bc.installed[i], mine = running && g_bc.pack == i;
        float y0 = ImGui::GetCursorPosY();
        ImGui::BeginGroup();
        ImGui::TextUnformatted(k_pad_packs[i].name);
        if (on) ImGui::SameLine(0, 8 * u), ui_pill(g_bc.enabled[i] ? tr("Installed") : tr("Off in SWMM+"), g_bc.enabled[i] ? UI_TONE_GREEN : UI_TONE_GREY, u);
        ImGui::SetWindowFontScale(12.0f / 14);
        ImGui::TextColored(muted, "%s", tr("by Proofeek, on GameBanana"));
        ImGui::SameLine(0, 6 * u);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT));
        ImGui::TextUnformatted(ICON_EXTERNAL);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemClicked()) SDL_OpenURL(k_pad_packs[i].page);
        ImGui::SetWindowFontScale(1);
        ImGui::EndGroup();
        const char *btn = mine ? tr(g_bc.job == BC_INSTALL ? "Installing..." : "Removing...") : on ? tr("Remove") : tr("Install");
        float bw = ImGui::CalcTextSize(btn).x + 44 * u, y1 = ImGui::GetCursorPosY();
        ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + inner - bw);
        ImGui::SetCursorPosY(y0 + fmaxf(0, (y1 - y0 - 30 * u - ImGui::GetStyle().ItemSpacing.y) * 0.5f));
        bool can = !busy && !running && g_bc.job != BC_STATUS && (exe.empty() || g_bc.known);
        if (ui_button(btn, on ? UI_BTN_SECONDARY : UI_BTN_PRIMARY, u, on ? ICON_TRASH : ICON_DOWNLOAD, ImVec2(bw, 30 * u), can)) {
            if (exe.empty()) swmm_install_ask();
            else bc_start(on ? BC_REMOVE : BC_INSTALL, i);
        }
        ImGui::SetCursorPosY(fmaxf(y1, ImGui::GetCursorPosY()));
        if (mine && g_bc.job == BC_INSTALL) {
            ImGui::Dummy(ImVec2(0, 2 * u));
            float t = g_bc.progress >= 0 ? g_bc.progress : (float)((SDL_GetTicks() % 1600) / 1600.0);
            ui_progress(t, inner, u);
        }
        ImGui::Dummy(ImVec2(0, 4 * u));
        ImGui::PopID();
    }
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner);
    ImGui::SetWindowFontScale(12.0f / 14);
    if (!g_bc.error.empty()) {
        char t[700];
        snprintf(t, sizeof t, tr("Couldn't finish: %s"), g_bc.error.c_str());
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_RED), "%s", t);
    }
    if (exe.empty())
        ImGui::TextColored(dim, "%s", tr("Install sets up SWMM+ first, the mod manager that installs the packs; then "
                                         "Configuration opens again and you press Install once more."));
    else if (!g_settings.swmm_mods && (g_bc.installed[0] || g_bc.installed[1]))
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_YELLOW), "%s",
                           tr("SWMM+'s mods are off on the Mods page, so Play doesn't load the pack."));
    ImGui::TextColored(muted, "%s", tr("Downloaded from the author's GameBanana page and converted on your PC by SWMM+: "
                                       "nothing of them comes with Savage Wind. Licence: CC BY-NC-ND 4.0."));
    ImGui::SetWindowFontScale(1);
    ImGui::PopTextWrapPos();
    ui_card_end();
}

// The start screen's own part of a settings page (menu.mm page_frame): Mods' SWMM+ card, Better controllers at the
// top of Controls (once the game files are set up: g_bc_ready, set by the main loop with g_bc_busy)
static bool g_bc_ready, g_bc_busy;
static void page_before(int id, float scale) {
    swmm_card(id, scale);
    if (id != 8 || !g_bc_ready) return;
    better_controllers_card(scale * 2, 0, g_bc_busy);
    ImGui::Dummy(ImVec2(0, 8 * scale * 2));
}

// The mods turned on in the Mods page (runtime/mods.h), counted again every few seconds
static int mods_enabled_count(void) {
    static uint64_t next;
    static int count;
    uint64_t now = SDL_GetTicks();
    if (now < next) return count;
    next = now + 5000;
    ModList list;
    count = 0;
    if (mods_scan(NULL, &list, false)) {
        count = list.enabled_count;
        mods_list_free(&list);
    }
    return count;
}
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window);
static float g_menu_gap = 0.35f;  // space under each item, in line heights

// The first PLAY ever (settings.menu_tip_seen): a note on where the settings are in game (the game's own Options
// screen, runtime/ui/game_options.mm), OK starts the game. Returns true once OK is pressed.
static bool g_tip_test;  // (SAVAGEWIND_LAUNCHER_SHOT=<frame>:tip)
static bool menu_tip(float s) {
    bool go = false;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 760 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 20 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(UI_RAISED));
    bool open = ImGui::BeginPopupModal("##menutip", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (open) {
        // (not the A / Enter that pressed PLAY and opened the note, on its first frame, or that key held down after it)
        bool keys = !ImGui::IsWindowAppearing();
        ImGui::SetWindowFontScale(1.1f);
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(tr("Savage Wind's video, audio and controls settings are in the game's own Options."));
        ImGui::Spacing();
        ImGui::TextUnformatted(tr(pc_cursor_enabled()
            ? "Open them from the title screen, or pause the game and choose System > Options. Esc opens pause or goes back. F2 frees the mouse cursor."
            : "Open them from the title screen, or pause the game and choose System > Options. Esc frees the mouse cursor."));
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetWindowFontScale(1.0f);
        ImGui::SetItemDefaultFocus();
        if (ui_button(tr("OK"), UI_BTN_PRIMARY, s * 2, NULL, ImVec2(180 * s, 44 * s)) ||
            (keys && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false))) ||
            (keys && getenv("SAVAGEWIND_LAUNCHER_TIP_GO"))) {  // (test: OK)
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// After a setup that found videos or songs with other contents (gfc_media): which, and that the game can be played. Once:
// an update that checks the same files again doesn't open it. Returns true once OK is pressed.
static bool different_note(float s) {
    bool go = false;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 760 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 20 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(UI_RAISED));
    bool open = ImGui::BeginPopupModal("##different", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (open) {
        bool keys = !ImGui::IsWindowAppearing();  // (not a key pressed before it opened)
        ImGui::SetWindowFontScale(1.1f);
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(tr("Game files ready."));
        ImGui::Spacing();
        ImGui::TextUnformatted(different_text(8).c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetWindowFontScale(1.0f);
        ImGui::SetItemDefaultFocus();
        if (ui_button(tr("OK"), UI_BTN_PRIMARY, s * 2, NULL, ImVec2(180 * s, 44 * s)) ||
            (keys && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false))) ||
            (keys && getenv("SAVAGEWIND_LAUNCHER_TIP_GO"))) {  // (test: OK)
            g_settings.different_files = different_crc();
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// Start-screen text: a soft drop shadow, then the text with a top-to-bottom colour gradient (top == bottom: flat)
static void text_fx(ImDrawList *dl, ImFont *font, float size, ImVec2 p, ImU32 top, ImU32 bottom, const char *t,
                    float shadow) {
    if (shadow > 0)
        for (float d : {shadow, shadow * 0.5f}) dl->AddText(font, size, ImVec2(p.x + d, p.y + d), IM_COL32(4, 8, 30, 110), t);
    int v0 = dl->VtxBuffer.Size;
    dl->AddText(font, size, p, top, t);
    if (top == bottom) return;
    float y0 = p.y + size * 0.2f, y1 = p.y + size * 0.85f;
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        float f = (dl->VtxBuffer[i].pos.y - y0) / (y1 - y0);
        f = f < 0 ? 0 : f > 1 ? 1 : f;
        ImVec4 a = ImGui::ColorConvertU32ToFloat4(top), b = ImGui::ColorConvertU32ToFloat4(bottom);
        dl->VtxBuffer[i].col = ImGui::ColorConvertFloat4ToU32(ImVec4(a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f,
                                                                     a.z + (b.z - a.z) * f, a.w + (b.w - a.w) * f));
    }
}

// A four-point sparkle (PLAY's twinkle): k = 0..1 grows and fades it
static void sparkle(ImDrawList *dl, ImVec2 c, float r, float k, float spin) {
    if (k <= 0) return;
    ImVec2 pts[8];
    for (int i = 0; i < 8; i++) {
        float a = spin + i * 3.14159265f / 4, rr = (i & 1 ? r * 0.22f : r) * k;
        pts[i] = ImVec2(c.x + cosf(a) * rr, c.y + sinf(a) * rr);
    }
    dl->AddCircleFilled(c, r * 0.55f * k, IM_COL32(255, 230, 150, (int)(60 * k)));  // soft glow
    dl->AddConvexPolyFilled(pts, 8, IM_COL32(255, 248, 215, (int)(235 * k)));
}

// split .. split_end: that part of the label in its own colour
static bool menu_item(const char *label, bool enabled, bool *hovered = NULL, const char *split = NULL, ImU32 col2 = 0,
                      const char *split_end = NULL) {
    ImGui::PushFont(g_menu_small ? g_font_small : g_font_menu);
    ImGui::BeginDisabled(!enabled);
    ImVec2 at = ImGui::GetCursorScreenPos();
    // (the ID from the label's fixed part: a label that changes would get a new ID, and lose the selection)
    ImGui::PushID(label, split ? split : label + strlen(label));
    if (!split) label = tr(label);  // (shown in the menu language; split labels are built by the caller)
    ImVec2 sz = ImGui::CalcTextSize(label);
    // (EnableNav: otherwise an InvisibleButton can't be reached with the d-pad / arrow keys - ImGui 1.91)
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the hover band shows the selection, no box)
    bool clicked = ImGui::InvisibleButton("##b", ImVec2(sz.x + 40, sz.y + 6), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = ImGui::IsItemFocused() || ImGui::IsItemHovered();
    ImGui::PopID();
    if (hovered) *hovered = hot;
    ImU32 col = !enabled ? IM_COL32(170, 175, 200, 140) : hot ? IM_COL32(255, 214, 64, 255) : IM_COL32(250, 250, 255, 255);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (hot && enabled) {  // a shadow band behind the item (like the version corner's), feathered, with a warm glow
        float x0 = ImGui::GetWindowPos().x, x1 = at.x + sz.x * 0.75f, x2 = at.x + sz.x + sz.y * 3.5f;
        float f = sz.y * 0.22f, y0 = at.y - f * 0.4f, y1 = y0 + f, y3 = at.y + sz.y + f * 0.2f, y2 = y3 - f;
        ImU32 c = IM_COL32(6, 10, 34, 150), g = IM_COL32(255, 190, 80, 34), n = IM_COL32(6, 10, 34, 0), ng = IM_COL32(255, 190, 80, 0);
        for (int pass = 0; pass < 2; pass++) {  // dark band, then the glow over it
            ImU32 a = pass ? g : c, z = pass ? ng : n;
            dl->AddRectFilledMultiColor(ImVec2(x0, y1), ImVec2(x1, y2), a, a, a, a);
            dl->AddRectFilledMultiColor(ImVec2(x1, y1), ImVec2(x2, y2), a, z, z, a);
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), z, z, a, a);  // (feathered top / bottom)
            dl->AddRectFilledMultiColor(ImVec2(x1, y0), ImVec2(x2, y1), z, z, z, a);
            dl->AddRectFilledMultiColor(ImVec2(x0, y2), ImVec2(x1, y3), a, a, z, z);
            dl->AddRectFilledMultiColor(ImVec2(x1, y2), ImVec2(x2, y3), a, z, z, z);
        }
    }
    ImU32 col_b = hot && enabled ? IM_COL32(255, 160, 50, 255) : col;
    if (split && enabled) {
        std::string head(label, split - label);
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), at, col, col_b, head.c_str(), sz.y * 0.05f);
        std::string mid = split_end ? std::string(split, split_end - split) : std::string(split);
        ImVec2 p2(at.x + ImGui::CalcTextSize(label, split).x, at.y);
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), p2, col2, col2, mid.c_str(), sz.y * 0.05f);
        if (split_end)
            text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + ImGui::CalcTextSize(label, split_end).x, at.y),
                    col, col, split_end, sz.y * 0.05f);
    } else
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), at, col, col_b, label, enabled ? sz.y * 0.05f : 0);
    if (g_menu_gap >= 0) ImGui::Dummy(ImVec2(0, sz.y * g_menu_gap));  // line spacing
    else ImGui::SetCursorPosY(ImGui::GetCursorPosY() + sz.y * g_menu_gap);  // (tighter than the font's line height)
    ImGui::EndDisabled();
    ImGui::PopFont();
    return clicked;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL, Nintendo layout - the right face
// button (A) confirms, the bottom one (B) goes back; d-pad / left stick move. (ImGui's own SDL gamepad handling is
// switched off: it used the Xbox layout and, per the user, didn't work on the start screen.) With A and B swapped in the
// bindings (Controls > Confirm button at Bottom) the bottom one confirms and the right one goes back - from
// when Settings closes: a swap made there doesn't change Settings' own buttons under the player (launcher_run keeps
// this as it was while the Settings page is up).
static bool g_pad_ab_swapped;
static ImGuiKey launcher_pad_key(Uint8 b) {
    if (g_pad_ab_swapped && (b == SDL_GAMEPAD_BUTTON_EAST || b == SDL_GAMEPAD_BUTTON_SOUTH))
        b = b == SDL_GAMEPAD_BUTTON_EAST ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceDown;   // A: activate
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceRight; // B: back
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

static void launcher_pad_open_all(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
    bind_pad_connected();
}

// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        SDL_OpenGamepad(e.gdevice.which);
        bind_pad_connected();
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        // a release goes to the key its press went to ("Confirm button" changed with A swaps the mapping in between)
        static ImGuiKey pressed_as[SDL_GAMEPAD_BUTTON_COUNT];
        bool down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (down) bind_pad_note(e.gbutton.which);
        int b = e.gbutton.button;
        ImGuiKey k = launcher_pad_key(e.gbutton.button);
        if (b >= 0 && b < SDL_GAMEPAD_BUTTON_COUNT) {
            if (down) pressed_as[b] = k;
            else if (pressed_as[b] != ImGuiKey_None) k = pressed_as[b], pressed_as[b] = ImGuiKey_None;
        }
        if (k != ImGuiKey_None) io.AddKeyEvent(k, down);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only; the stick scrolls):
        // pressed past half way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            static bool held[4];  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Settings' first tab, on the start screen only: the extracted game files (size, delete) and the user's own Switch
// fonts (import / back to the substitute)
// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory); also the Saves tab's
void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

static SDL_Window *g_launcher_win;
static bool g_files_deleted;  // set here: the start screen goes back to setting the game files up
// The General page (Configuration's own): the game files' folder, the problem report, the game's own fonts, launch options
static void prelaunch_tab(float sc) {
    auto heading = [&](const char *t) {  // (a section: its name in the semibold, a line under it)
        ImGui::Dummy(ImVec2(0, 4 * sc));
        ImGui::PushFont(g_ui.semibold ? g_ui.semibold : g_font_menu);
        ImGui::SetWindowFontScale(15.0f / 14);
        ImGui::TextUnformatted(tr(t));
        ImGui::SetWindowFontScale(1);
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();
    };
    heading("Game files");
    FileSizeCache::Value size = g_file_size.get();
#ifdef _WIN32
    if (ImGui::Button(tr("Show in Explorer"))) reveal_folder(g_root);
#elif defined(__linux__)
    if (ImGui::Button(tr("Open folder"))) reveal_folder(g_root);
#else
    if (ImGui::Button(tr("Show in Finder"))) reveal_folder(g_root);
#endif
    ImGui::SameLine();
    static bool shot_del = getenv("SAVAGEWIND_LAUNCHER_SHOT") && strstr(getenv("SAVAGEWIND_LAUNCHER_SHOT"), ":askdelete");
    if (ImGui::Button(tr("Delete game files")) || shot_del) ImGui::OpenPopup("##delfiles"), shot_del = false;  // (test: :askdelete)
    if (ImGui::BeginPopupModal("##delfiles", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s", tr("Are you sure?"));
        ImGui::PopFont();
        if (size.state == FileSizeCache::State::Ready)
            ImGui::Text(tr("This deletes Savage Wind's copy of the game files (%.1f GB)."), size.bytes / 1e9);
        else {
            ImGui::TextUnformatted(tr("This deletes Savage Wind's copy of the game files."));
            ImGui::TextDisabled("%s", tr(size.state == FileSizeCache::State::Pending ? "Calculating..." : "Unavailable"));
        }
        ImGui::TextDisabled("%s", tr("Saves and settings are kept. Your own game files aren't touched."));
        if (rt_dev_mode()) {  // (a source checkout: the files are the project's own extracted/)
            bool abs = !g_root.empty() && (g_root[0] == '/' || (g_root.size() > 1 && g_root[1] == ':'));
            std::string where = abs ? g_root : std::string(rt_data_root()) + "/" + g_root;
            ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), tr("Dev checkout: this is %s"), where.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button(tr("Delete"), ImVec2(220 * sc, 0))) {
            g_file_size.invalidate();
            bool ok = delete_game_files();  // (runtime/paths.c: only what the extraction made)
            if (!ok && nup_inside_game_files(g_root.c_str())) set_nup_inside();
            else set_job(ok ? "Game files deleted." : "Could not delete the game files (not in Savage Wind's data folder?).", !ok);
            g_files_deleted = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button(tr("Cancel"), ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (gamelib_compat()) {  // (runtime/gamelib.h: built for CPUs without AVX2 / FMA)
        ImGui::Spacing();
        ImGui::TextDisabled("%s", tr("Game code: compatible mode (this CPU has no AVX2 / FMA), slower"));
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Problem report");
    {
        static std::string made;
        if (ImGui::Button(tr("Make a problem report"))) {
            made = problem_report_make();  // (runtime/problem_report.c)
            if (!made.empty()) reveal_folder(rt_data_root());  // (the folder that holds the zip)
        }
        ImGui::PushTextWrapPos(0);
        if (made.empty())
            ImGui::TextDisabled("%s", tr("A zip file to attach to a bug report: the log of the last two runs, your settings and "
                                         "a short system summary. No game files and no saves."));
        else ImGui::Text(tr("Made %s in the data folder. Attach this file to your report."), made.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Game font");
    import_fonts();
    bool fs = have_font(FONT_STD, 4), fe = have_font(FONT_EXT, 2);
    ImGui::Text(tr("Text: %s    Button icons: %s"), tr(fs ? "Nintendo font (imported)" : "substitute (Hiragino Sans)"),
                tr(fe ? "imported" : "substitute"));
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr("Fonts aren't included. For the original look, dump them from your own Switch and import: "
                                 "nintendo_udsg-r_std_003.bfttf (text) and nintendo_ext_003.bfttf (button icons). "
                                 ".ttf versions with the same names work too."));
    ImGui::PopTextWrapPos();
    if (!g_font_msg.empty()) ImGui::Text("%s", g_font_msg.c_str());
    static const SDL_DialogFileFilter font_f[] = {{"Switch fonts", "bfttf;ttf"}};
    if (ImGui::Button(tr("Import fonts"))) SDL_ShowOpenFileDialog(picked_fonts, NULL, g_launcher_win, font_f, 1, NULL, true);
    if (fs || fe) {
        ImGui::SameLine();
        if (ImGui::Button(tr("Use substitute font"))) remove_fonts();
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Launch options");
    launch_flags_ui(sc);  // (runtime/ui/launch_flags_ui.mm)
}

// The start screen's fonts, with the menu language's glyphs that Latin fonts lack merged in (runtime/ui/i18n.mm); made
// again when the menu language changes.
static int g_fonts_lang = -1;
static void launcher_fonts(void) {
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();
    g_fonts_lang = ui_lang_generation() * 10007 + ui_dynamic_generation();
    g_font_small = g_font_menu = g_font_title = NULL;
    {   // SWMM+'s fonts and icons (ui_theme.h), built for the layout unit
        static const ImWchar latin[] = {0x20, 0xFF, 0x0100, 0x017F, UI_PUNCT_RANGE, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0x25B8, 0x25B8, 0};
        static const ImWchar cyrillic[] = {0x20, 0xFF, 0x0100, 0x017F, 0x400, 0x4FF, UI_PUNCT_RANGE, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713,
                                           0x2713, 0x25B8, 0x25B8, 0};
        if (ui_theme_fonts(io.Fonts, &g_ui, !strcmp(ui_lang(), "ru") ? cyrillic : latin, ui_font_unit(g_layout_u))) {
            g_font_small = g_ui.body, g_font_menu = g_ui.semibold, g_font_title = g_ui.bold;
            g_theme_fonts = true;
            return;
        }
        g_ui = UiFonts();
        g_theme_fonts = false;
    }
    // Fira Sans (OFL, shipped: third_party/fonts/FiraSans) - a clean humanist sans, like the game's own menu text:
    // SemiBold for the title and the menu, Medium for the rest. It has Cyrillic too (Russian menus).
    char semi[1024], med[1024];
    std::string own = rt_resource("FiraSans-SemiBold.ttf", "third_party/fonts/FiraSans/FiraSans-SemiBold.ttf", semi,
                                  sizeof semi) ? semi : "";
    std::string own_small = rt_resource("FiraSans-Medium.ttf", "third_party/fonts/FiraSans/FiraSans-Medium.ttf", med,
                                        sizeof med) ? med : own;
    const char *test = getenv("SAVAGEWIND_LAUNCHER_FONT");  // (test) another typeface, for both
    const char *fonts[] = {test ? test : "", own.c_str(), "fonts/nintendo_udsgr_std_003.ttf",
                           "/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf"};
    static const ImWchar latin[] = {0x20, 0xFF, 0x0100, 0x017F, UI_PUNCT_RANGE, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0x25B8, 0x25B8, 0};  // + Latin-A, ‹ › → ✓ ▸
    static const ImWchar cyrillic[] = {0x20, 0xFF, 0x0100, 0x017F, 0x400, 0x4FF, UI_PUNCT_RANGE, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0x25B8,
                                       0x25B8, 0};
    const ImWchar *ranges = !strcmp(ui_lang(), "ru") ? cyrillic : latin;
    auto add = [&](const char *p, float size, const ImWchar *r) {
        ImFont *f = io.Fonts->AddFontFromFileTTF(p, size, NULL, r);
        if (f) ui_merge_fallback_font(io.Fonts, size, NULL);
        return f;
    };
    for (const char *p : fonts) {
        if (g_font_menu || !*p || !file_exists(p)) continue;
        // (Fira's capitals are taller for its size than the system fonts': its sizes match theirs on screen)
        bool fira = p == own.c_str() && !test;
        g_font_small = add(fira ? own_small.c_str() : p, 30 * (fira ? 1.3f : 1), ranges);
        g_font_menu = add(p, 52 * (fira ? 1.3f : 1), ranges);
        g_font_title = add(p, 92 * (fira ? 1.6f : 1), latin);
    }
    if (!g_font_menu) g_font_small = g_font_menu = g_font_title = io.Fonts->AddFontDefault();
    g_ui.body = g_font_small, g_ui.semibold = g_font_menu, g_ui.bold = g_font_title, g_ui.unit = 2;  // (Fira: 2x sizes)
}

extern "C" void vk_imgui_fonts_changed(void);  // (runtime/nvn/vulkan/imgui_glue.cpp)
static void launcher_fonts_follow_language(void) {
    // (another menu language, or a window size that wants fonts built for another unit: sharp text)
    if (g_fonts_lang == ui_lang_generation() * 10007 + ui_dynamic_generation() &&
        (!g_theme_fonts || ui_font_unit(g_layout_u) == g_ui.unit))
        return;
    launcher_fonts();
#ifdef SW_METAL
    ImGui_ImplMetal_DestroyFontsTexture();  // (NewFrame makes it again)
#else
    vk_imgui_fonts_changed();
#endif
}

// The start screen's shadow banner, fading in from the left behind its menu (and the boot picture's title)
static void left_shade(ImDrawList *bg, ImVec2 ds) {
    const float stops[][2] = {{0.0f, 225}, {0.3f, 215}, {0.44f, 165}, {0.55f, 95}, {0.64f, 35}, {0.74f, 0}};
    for (int i = 0; i + 1 < (int)(sizeof stops / sizeof stops[0]); i++) {
        ImU32 a = IM_COL32(6, 10, 34, (int)stops[i][1]), b = IM_COL32(6, 10, 34, (int)stops[i + 1][1]);
        bg->AddRectFilledMultiColor(ImVec2(ds.x * stops[i][0], 0), ImVec2(ds.x * stops[i + 1][0], ds.y), a, b, b, a);
    }
}

#ifndef SW_METAL
// ---- the boot picture (vulkan/device.c boot_splash_start): the start screen's background, moving as it does there,
// with the name, from the game's start until its title screen is up. Without it the window is black for ~11 s on a
// plain start: ~5 s of Savage Wind loading (the game code, the RomFS image) with nothing to draw, then ~6 s of the
// game's own black frames while it loads the title's world (on the console its startup logo covers those). Its own
// ImGui context, drawn from whichever thread presents at the time, always with the GPU lock held.
static ImGuiContext *g_boot_ctx;
static ImFont *g_boot_font;
static uint64_t g_boot_t0, g_boot_last;

extern "C" void boot_splash_open(void) {
    if (g_boot_ctx) return;
    ImGuiContext *prev = ImGui::GetCurrentContext();
    g_boot_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_boot_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;
    // only the name's font (the start screen's title font, launcher_fonts): all of the start screen's, with every
    // language's fallbacks, took ~2 s to make, with nothing on screen yet
    char semi[1024];
    g_boot_font = NULL;
    if (rt_resource("FiraSans-SemiBold.ttf", "third_party/fonts/FiraSans/FiraSans-SemiBold.ttf", semi, sizeof semi))
        g_boot_font = io.Fonts->AddFontFromFileTTF(semi, 92 * 1.6f);
    if (!g_boot_font) g_boot_font = io.Fonts->AddFontDefault();
    vk_imgui_backend_init();
    splash_load_boot();
    g_boot_t0 = SDL_GetTicksNS(), g_boot_last = 0;
    ImGui::SetCurrentContext(prev);
}

extern "C" bool boot_splash_active(void) { return g_boot_ctx != NULL; }

// One picture into the window image vk_frame_begin began (cmd: vk_frame_cmd), over what is there at `alpha` (1: all
// of it; less while it fades into the game's title screen)
extern "C" void boot_splash_draw(void *cmd, uint32_t w, uint32_t h, float alpha) {
    if (!g_boot_ctx) return;
    ImGuiContext *prev = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_boot_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    uint64_t now = SDL_GetTicksNS();
    io.DeltaTime = g_boot_last && now > g_boot_last ? (float)((now - g_boot_last) / 1e9) : 1.0f / 60;
    g_boot_last = now;
    rec_queue_lock();  // (its first one uploads the fonts on the queue the recorder thread submits and presents on)
    ImGui_ImplVulkan_NewFrame();
    rec_queue_unlock();
    ImGui::NewFrame();
    ImVec2 ds = io.DisplaySize;
    float s = ds.y / 720.0f;  // (the start screen's layout scale)
    io.FontGlobalScale = s * 0.5f;
    ImDrawList *bg = ImGui::GetBackgroundDrawList();
    splash_draw(bg, ds, (float)((now - g_boot_t0) / 1e9));
    // the name in its title lettering, small at the bottom right corner, over a soft shade centred on that corner
    UiImage wm = ui_image("wordmark_boot.png");
    if (!wm.tex) wm = ui_wordmark();
    if (wm.tex) {
        ImVec2 c(ds.x, ds.y);
        float rx = ds.x * 0.55f, ry = ds.y * 0.55f;
        const int rings = 24;
        for (int i = rings; i > 0; i--) {  // (darkest at the corner, gone at 55 % of the window out from it)
            float f = (float)i / rings, a = powf(1 - f, 1.6f) * 150.0f / rings * 2.2f;
            bg->PathEllipticalArcTo(c, ImVec2(rx * f, ry * f), 0, 3.14159265f, 1.5f * 3.14159265f, 24);
            bg->PathLineTo(c);
            bg->PathFillConvex(IM_COL32(4, 10, 6, (int)fminf(a, 255)));
        }
        float w = ds.x * 0.30f, h = w * wm.h / wm.w;
        ImVec2 p(ds.x - w - ds.x * 0.025f, ds.y - h - ds.y * 0.04f);
        for (int i = 0; i < 6; i++) {  // (its shadow, as ui_draw_wordmark's)
            float a = (float)i / 6 * 6.2831853f, r = h * 0.05f;
            ImVec2 o(p.x + cosf(a) * r + h * 0.03f, p.y + sinf(a) * r + h * 0.07f);
            bg->AddImage(wm.tex, o, ImVec2(o.x + w, o.y + h), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(0, 8, 4, 46));
        }
        bg->AddImage(wm.tex, p, ImVec2(p.x + w, p.y + h), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(252, 244, 226, 255));
    } else {  // (no pictures: the name where the start screen had it, gold to orange)
        left_shade(bg, ds);
        ImGui::PushFont(g_boot_font);
        float fs = ImGui::GetFontSize();
        ImGui::PopFont();
        text_fx(bg, g_boot_font, fs, ImVec2(90 * s, 120 * s), IM_COL32(255, 232, 120, 255), IM_COL32(255, 138, 48, 255),
                "Savage Wind", 3 * s);
    }
    if (alpha < 1) {  // (all of it at once: every vertex's alpha)
        int a = (int)(alpha * 256);
        for (ImDrawVert &v : bg->VtxBuffer) {
            unsigned va = (v.col >> IM_COL32_A_SHIFT) & 0xFF;
            v.col = (v.col & ~IM_COL32_A_MASK) | ((ImU32)((va * (unsigned)(a > 0 ? a : 0)) >> 8) << IM_COL32_A_SHIFT);
        }
    }
    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);
    ImGui::SetCurrentContext(prev);
}

// Its textures and ImGui's Vulkan data (device idle: vk_imgui_backend_shutdown), and the context
extern "C" void boot_splash_close(void) {
    if (!g_boot_ctx) return;
    ImGuiContext *prev = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_boot_ctx);
    splash_unload();
    ui_wordmark_free();  // (its wordmark pictures: a later context could get this one's address)
    vk_imgui_backend_shutdown();
    ImGui::DestroyContext(g_boot_ctx);
    ImGui::SetCurrentContext(prev == g_boot_ctx ? NULL : prev);
    g_boot_ctx = NULL;
}
#endif

// (--prepare, below)
static void prepare_line(int percent, const std::string &step) {
    static std::string last_step;
    static int last_percent = -1;
    if (step.empty() || (step == last_step && percent == last_percent)) return;
    printf("progress %.2f %s\n", percent / 100.0, step.c_str());
    fflush(stdout);
    last_step = step, last_percent = percent;
}

#ifndef SW_METAL
// The shaders and their pipelines, by this program started again with --precompile-shaders-if-needed: they need the
// Vulkan device, and a driver that crashes or hangs in them must not take a finished setup with it (the first start then
// makes what is missing, as without --prepare). After a crash it is started again without the shader that caused it
// (shader_apart_again, #1766). It says how far it is in a file (runtime/main.c), as its output is the
// log on Linux. from, to: its part of the bar, in percent.
static void prepare_shaders(int from, int to) {
    const uint64_t STUCK_MS = 15 * 60000;  // (this long without a step forward: ended)
    char exe[1200], state[1024], out[1024];
    if (!plat_exe_path(exe, sizeof exe)) return;
    vk_cache_path(state, sizeof state, "prepare_shaders.txt");
    vk_cache_path(out, sizeof out, "prepare_shaders.log");
    ShaderApart tries = {};
    float most = 0;  // (the bar doesn't go back)
    int code;
again:
    remove(state);
    shader_apart_started(&tries);
    setenv("SAVAGEWIND_PREPARE_PROGRESS", state, 1);
    const char *const argv[] = {exe, "--precompile-shaders-if-needed", g_root.c_str(), NULL};  // i18n-skip
    PlatProc p = plat_spawn(argv, out, false, false);
    unsetenv("SAVAGEWIND_PREPARE_PROGRESS");
    code = p ? -1 : 1;
    float at = 0, moved = -1;
    int step = SP_IDLE;
    uint64_t t0 = SDL_GetTicks();
    while (p && (code = plat_proc_wait(p, false)) == -1) {
        if (FILE *f = fopen(state, "rb")) {
            float v;
            int s;
            if (fscanf(f, "%f %d", &v, &s) == 2) at = v < 0 ? 0 : v > 1 ? 1 : v, step = s;
            fclose(f);
        }
        if (at != moved) moved = at, t0 = SDL_GetTicks();
        if (SDL_GetTicks() - t0 > STUCK_MS) {
            fprintf(stderr, "[prepare] the shaders stopped moving at %d %%: ended\n", (int)(at * 100));
            plat_proc_kill(p);
            code = 1;
            break;
        }
        if (at > most) most = at;
        prepare_line(from + (int)((to - from) * most), tr(step == SP_READING ? "Reading the shader archives..."
                     : step == SP_COMPILING ? "Translating and compiling shaders..."
                     : step == SP_PIPELINES || step == SP_DONE ? "Building pipelines..." : "Precompiling shaders..."));
        SDL_Delay(500);
    }
    if (FILE *f = fopen(out, "rb")) {  // (Windows: its log, into this one)
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) fwrite(b, 1, n, stderr);
        fclose(f);
    }
    remove(state);
    remove(out);
    if (shader_apart_again(&tries, code)) goto again;
    if (code) fprintf(stderr, "[prepare] shaders not finished (exit %d): the first start goes on with them\n", code);
}
#endif

// (runtime/main.c) --prepare --game <folder>: what Set up game files does on the start screen, without a window, for a
// launcher that brings the player's copy. One "progress <0-1> <step>" line each time the step or the bar moves. 0: the
// game files are ready.
extern "C" int launcher_prepare(const char *root, const char *src, const char *to) {
    g_root = root;
    if (to && !choose_place(to)) { fprintf(stderr, "[prepare] the game files can't go in %s\n", to); return 1; }
    g_src = src;
    g_update_copy = true;
    g_busy = true;
    bool new_version = post_update_pending(SW_VERSION);
    if (new_version) post_update_reset_shaders(SW_VERSION);  // (as a plain start does)
    float part = 1;  // (of the bar, for the game files and code)
#ifndef SW_METAL
    g_shaders_apart = true;
    if ((g_settings.precompile_shaders || new_version) && shader_precompile_available()) part = 0.8f;
#endif
    pthread_t t;
    pthread_create(&t, NULL, extract_thread, NULL);
    std::string step;
    int percent;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        std::string job = g_job;
        pthread_mutex_unlock(&g_lock);
        step = job.empty() ? "" : trv(job);
        percent = (int)(extract_progress() * part * 100);
        if (!busy) break;
        prepare_line(percent, step);
        SDL_Delay(500);
    }
    pthread_join(t, NULL);
    pthread_mutex_lock(&g_lock);
    bool failed = g_job_failed;
    pthread_mutex_unlock(&g_lock);
    bool ok = !failed && check_game_files(g_root).empty();
#ifndef SW_METAL
    if (ok && g_shaders_due) prepare_shaders((int)(part * 100), 99), percent = 99;
#endif
    prepare_line(percent, step);
#if defined(_WIN32) || defined(__linux__)
    plat_exit_status = ok ? 0 : 1;
#endif
    return ok ? 0 : 1;
}

// mode (runtime/main.c): 0 setup - the game files page alone, the game starts once they're ready; 1 configuration.
// Returns when the game is to start; QUIT (and closing the setup page) exits.
static bool g_setup_only;
extern "C" void launcher_run(const char *root, int mode) {
    g_root = root;
    saves_tab_set_game_files(root);
    g_file_size.reset(g_root);
    g_setup_only = mode == 0 || mode == 3;  // (runtime/main.c: LAUNCHER_SETUP; LAUNCHER_SHADERS, below)
    // Configuration and the first setup: always a window of their own size, never fullscreen (runtime/window_size.h);
    // the game's Video settings apply on Play. (LAUNCHER_SHADERS is the game starting: its window as the game's.)
    bool own_window = mode != 3;
    if (own_window) winsize_config_mode(true);
#ifdef SW_METAL
    const int pictures = 2;
    ui_window_init();
#else
    // Hidden until its first picture: what comes before it (Vulkan, the fonts, the game files' check) left an empty
    // black window for as long as it took (#1933)
    uint64_t start_ns = plat_now_ns();
    bool shown = false;
    int pictures = 0;  // (counted to 2)
    ui_window_init_hidden();
#endif
    SDL_Window *win = ui_window();
    g_launcher_win = win;
    if (own_window) winsize_apply(win);  // (a window the game made before - back here from its title screen)
    SDL_SetWindowTitle(win, g_setup_only ? "Savage Wind" : "Savage Wind Configuration");
#ifdef SW_METAL
    CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    id<MTLCommandQueue> queue = [dev newCommandQueue];
#endif

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // fonts belong to this context: back here via "Title screen" (in-place reboot) the previous run's are gone with
    // its context, so load them again (a stale pointer here aborted in PushFont - user, 0.1 RC)
    launcher_fonts();
    ImGuiStyle &st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.08f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.14f);
    st.Colors[ImGuiCol_NavCursor] = ImVec4(0.95f, 0.78f, 0.35f, 1);
    st.FrameRounding = st.WindowRounding = 10;
#ifdef SW_METAL
    ImGui_ImplSDL3_InitForMetal(win);
    ImGui_ImplMetal_Init(dev);
#else
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
#endif
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    splash_load();

    remove_old_image(g_root);
    std::string status = check_game_files(g_root);
    refresh_dlc();
    Page page = status.empty() && !g_setup_only ? MAIN : SETUP;
    set_job("");  // (an earlier visit's result)
    // A new version, or game code that doesn't match this one: no button to find, it sets itself up. It doesn't start
    // again by itself after failing: the page says why, and Set up game files retries. Not with a test hook that sets up
    // on its own (two builds at once in the same folder failed each other: a compiler's dependency file read half
    // written).
    bool test_setup =
        getenv("SAVAGEWIND_LAUNCHER_EXTRACT") || getenv("SAVAGEWIND_SETUP_FROM") || getenv("SAVAGEWIND_LAUNCHER_SETUP");
    bool auto_setup = post_update_shipped() && !getenv("SAVAGEWIND_LAUNCHER_SHOT") && !test_setup && check_copied_files(g_root).empty() &&
                      (post_update_pending(SW_VERSION) || !status.empty()) && !post_update_failed_before(SW_VERSION) &&
                      status != DLC_MERGED;  // (nothing to set up from: the page says why)
    if (!auto_setup) explain_status(status);
    bool play = false;
    bool play_selected = false;  // (Play selected on the first frame; again after a "Title screen" reboot)
    bool different_open = false, different_then_play = false;  // (different_note: to be opened; setup mode, the game after it)
    bool tip_then_play = false;  // (setup mode: the game files just got ready; the first-start note, then the game)
    if (auto_setup) {
        fprintf(stderr, "[launcher] setting up this version by itself (%s)\n", status.empty() ? "new version" : status.c_str());
        page = SETUP;
        g_src.clear();
        g_busy = true;
        pthread_t t;
        pthread_create(&t, NULL, extract_thread, NULL);
        pthread_detach(t);
    }
#ifndef SW_METAL
    // (runtime/main.c, LAUNCHER_SHADERS) a plain start whose shaders aren't precompiled for this GPU and driver: they
    // are now, on the overlay (Esc / B stops it: what is done stays), then on into the game as after a setup
    if (mode == 3 && status.empty() && !auto_setup) {
        fprintf(stderr, "[launcher] precompiling the shaders before the game\n");
        page = SETUP;
        g_file_size.set_suspended(true);
        g_busy = true;
        pthread_t t;
        pthread_create(&t, NULL, precompile_thread, NULL);
        pthread_detach(t);
    }
#endif
    if (g_settings.check_updates && !getenv("SAVAGEWIND_NO_UPDATE_CHECK")) update_check_start();
    // SAVAGEWIND_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: settings[:<tab>] / askdelete / setup
    long shot_at = getenv("SAVAGEWIND_LAUNCHER_SHOT") ? atol(getenv("SAVAGEWIND_LAUNCHER_SHOT")) : 0, frame = 0;
    if (shot_at) {
#ifdef SW_METAL
        layer.framebufferOnly = NO;
#endif
        const char *pg = strchr(getenv("SAVAGEWIND_LAUNCHER_SHOT"), ':');
        if (pg && (!strncmp(pg + 1, "settings", 8) || !strcmp(pg + 1, "askdelete"))) page = SETTINGS, menu_tabs_focus(true);
        if (pg && !strcmp(pg + 1, "askdelete")) g_tab_request_ext = NAV_GENERAL;  // (the General page has its button)
        if (pg && !strcmp(pg + 1, "general")) page = SETTINGS, g_tab_request_ext = NAV_GENERAL;
        if (pg && !strcmp(pg + 1, "swmmask")) g_swmm_ask = swmm_find().empty() ? "(test)" : swmm_find();  // (SWMM+'s question)
        if (pg && !strcmp(pg + 1, "swmminstall") && swmm_find().empty()) g_swmm_install = SWMM_INSTALL_ASK;  // (its question)
        if (pg && !strcmp(pg + 1, "setup")) page = SETUP;
        if (pg && !strncmp(pg + 1, "fail", 4)) {  // (the failure messages; FAIL_NOT_YET: a version not supported yet)
            for (const GameVersion &v : VERSIONS)
                if (!v.supported && g_files_version.empty()) g_files_version = v.name;
            page = SETUP, set_failure(atoi(pg + 5));
        }
        if (pg && !strncmp(pg + 1, "settings", 8) && pg[9] == ':') g_tab_request_ext = atoi(pg + 10);  // settings:<tab>
        if (pg && !strcmp(pg + 1, "delete")) page = SETUP, g_confirm_delete = true;
        if (pg && (!strcmp(pg + 1, "converting") || !strcmp(pg + 1, "nup"))) page = SETUP, g_nup_ask = pg[1] == 'n';
        if (pg && !strncmp(pg + 1, "nupcopy", 7)) page = SETUP, g_ask_copy = pg[8] ? 2 : 1;  // (its question, when there is a copy to delete; nupcopy2: the second one)
        if (pg && !strcmp(pg + 1, "tip")) g_settings.menu_tip_seen = false, g_tip_test = true;
    }
    // SAVAGEWIND_SETUP_FROM=<folder> (test): the game files page, set up from that folder at once (as choosing it and Set up)
    if (const char *from = getenv("SAVAGEWIND_SETUP_FROM")) {
        page = SETUP;
        g_src = from;
        g_busy = true;
        pthread_t t;
        pthread_create(&t, NULL, extract_thread, NULL);
        pthread_detach(t);
    }

    static int runs;  // (test: =once - only the first time, so a "Title screen" reboot lands on the start screen)
    const char *ap = getenv("SAVAGEWIND_LAUNCHER_AUTOPLAY");
    if (ap && status.empty() && !(runs && !strcmp(ap, "once"))) play = true;  // (test: PLAY at once)
    runs++;
    if (const char *t = getenv("SAVAGEWIND_LAUNCHER_EXTRACT")) {  // (test) <folder>: set the game files up, log, exit
        g_src = t;
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n", g_job.c_str(), check_game_files(g_root).empty() ? "READY" : "NOT READY");
        exit(0);
    }
    if (const char *t = getenv("SAVAGEWIND_LAUNCHER_SETUP")) {  // (test) <folder>: Set up started on the start screen
        g_src = t;
        g_busy = true;
        page = SETUP;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (getenv("SAVAGEWIND_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        bool ok = delete_game_files();
        status = check_game_files(g_root);
        refresh_dlc();
        fprintf(stderr, "[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
        if (!status.empty()) page = SETUP;
    }
    // SAVAGEWIND_LAUNCHER_PRECOMPILE=1 (test): the shaders precompiled at once, with the overlay's frames timed into the log
    // (a progress bar that stutters), then exit
    const bool pc_test = getenv("SAVAGEWIND_LAUNCHER_PRECOMPILE") != NULL;
    int pc_st = SP_IDLE, pc_frames = 0, pc_slow = 0;
    uint64_t pc_last = 0, pc_worst = 0, pc_t0 = 0;
#ifndef SW_METAL
    if (pc_test) {
        page = SETUP;
        g_busy = true;
        pthread_t th;
        pthread_create(&th, NULL, precompile_thread, NULL);
        pthread_detach(th);
    }
#endif
    bool was_busy = false;
    g_pad_ab_swapped = bind_ab_swapped() || g_settings.menu_xbox_ab;  // (also when the start screen opens on Settings)
    while (!play) {
#ifndef SW_METAL
        if (pc_test) {
            uint64_t now = SDL_GetTicksNS(), dt = pc_last ? now - pc_last : 0;
            pc_frames++, pc_slow += dt > 100000000, pc_worst = dt > pc_worst ? dt : pc_worst, pc_last = now;
            if (int st = atomic_load(&g_pc.state); st != pc_st) {
                if (pc_st != SP_IDLE)
                    fprintf(stderr, "[launcher] precompile step %d: %.1f s, %d frames, %d over 100 ms, the longest %.0f ms\n", pc_st,
                            (now - pc_t0) / 1e9, pc_frames, pc_slow, pc_worst / 1e6);
                pc_st = st, pc_t0 = now, pc_frames = pc_slow = 0, pc_worst = 0;
                if (st >= SP_DONE) exit(0);
            }
        }
#endif
        // (the Video tab's Fullscreen; after two pictures: the first time it reads the display's modes, a quarter of a
        // second, and a window that opens maximized gets its picture of that size with the second)
        if (pictures >= 2) menu_apply_window_requests(win);
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            refresh_dlc();
            if (!status.empty()) { bind_capture_cancel(); settings_save(); page = SETUP; }
        }
        if (page != SETTINGS) g_pad_ab_swapped = bind_ab_swapped() || g_settings.menu_xbox_ab;  // (Settings up: as it was when it opened)
        SDL_Event e;
        bind_pad_letters_update();
        while (SDL_PollEvent(&e)) {
            if (page == SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) {
                stop_converting();
                if (own_window && winsize_config_note(win, true)) settings_save();
                stop_precompiling(own_window ? win : NULL);
                exit(0);
            }
            if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
                pthread_mutex_lock(&g_lock);
                bool b = g_busy;
                pthread_mutex_unlock(&g_lock);
                if (!b) refresh_dlc();
            }
        }
        if (own_window && winsize_config_note(win, false)) settings_save();  // (its size, kept for the next time: #1933)
        // extraction finished: re-check
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        RtDlcCheck dlc_st = g_dlc;
        pthread_mutex_unlock(&g_lock);
        g_file_size.set_suspended(busy);
        if (was_busy && !busy) {
            if (g_root == rt_game_dir()) saves_tab_set_game_files(rt_game_dir());  // (the setup may have moved them)
            g_file_size.reset(g_root);
            status = check_game_files(g_root);
            pthread_mutex_lock(&g_lock);
            different_open = status.empty() && g_different_due;
            g_different_due = false;
            pthread_mutex_unlock(&g_lock);
            if (status.empty() && g_setup_only) {  // set up: on into the game (after the notes)
                if (different_open) different_then_play = true;
                else if (g_settings.menu_tip_seen) play = true;
                else tip_then_play = true;
            } else if (status.empty() && !stay_on_setup_finished()) page = MAIN;
        }
        was_busy = busy;

#ifdef SW_METAL
        int w, h;
        SDL_GetWindowSizeInPixels(win, &w, &h);
        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { SDL_Delay(16); continue; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.06, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            launcher_fonts_follow_language();
            ImGui_ImplMetal_NewFrame(rp);
#else
        {
            static const float clear_col[4] = {0.04f, 0.05f, 0.06f, 1};
            if (!shown) ui_window_show_before_picture();
            if (!vk_frame_begin(clear_col)) { ui_window_show(); SDL_Delay(16); continue; }
            launcher_fonts_follow_language();
            rec_drain();  // (ImGui uploads its fonts on the queue the recorder thread submits on)
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplSDL3_NewFrame();
            if (ImGui::GetMouseCursor() == ImGuiMouseCursor_Arrow) sheikah_cursor_use(win);  // (not the system's arrow)
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            // SWMM+'s layout (ui_theme.h): a header with the name, the sidebar, the page, a status bar. u: the layout
            // unit; s / sc: the pages' own scale (1 at 1080 p, as the in-game menu's)
            float u = ui_unit(ds.x, ds.y, g_settings.menu_text_size);
            float s = u * 0.5f, sc = s;
            g_layout_u = u;
            ImGui::GetIO().FontGlobalScale = u / g_ui.unit;
            {
                static float style_u = -1;
                if (fabsf(style_u - u) > 0.01f) ui_theme_style(ImGui::GetStyle(), u), style_u = u;
            }
            // typing in a text field / the on-screen keyboard (osk.h): B / Esc are for it, not "back" (from the frame
            // before too, so the Esc that ends the typing doesn't also leave the page)
            static bool typed_before;
            bool typing = typed_before || ui_text_busy();
            char update_version[64], update_msg[512];
            UpdateState update_st = update_check_state(update_version, sizeof update_version, update_msg, sizeof update_msg);
            static std::string update_error;  // (starting SW Update failed)

            // the page: the sidebar's choice, or where the start screen's own logic sent it (page: MAIN, SETUP,
            // SETTINGS - set up, a test hook, a finished job)
            static int nav = NAV_HOME;
            static Page last_page = (Page)-1;
            int focus_side = -999;
            bool enter = false, side_moved = false;  // (side_moved: the controller's cursor went to another page on the sidebar)
            if (page != last_page) {
                if (page == MAIN) nav = NAV_HOME;
                else if (page == SETUP) nav = NAV_FILES;
                else if (nav == NAV_HOME || nav == NAV_FILES || nav == NAV_GENERAL) {
                    // (settings: SAVAGEWIND_LAUNCHER_SHOT=:settings:<id>, :general)
                    nav = g_tab_request_ext >= 0 || g_tab_request_ext == NAV_GENERAL ? g_tab_request_ext : 8;
                    g_tab_request_ext = -1;
                }
                if (last_page != (Page)-1 || page != MAIN) focus_side = nav;
                last_page = page;
            }
            if (busy || (g_setup_only && nav == NAV_HOME)) nav = NAV_FILES;  // (working: its progress is on Game files)
            // (working, or the Saves page importing / backing up: the other pages wait)
            bool lock = busy || (nav == 3 && saves_tab_busy());
            UiNavPage pages[16];
            int npages = 0;
            pages[npages++] = {NAV_HOME, "Home", ICON_HOUSE, 0, !lock && !g_setup_only};
            pages[npages++] = {NAV_FILES, "Game files", ICON_FOLDER, 0, !lock || nav == NAV_FILES};
            pages[npages++] = {3, "Saves", ICON_FLOPPY, 0, !lock || nav == 3};
            pages[npages++] = {12, "Mods", ICON_PUZZLE, 0, !lock};
            int nset = menu_settings_pages(pages + npages, 8);
            for (int i = 0; i < nset; i++) pages[npages + i].on = !lock;
            npages += nset;
            pages[npages++] = {NAV_GENERAL, "General", ICON_SLIDERS, 2, !lock};
            bool popup_open = ui_popup_busy();
            if (!popup_open && !typing && !lock) {  // L / R (Q / E): the page before / after
                int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                         : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
                if (step) nav = ui_sidebar_step(pages, npages, nav, step), focus_side = nav, side_moved = true;
            }
            static int focus_side_req = -999;
            if (focus_side_req != -999) focus_side = focus_side_req, focus_side_req = -999;

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                 ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleVar(2);
            ImGui::SetScrollX(0);  // (the frame never scrolls; a stray nav move mustn't shift it)
            ImGui::SetScrollY(0);
            ImDrawList *wdl = ImGui::GetWindowDrawList();
            float head = 42 * u, foot = 28 * u, side = 188 * u, body_h = ds.y - head - foot;
            wdl->AddRectFilled(ImVec2(0, 0), ImVec2(ds.x, head), UI_BASE);
            wdl->AddRectFilled(ImVec2(0, ds.y - foot), ds, UI_BASE);
            {   // header: the wordmark, "Configuration", Help and Quit on the right
                float wm_h = 20 * u, x = 16 * u;
                ImVec2 wm_at(x, (head - wm_h) * 0.5f);
                ui_draw_wordmark(wdl, wm_at, wm_h, false);
                // "Configuration" in the same lettering, smaller and dimmer (the program's name: not translated);
                // the first setup's "Set up" in text
                if (g_setup_only) ui_draw_subtitle(wdl, wm_at, wm_h, "", tr("Set up"), UI_MUTED);
                else ui_draw_subtitle(wdl, wm_at, wm_h, "wordmark_config.png", "Configuration", UI_TEXT_DIM);  // (i18n-skip)
                float bx = 46 * u;
                ImGui::SetCursorScreenPos(ImVec2(ds.x - bx - 110 * u, (head - 30 * u) * 0.5f));
                if (ui_button(tr("Help"), UI_BTN_SECONDARY, u, ICON_QUESTION, ImVec2(100 * u, 30 * u)))
                    SDL_OpenURL("https://github.com/Revivedx/SavageWindRecomp/blob/main/docs/FAQ.md");  // (i18n-skip)
                ImGui::SetCursorScreenPos(ImVec2(ds.x - bx, 0));
                ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
                bool quit = ImGui::InvisibleButton("##quit", ImVec2(bx, head), ImGuiButtonFlags_EnableNav);
                ImGui::PopStyleColor();
                bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible);
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                if (hot) wdl->AddRectFilled(a, b, IM_COL32(0xC4, 0x2B, 0x1C, 255));
                ImVec2 xs = ImGui::CalcTextSize(ICON_XMARK);
                wdl->AddText(ImVec2((a.x + b.x - xs.x) * 0.5f, (a.y + b.y - xs.y) * 0.5f), UI_TEXT, ICON_XMARK);
                if (quit && !busy) {
                    if (own_window) winsize_config_note(win, true);
                    settings_save();
                    exit(0);
                }
            }
            // the sidebar
            ImGui::SetCursorScreenPos(ImVec2(0, head));
            bool side_focus = false, activated = false;
            int side_pick = ui_sidebar(pages, npages, nav, u, ImVec2(side, body_h), &side_focus, focus_side, &activated);
            if (activated && ImGui::GetCurrentContext()->NavCursorVisible) enter = true;
            if (side_pick != nav) {
                if (nav == NAV_FILES) g_confirm_delete = g_confirm_setup = false;
                if (nav >= 0 && side_pick < 0) bind_capture_cancel(), settings_save();  // (leaving a settings page)
                nav = side_pick;
                side_moved = side_focus;
                if (nav == NAV_FILES) refresh_dlc();
            }
            page = nav == NAV_HOME ? MAIN : nav == NAV_FILES ? SETUP : SETTINGS;
            last_page = page;
            // the page
            ImGui::SetCursorScreenPos(ImVec2(side, head));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * u, 24 * u));
            ImGui::BeginChild("##content", ImVec2(ds.x - side, body_h), ImGuiChildFlags_AlwaysUseWindowPadding,
                              ImGuiWindowFlags_NavFlattened);
            ImGui::PopStyleVar();
            bool content_focus = false;
            if (nav == NAV_HOME) {
                // ---- Home: the banner, Play, and how things stand
                float cw = ImGui::GetContentRegionAvail().x, w = fminf(cw, 760 * u), x0 = ImGui::GetCursorPosX() + (cw - w) * 0.5f;
                ImGui::SetCursorPosX(x0);
                ImVec2 hp = ImGui::GetCursorScreenPos();
                float hh = fminf(w * 250 / 720, body_h * 0.3f);
                splash_draw_rect(ImGui::GetWindowDrawList(), hp, ImVec2(w, hh), (float)ImGui::GetTime(), 10 * u, UI_PANEL);
                float wmh = fminf(hh * 0.27f, 68 * u);
                ui_draw_wordmark(ImGui::GetWindowDrawList(), ImVec2(hp.x + 22 * u, hp.y + hh - wmh - 16 * u), wmh, true);
                ImGui::Dummy(ImVec2(w, hh));
                ImGui::Dummy(ImVec2(0, 8 * u));
                ImGui::SetCursorPosX(x0);
                bool ready = status.empty() && !busy;
                ImGui::PushFont(g_ui.semibold);
                ImGui::SetWindowFontScale(16.0f / 14);
                // (the controller's cursor starts on Play. SetKeyboardFocusHere alone leaves ImGui's nav cursor hidden, and
                //  A / Enter press the selected item only while it shows: Play looked selected but did nothing until a
                //  d-pad move)
                if (!play_selected || enter) ImGui::SetKeyboardFocusHere(), ImGui::SetNavCursorVisible(true), play_selected = true;
                bool pressed = ui_button(tr("Play"), UI_BTN_PRIMARY, u, ICON_PLAY, ImVec2(0, 44 * u), ready);
                {   // SAVAGEWIND_LAUNCHER_PRESS_PLAY=<frame> (test): Play pressed on that frame of the Home page
                    static long press_at = getenv("SAVAGEWIND_LAUNCHER_PRESS_PLAY") ? atol(getenv("SAVAGEWIND_LAUNCHER_PRESS_PLAY")) : 0, home_frames;
                    if (press_at && ready && ++home_frames == press_at) pressed = true;
                }
                ImGui::SetWindowFontScale(1);
                ImGui::PopFont();
                if (pressed) {  // first PLAY ever: how to reach our menu, then the game
                    // (the note opens at the window's level, where menu_tip draws it: opened here, inside ##content,
                    //  its id was the child's, so it never showed and Play did nothing until menu_tip_seen was set)
                    if (!g_settings.menu_tip_seen) tip_then_play = true;
                    else play = true;
                }
                ImGui::SameLine(0, 10 * u);
                std::string swmm = swmm_find();
                if (!swmm.empty()) {
                    if (ui_button(tr("Open SWMM+"), UI_BTN_SECONDARY, u, ICON_PUZZLE, ImVec2(0, 44 * u)))
                        g_swmm_ask = swmm;  // (asked first: Configuration closes)
                } else if (ui_button(tr("Install SWMM+"), UI_BTN_SECONDARY, u, ICON_DOWNLOAD, ImVec2(0, 44 * u)))
                    swmm_install_ask();
                {
                    const char *note = tr("F1 in game opens the same settings");
                    float nw = ImGui::CalcTextSize(note).x * 12 / 14;
                    ImGui::SameLine(x0 + w - nw);
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 14 * u);
                    ImGui::SetWindowFontScale(12.0f / 14);
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_MUTED), "%s", note);
                    ImGui::SetWindowFontScale(1);
                }
                ImGui::Dummy(ImVec2(0, 10 * u));
                ImGui::SetCursorPosX(x0);
                ui_card_begin("##state", u, w);
                float inner = ImGui::GetContentRegionAvail().x;
                int rows = 0;
                // one line: an icon in its colour, the title and a muted line under it, a button on the right
                auto state_row = [&](const char *icon, ImU32 icol, const std::string &title, const std::string &sub,
                                     const char *btn, int kind) -> bool {
                    if (rows++) {
                        ImVec2 p = ImGui::GetCursorScreenPos();
                        ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x - 16 * u, p.y), ImVec2(p.x + inner + 16 * u, p.y), UI_BORDER);
                        ImGui::Dummy(ImVec2(0, 8 * u));
                    }
                    ImGui::PushID(title.c_str());
                    float y0 = ImGui::GetCursorPosY();
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(icol), "%s", icon);
                    ImGui::SameLine(0, 12 * u);
                    float bw = btn ? ImGui::CalcTextSize(tr(btn)).x + 30 * u : 0;
                    ImGui::BeginGroup();
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner - bw - 60 * u);
                    ImGui::TextUnformatted(title.c_str());
                    if (!sub.empty()) {
                        ImGui::SetWindowFontScale(12.0f / 14);
                        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_MUTED), "%s", sub.c_str());
                        ImGui::SetWindowFontScale(1);
                    }
                    ImGui::PopTextWrapPos();
                    ImGui::EndGroup();
                    bool hit = false;
                    if (btn) {
                        float y1 = ImGui::GetCursorPosY();
                        ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + inner - bw);
                        ImGui::SetCursorPosY(y0 + fmaxf(0, (y1 - y0 - 30 * u - ImGui::GetStyle().ItemSpacing.y) * 0.5f));
                        hit = ui_button(tr(btn), kind, u, NULL, ImVec2(bw, 30 * u), !busy);
                        ImGui::SetCursorPosY(fmaxf(y1, ImGui::GetCursorPosY()));
                    }
                    ImGui::Dummy(ImVec2(0, 2 * u));
                    ImGui::PopID();
                    return hit;
                };
                static std::string main_id;  // (read again after the game files change)
                if (!status.empty()) main_id.clear();
                if (status.empty()) {
                    if (main_id.empty() && !nso_build_id(g_root + "/exefs/main", &main_id)) main_id = "?";
                    std::string sub = trv("Version %s, with the update applied") + "  ·  " + main_id.substr(0, 16);
                    if (gamelib_compat()) sub += std::string("  ·  ") + tr("compatible mode (slower)");
                    if (state_row(ICON_CHECK, UI_GREEN, tr("Game files ready."), sub, "Game files", UI_BTN_SECONDARY))
                        nav = NAV_FILES, refresh_dlc();
                } else if (state_row(ICON_WARNING, UI_YELLOW, trv(busy ? "Setting up the game files..." : status),
                                     tr("Set up the game files to play."), "Set up", UI_BTN_PRIMARY))
                    nav = NAV_FILES, refresh_dlc();
                if (status.empty()) {
                    if (dlc_st.state == RT_DLC_READY) {
                        char t[96];
                        snprintf(t, sizeof t, tr("DLC %s ready."), dlc_st.version);
                        state_row(ICON_CHECK, UI_GREEN, t, tr("The Master Trials and The Champions' Ballad"), NULL, 0);
                    } else if (dlc_st.state == RT_DLC_NONE) {
                        if (state_row(ICON_INFO, UI_MUTED, tr("No downloadable content is set up."), "", "Game files", UI_BTN_SECONDARY))
                            nav = NAV_FILES, refresh_dlc();
                    } else if (state_row(ICON_WARNING, UI_YELLOW, tr("DLC not ready: see Game Files."), "", "Game files", UI_BTN_SECONDARY))
                        nav = NAV_FILES, refresh_dlc();
#ifndef SW_METAL
                    {   // the precompiled shaders were made by another translator or driver: the first play stutters until
                        // they are made again. Asked once.
                        static int stale = -1;
                        if (stale < 0) {
                            stale = shader_precompile_available() && shader_precompile_status(NULL, NULL, 0) == 2;
                            if (stale) fprintf(stderr, "[launcher] the precompiled shaders are out of date (a new driver or translator)\n");
                        }
                        if (stale && state_row(ICON_WARNING, UI_YELLOW, tr("Shaders out of date"),
                                               tr("This only needs to be done once and may take a while."), "Precompile",
                                               UI_BTN_SECONDARY)) {
                            stale = 0;
                            nav = NAV_FILES;
                            g_file_size.set_suspended(true);
                            pthread_mutex_lock(&g_lock);
                            g_busy = true;
                            pthread_mutex_unlock(&g_lock);
                            g_pc_only = true;
                            pthread_t t;
                            pthread_create(&t, NULL, precompile_thread, NULL);
                            pthread_detach(t);
                        }
                    }
#endif
                }
                if (update_st == UPDATE_AVAILABLE) {  // one click: SW Update takes over and this window goes away
                    char t[160];
                    snprintf(t, sizeof t, tr("Version %s is available."), update_version);
                    if (state_row(ICON_UPDATE, UI_BLUE, t, tr("Downloads, then sets up the new version by itself"), "Update",
                                  UI_BTN_PRIMARY) ||
                        (!busy && getenv("SAVAGEWIND_LAUNCHER_AUTOUPDATE"))) {  // (test: at once)
                        settings_save();
                        if (update_applies_here()) {
                            nav = NAV_FILES, page = SETUP;
                            set_job("");
                            g_file_size.set_suspended(true);
                            pthread_mutex_lock(&g_lock);
                            g_busy = true;
                            pthread_mutex_unlock(&g_lock);
                            pthread_t ut;
                            pthread_create(&ut, NULL, update_thread, NULL);
                            pthread_detach(ut);
                        } else if (update_apply_start()) exit(0);
                        else update_error = tr("SW Update could not be started. An antivirus may have removed it.");
                    }
                } else if (update_st == UPDATE_ERROR || !update_error.empty()) {
                    state_row(ICON_INFO, UI_MUTED, tr("Couldn't check for updates:"), update_error.empty() ? update_msg : update_error, NULL, 0);
                }
                {   // (the Mods page's, and what SWMM+ deployed: Play loads both)
                    static const SwmmMods none;
                    const SwmmMods &sm = g_settings.swmm_mods ? swmm_mods() : none;
                    int on = mods_enabled_count() + (int)sm.names.size();
                    char t[96];
                    if (on) snprintf(t, sizeof t, tr(on == 1 ? "1 mod on" : "%d mods on"), on);
                    std::string sub = tr("Mods from the Mods page, or BNPs through SWMM+");
                    if (!sm.names.empty()) {
                        std::string names;
                        for (size_t i = 0; i < sm.names.size() && i < 3; i++) names += (i ? ", " : "") + sm.names[i];
                        if (sm.names.size() > 3) names += " +" + std::to_string(sm.names.size() - 3);
                        char b[600];
                        snprintf(b, sizeof b, tr("From SWMM+: %s. Play loads them."), names.c_str());
                        sub = b;
                    }
                    if (state_row(ICON_PUZZLE, UI_TEXT_DIM, on ? t : tr("No mods on"), sub.c_str(), "Mods", UI_BTN_SECONDARY))
                        nav = 12;
                }
                {   // Old UI: the game's own Options screen with Savage Wind's pages (game_options.mm old_ui) instead of
                    // the Savage Wind menu, from the Options and Achievements buttons. Supported, not recommended.
                    bool old = g_settings.old_ui;
                    if (state_row(ICON_SLIDERS, old ? UI_ACCENT_LIGHT : UI_TEXT_DIM, tr(old ? "Old UI on" : "Old UI off"),
                                  tr("The game's own Options screen, with Savage Wind's settings as its pages, as in the "
                                     "first versions. It can look cluttered: we recommend the Savage Wind menu, it is "
                                     "easier to use. F1 still opens it."),
                                  old ? "Use new UI" : "Use old UI", UI_BTN_SECONDARY)) {
                        g_settings.old_ui = !old;
                        settings_save();
                    }
                }
                {   // Cheats: the developer launch option (SAVAGEWIND_DEV, as starting with -dev; launch_flags_ui.mm), so
                    // the console's cheats and the Cheats and Teleport tabs of the Savage Wind menu, from the next Play
                    bool cheats = launch_flags_dev();
                    if (state_row(ICON_MAGIC, cheats ? UI_ACCENT_LIGHT : UI_TEXT_DIM, tr(cheats ? "Cheats on" : "Cheats off"),
                                  tr("The console's cheats (give, tp, time, bloodmoon) and the Cheats and Teleport tabs of "
                                     "the F1 menu, from the next Play. What they change is saved with your game."),
                                  cheats ? "Disable cheats" : "Enable cheats", cheats ? UI_BTN_SECONDARY : UI_BTN_PRIMARY))
                        launch_flags_set_dev(!cheats);
                }
                ui_card_end();
                content_focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
            } else if (nav == NAV_GENERAL) {
                ui_page_title(tr("General"), tr("The problem report, the game's own fonts and launch options"), u, g_ui);
                if (enter) ImGui::SetKeyboardFocusHere(), ImGui::SetNavCursorVisible(true);
                prelaunch_tab(sc);
                content_focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
            } else if (nav >= 0) {
                g_bc_ready = status.empty(), g_bc_busy = busy;
                static bool running_cached = false;
                static Uint64 running_at = 0;
                if (nav == 0) {
                    Uint64 now = SDL_GetTicks();
                    if (!running_at || now - running_at >= 1000) running_cached = game_running(), running_at = now;
                }
                menu_page_draw(nav, sc, g_ui.body, g_ui.bold, g_ui.semibold, enter, nav == 0 && running_cached, page_before);
                if (int p = menu_page_goto_take(); p != -999) nav = p;
                content_focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
            } else {
                // ---- Game files: choose the folder with the game files, set up; once set up, delete or set up
                // again. The first start's is the welcome.
                bool welcome = g_setup_only && status == "No game files";
                ui_page_title(tr(welcome ? "Welcome to Savage Wind" : "Game files"),
                              welcome && !busy ? trv("Savage Wind needs your own copy of the game, version %s. Choose the folder "
                                                     "with its extracted files and set them up: the game starts when it's done.")
                                                     .c_str()
                                               : *nup_mount_path() ? tr("The game, played straight from your NUP file")
                                               : tr("Savage Wind's own copy of the game, made once from your dump"),
                              u, g_ui);
                bool back = false;
                pthread_mutex_lock(&g_lock);
                std::string src = g_src, job = g_job, job_hint = g_job_hint;
                bool failed = g_job_failed;
                pthread_mutex_unlock(&g_lock);
                bool ready = status.empty() && !busy;  // (set up: the window offers to delete them, or set them up again)
                bool shipped_release = post_update_shipped();
                // chosen: "Selected" with a green check (long paths ran over the label); the path is in the
                // explanation, and choosing again opens the picker again
                std::string src_v = tr(src.empty() || is_nup(src) ? "Choose..." : "Selected");
                auto check_left_of_value = [&](const std::string &v) {
                    ImVec2 rb = ImGui::GetItemRectMax(), ra = ImGui::GetItemRectMin();
                    float fs = ImGui::GetFontSize(), vw = ImGui::CalcTextSize(v.c_str()).x;
                    float x = rb.x - 16 * sc - vw - fs * 1.2f, cy = (ra.y + rb.y) * 0.5f, u = fs * 0.62f;
                    ImU32 g = IM_COL32(120, 220, 120, 255);
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    dl->AddLine(ImVec2(x, cy), ImVec2(x + u * 0.35f, cy + u * 0.35f), g, fs * 0.11f);
                    dl->AddLine(ImVec2(x + u * 0.35f, cy + u * 0.35f), ImVec2(x + u, cy - u * 0.4f), g, fs * 0.11f);
                };
                std::string src_d = trv("The folder with your own extracted game files: exefs (main, main.npdm, sdk...) and "
                                        "romfs, version %s with the update merged in. The game isn't included with Savage Wind.");
                if (!src.empty() && !is_nup(src)) src_d += std::string("\n\n") + tr("Chosen:") + " " + src;
                // the step that's running / its result, under the rows and in the Set up row's explanation
                const std::string &job_line = job;
                std::string ex_d = tr("Copies the game files Savage Wind needs and recompiles the game from them. This only "
                                      "needs to be done once and may take a while. Your own files aren't changed.");
                if (!job.empty())
                    ex_d += std::string("\n\n") + trv(job) + (job_hint.empty() ? "" : std::string(".\n") + trv(job_hint));
                std::string again_d = tr("Sets the game files up again from the folder chosen above, in place of Savage Wind's "
                                         "copy. With no folder chosen, builds the game code again from Savage Wind's copy. "
                                         "Saves and settings are kept.");

                // the controller's cursor starts on the first row (not the X), a few frames while the window lays out; going
                // through the sidebar's pages it stays there, until A
                static int seen_frame = -10, focus_first;  // (not drawn last frame: the window has just opened)
                if (seen_frame != ImGui::GetFrameCount() - 1) focus_first = side_moved ? 0 : 4;
                if (enter) focus_first = 4;
                seen_frame = ImGui::GetFrameCount();
                auto first_row = [&] {
                    if (focus_first > 0 && focus_first--) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                };
                // (Set up game files and Add to Steam: a bar under the rows, always in sight - as the last rows, they
                // were below the fold on a long page)
                if (!ready) g_nup_ask = false;
                bool setup_bar = !ready || (!g_confirm_delete && !g_nup_ask);
                // (converting, or the extracted copy's question: its first row is selected, for its text to be beside it from the start)
                static int asked, ask_first;
                const int asking = !ready || g_confirm_delete ? 0 : g_nup_ask ? 1 : folder_kept() && folder_ours() ? 2 * g_ask_copy : 0;
                if (asking != asked) ask_first = asking ? 4 : 0;  // (for a few frames: the window may just have opened)
                if (ask_first && ask_first--) opt_focus_first(true);
                asked = asking;
                opt_begin("##files", sc, setup_bar);
                if (ready && !g_setup_only) {
                    // DELETE: frees Savage Wind's copy (runtime/paths.c removes only what the setup made, only inside
                    // the data root). Saves, settings and the user's own files stay.
                    FileSizeCache::Value size = g_file_size.get();
                    char gb[128];
                    if (size.state == FileSizeCache::State::Ready) snprintf(gb, sizeof gb, "%.1f GB", size.bytes / 1e9);
                    else snprintf(gb, sizeof gb, "%s", tr(size.state == FileSizeCache::State::Pending ? "Calculating..." : "Unavailable"));
                    if (!asking) opt_section("Game files");
                    if (asking) {
                    } else if (!g_confirm_delete) {
                        if (opt_action("Delete game files", gb, "Frees the space Savage Wind's copy of the game files takes. "
                                       "Saves and settings are kept, and your own game files aren't touched: you can "
                                       "set the game files up again from them.", true))
                            g_confirm_delete = true, g_confirm_setup = false;
                        first_row();
                    } else {
                        if (opt_action_button("Yes, delete them", gb, "Deletes the extracted game files now.", OPT_BUTTON_DANGER)) {
                            g_file_size.invalidate();
                            bool ok = delete_game_files();
                            status = check_game_files(g_root);
                            refresh_dlc();
                            dlc_st = g_dlc;
                            if (ok) set_job("Game files deleted.");
                            else if (nup_inside_game_files(g_root.c_str())) set_nup_inside();
                            else set_job("Couldn't delete the game files", true, "They aren't in Savage Wind's data folder, "
                                         "so they were left alone.");
                            g_confirm_delete = false;
                        }
                        if (opt_action("Cancel", "", "Keeps the game files.", true)) g_confirm_delete = false;
                    }
                    if (!g_confirm_delete && g_nup_ask) {  // converting: what it means first, all of it beside every row
                        bool dlc = dlc_st.state == RT_DLC_READY;
                        std::string dir = g_nup_dir.empty() ? nup_default_dir() : g_nup_dir, file = nup_new_file(dir, dlc);
                        double have = free_gb(dir);
                        char num[700];
                        snprintf(num, sizeof num, tr("Now: %s in about %d files. As a NUP file: about %.1f GB in one file. Free on that disk: %.1f GB."),
                                 gb, dlc ? 48000 : 41000, nup_file_gb(dlc), have < 0 ? 0 : have);
                        std::string d = tr("Packs the extracted game files into one NUP file and plays the game from it. Nothing is built again, and "
                                           "saves, settings and mods stay as they are. Every file is compared before anything changes, and the "
                                           "extracted copy is only deleted if you say so at the end.");
                        d += std::string("\n\n") + num;
                        d += std::string("\n\n") + tr("In favour: one file instead of thousands, and quicker loading from a hard drive (24 s instead of 32 s "
                                                      "to enter the world on the one we tried). It plays at the same fps.");
                        d += std::string("\n\n") + tr("Against: it saves only a little space. Without the extracted copy, Savage Wind 0.7.2 and older, and "
                                                      "versions based on them, can't play from it, mods need SWMM+ 1.4.0 or later, and other programs "
                                                      "that read the folder won't find the game.");
                        d += std::string("\n\n") + tr("The file is your personal copy of the game: don't share it.");
                        d += "\n\n" + file;
                        opt_section("Convert to a NUP file");
                        if (opt_action("Folder for the NUP file", tr(g_nup_dir.empty() ? "Beside the game files" : "Another folder"), d.c_str(), true))
                            SDL_ShowOpenFolderDialog(picked_nup_dir, NULL, win, NULL, false);
                        first_row();
                        {
                            static char dir_buf[1024];
                            static std::string dir_shown = "?";
                            if (dir_shown != g_nup_dir) dir_shown = g_nup_dir, snprintf(dir_buf, sizeof dir_buf, "%s", g_nup_dir.c_str());
                            if (opt_text("Path of that folder", dir_buf, sizeof dir_buf, "Beside the game files", d.c_str()))
                                select_nup_dir(trim_folder_path(dir_buf)), dir_shown = "?";
                        }
                        if (opt_action_button("Convert", "", d.c_str(), OPT_BUTTON_PRIMARY) && room_for_nup(dir, nup_file_gb(dlc))) {
                            g_nup_ask = false;
                            pthread_detach(start_converting(file));
                        }
                        if (opt_action("Cancel", "", "Keeps the current game files.", true)) g_nup_ask = false;
                    } else if (!g_confirm_delete && !g_nup_ask) {
                        bool from_nup = gf_mounted((g_root + "/romfs").c_str()), kept = folder_kept(), ours = kept && folder_ours();
                        if (!kept) g_ask_copy = 0;
                        opt_section("NUP file");
                        char missed[1100];
                        NupMountState wrong = nup_mount_fallback(missed, sizeof missed);
                        if (wrong != NUP_MOUNT_NONE) {  // (said here too, not only in the log)
                            std::string wrong_d = tr("The game is played from the extracted copy beside it, which has the same files. Put the NUP file back "
                                                     "where it was, or connect its disk, and choose this to look again. Convert to a NUP file makes a new one.");
                            wrong_d += std::string("\n\n") + missed;
                            if (opt_action(wrong == NUP_MOUNT_MISSING ? NUP_GONE : wrong == NUP_MOUNT_CHANGED ? NUP_OTHER : NUP_BAD,
                                           tr("Extracted copy in use"), wrong_d.c_str(), true)) {
                                nup_unmount();
                                status = check_game_files(g_root);
                                refresh_dlc();
                            }
                        }
                        if (!from_nup) {
                            if (opt_action("Convert to a NUP file", "", "Packs the extracted game files into one file and plays the game from it. The next "
                                           "screen says what is good and bad about it before anything starts.", true))
                                g_nup_ask = true, g_confirm_setup = false, set_job("");
                        } else {
                            std::string copy_d = tr("The game is played from the NUP file, which has the same files: this copy isn't used while the NUP "
                                                    "file is there. With it, older versions of Savage Wind and other programs still find the game, and "
                                                    "the game is played from it if the NUP file is ever missing.");
                            const bool known = ours && freed_known();
                            const uint64_t freed = known ? g_freed.load() : 0;
                            const bool only = known && folder_only_copy(freed);
                            char frees[300];
                            if (!known) snprintf(frees, sizeof frees, "%s", tr("Calculating..."));
                            else if (freed < 100000000) snprintf(frees, sizeof frees, "%s", tr("Deleting it frees almost no space: its files are the same ones on the disk as in the folder you set up from."));
                            else snprintf(frees, sizeof frees, tr("Deleting it frees up to %.1f GB."), freed / 1e9);
                            const char *only_d = tr("This may be your only extracted copy of the game. If you delete it, the NUP file becomes the only one.");
                            copy_d += std::string("\n\n") + frees;
                            if (only) copy_d += std::string("\n\n") + only_d;
                            copy_d += "\n\n" + absolute_path(g_root);
                            if (ours && g_ask_copy) {
                                bool sure = g_ask_copy == 2;
                                std::string sure_d = std::string(only_d) + "\n\n" + frees + "\n\n" + absolute_path(g_root);
                                if (opt_action_button("Keep the extracted copy", "", sure ? sure_d.c_str() : copy_d.c_str(), OPT_BUTTON_PRIMARY)) g_ask_copy = 0;
                                if (!known) opt_disable_next();
                                if (opt_action_button(sure ? "Yes, delete it" : "Delete the extracted copy", "", sure ? sure_d.c_str() : copy_d.c_str(), OPT_BUTTON_DANGER)) {
                                    if (only && !sure) g_ask_copy = 2;
                                    else {
                                        g_file_size.invalidate();
                                        delete_extracted_copy();
                                        g_ask_copy = 0;
                                    }
                                }
                            } else if (ours) {
                                if (opt_action("Delete the extracted copy", tr("Not used"), copy_d.c_str(), true)) g_ask_copy = 1;
                            }
                            char need[300];
                            snprintf(need, sizeof need, tr("It needs about %.1f GB free where the game files are; there are %.1f GB."),
                                     dlc_st.state == RT_DLC_READY ? 16.6 : 15.2, fmax(0, free_gb(absolute_path(g_root))));
                            std::string back_d = tr(kept ? "Plays from the extracted copy again, after comparing every file of it with the NUP file. The NUP file "
                                                           "stays where it is."
                                                         : "Extracts the game files from the NUP file, compares every one and plays from them again, as older "
                                                           "versions of Savage Wind do. Nothing is built again. The NUP file stays where it is.");
                            if (!kept) back_d += std::string("\n\n") + need;
                            if (opt_action("Back to a folder", "", back_d.c_str(), true) &&
                                room_for_nup(absolute_path(g_root), kept ? 0 : dlc_st.state == RT_DLC_READY ? 16.6 : 15.2))
                                pthread_detach(start_converting(""));
                        }
                    }
                    if (!g_confirm_delete && !g_nup_ask) {  // the DLC set up (added from the folder chosen below), checking and removing it
                        std::string dlc_v = dlc_value_text(dlc_st);
                        std::string dlc_d = tr("Checks whether The Master Trials and The Champions' Ballad are complete and "
                                               "recognized by the game.");
                        if (dlc_st.state == RT_DLC_READY) {
                            char ok[256];
                            snprintf(ok, sizeof ok, tr("Both DLC are set up (aoc1 + aoc2, version %s). The title screen shows DLC Ver.%s."),
                                     dlc_st.version, dlc_st.version);
                            dlc_d += std::string("\n\n") + ok;
                        } else if (dlc_st.state == RT_DLC_NONE) {
                            dlc_d += std::string("\n\n") + tr("No downloadable content is set up.");
                        } else {
                            std::string head, hint;
                            dlc_problem_text(dlc_st, &head, &hint);
                            dlc_d += "\n\n" + head + ". " + hint;
                        }
                        opt_section("Downloadable content");
                        if (opt_action("Check downloadable content", dlc_v.c_str(), dlc_d.c_str(), true)) {
                            g_file_size.set_suspended(true);
                            pthread_mutex_lock(&g_lock);
                            g_busy = true;
                            pthread_mutex_unlock(&g_lock);
                            g_stay_on_setup = true;
                            pthread_t t;
                            pthread_create(&t, NULL, dlc_check_thread, NULL);
                            pthread_detach(t);
                        }
                        if (dlc_st.state == RT_DLC_READY) check_left_of_value(dlc_v);
                        std::string dl = dlc_folders_list(dlc_st.present_mask);
                        bool in_nup = gf_mounted((g_root + "/aoc1").c_str());  // (the player's own file: nothing to remove)
                        if (dl.empty() || in_nup) opt_disable_next();
                        if (opt_action("Remove downloadable content", in_nup ? tr("In the NUP file") : dl.empty() ? tr("Not set up") : dl.c_str(),
                                       in_nup ? tr("The DLC comes in the NUP file the game is played from. To play without it, set up "
                                                   "from a NUP file that has none.")
                                       : tr("The Master Trials and The Champions' Ballad, from your own copy of them. To add "
                                          "them, choose the folder with their extracted RomFS (or the game's folder, if "
                                          "they're in it) below and set up. Removing them keeps your saves."), true)) {
                            g_file_size.invalidate();
                            remove_dlc(g_root);
                            refresh_dlc();
                            set_job("Downloadable content removed.");
                        }
                    }
#ifndef SW_METAL
                    if (!g_confirm_delete && !g_nup_ask && shader_precompile_available()) {  // all the shaders, now (or again)
                        char date[32] = "";
                        int nsh = 0, pst = shader_precompile_status(&nsh, date, sizeof date);
                        std::string pd = tr("Translates and compiles every shader of the game now, so that none stutters the "
                                            "first time it is drawn, also in places never visited. Takes a few minutes and "
                                            "about 1.5 GB of disk.");
                        if (pst) {
                            char sum[200];
                            snprintf(sum, sizeof sum, tr("%d shaders, %s"), nsh, date);
                            pd += std::string("\n\n") + tr("Last time:") + " " + sum;
                        }
                        if (pst == 2) pd += std::string("\n") + tr("Savage Wind's shader translator or the graphics driver has changed "
                                                                       "since: run it again.");
                        opt_section("Shaders");
                        if (opt_action("Precompile shaders", tr(pst == 1 ? "Done" : pst == 2 ? "Run again" : "Not done"), pd.c_str(),
                                       true)) {
                            g_file_size.set_suspended(true);
                            pthread_mutex_lock(&g_lock);
                            g_busy = true;
                            pthread_mutex_unlock(&g_lock);
                            g_pc_only = true;
                            pthread_t t;
                            pthread_create(&t, NULL, precompile_thread, NULL);
                            pthread_detach(t);
                        }
                    }
#endif
                    if (!g_confirm_delete && !g_nup_ask && dlss_fetch_offered()) {  // NVIDIA's DLSS libraries, now (or again)
                        bool have = dlss_fetch_present();
                        opt_section("NVIDIA DLSS");
                        // Don't grey this once the library is there: a grey row reads as "DLSS is unavailable".
                        if (opt_action("NVIDIA DLSS", tr(have ? "Downloaded" : "Not downloaded"), k_dlss_text, true) && !have) {
                            pthread_mutex_lock(&g_lock);
                            g_busy = true;
                            pthread_mutex_unlock(&g_lock);
                            pthread_t t;
                            pthread_create(&t, NULL, dlss_fetch_thread, NULL);
                            pthread_detach(t);
                        }
                    }
                    if (!g_confirm_delete && !g_nup_ask && xess_fetch_offered()) {  // Intel's XeSS library, now (or again)
                        bool have = xess_fetch_present();
                        opt_section("Intel XeSS");
                        if (have) opt_disable_next();
                        if (opt_action("Intel XeSS", tr(have ? "Downloaded" : "Not downloaded"), k_xess_text, true)) {
                            pthread_mutex_lock(&g_lock);
                            g_busy = true;
                            pthread_mutex_unlock(&g_lock);
                            pthread_t t;
                            pthread_create(&t, NULL, xess_fetch_thread, NULL);
                            pthread_detach(t);
                        }
                    }
                }
                if (!ready || (!g_confirm_delete && !g_nup_ask)) {  // choose the folder, set up (again: from it, or the game code alone)
                    opt_section(!ready ? "Your copy of the game" : "Set up again");
                    if (busy) opt_disable_next();
                    if (opt_action("Game files folder", src_v.c_str(), src_d.c_str(), true))
                        SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                    if (!src.empty() && !is_nup(src)) check_left_of_value(src_v);
                    {   // or a NUP file
                        static const SDL_DialogFileFilter nup_f[] = {{"NUP", "nup"}};  // i18n-skip
                        bool chosen = is_nup(src);
                        std::string nup_v = tr(chosen ? "Selected" : "Choose...");
                        std::string nup_d = trv("Instead of a folder: a NUP file (.nup) with your own copy of the game, version %s, "
                                                "with no DLC or with both. A game packed in several files (its update, its DLC) "
                                                "is read whole when they are beside this one.");
                        nup_d += std::string("\n\n") + tr("The game is played straight from it, without a second copy on the disk: "
                                                         "keep the file where it is.");
                        if (chosen) nup_d += std::string("\n\n") + tr("Chosen:") + " " + src;
                        else if (*nup_mount_path()) nup_d += std::string("\n\n") + nup_mount_path();
                        if (busy) opt_disable_next();
                        if (opt_action("Or a NUP file", nup_v.c_str(), nup_d.c_str(), true))
                            SDL_ShowOpenFileDialog(picked_nup, NULL, win, nup_f, 1, NULL, false);
                        if (chosen) check_left_of_value(nup_v);
                    }
                    if (busy) opt_disable_next();
                    {
                        static char path_buf[1024];
                        static std::string last_synced_src;
                        if (src != last_synced_src) {
                            snprintf(path_buf, sizeof path_buf, "%s", src.c_str());
                            last_synced_src = src;
                        }
                        if (opt_text("Folder path", path_buf, sizeof path_buf, "Type or paste path...",
                                     "Enter the path to your extracted game files folder directly if the system folder picker does not open.")) {
                            std::string p = trim_folder_path(path_buf);
                            select_game_folder(p);
                            last_synced_src = p;
                            snprintf(path_buf, sizeof path_buf, "%s", p.c_str());
                        }
                    }
                    {   // where Savage Wind's copy goes
                        pthread_mutex_lock(&g_lock);
                        std::string dest = g_dest;
                        pthread_mutex_unlock(&g_lock);
                        if (dest.empty()) dest = g_root;
                        bool own = dest == RT_GAME_DIR_DEFAULT;
                        std::string place_d = tr("Where Savage Wind keeps its copy of the game files (15 to 17 GB), for example on "
                                                 "another disk. It makes its own folder in the one you choose. Saves and settings stay in "
                                                 "Savage Wind's folder: choose that one to go back to it. With game files already set up, "
                                                 "Set up game files moves them there.");
                        place_d += "\n\n" + absolute_path(dest);
                        if (busy) opt_disable_next();
                        if (opt_action("Place for the game files", tr(own ? "Savage Wind's folder" : "Another folder"), place_d.c_str(), true))
                            SDL_ShowOpenFolderDialog(picked_place, NULL, win, NULL, false);
                        if (busy) opt_disable_next();
                        static char place_buf[1024];
                        static std::string place_shown = "?";
                        if (place_shown != dest) {
                            place_shown = dest;
                            snprintf(place_buf, sizeof place_buf, "%s", own ? "" : dest.c_str());
                        }
                        if (opt_text("Path of that place", place_buf, sizeof place_buf, "Savage Wind's folder",
                                     "Type or paste a folder for the game files if the system folder picker does not open. Empty: Savage Wind's folder.")) {
                            select_place(trim_folder_path(place_buf));
                            place_shown = "?";
                        }
                    }
                    if (!ready) {
                        first_row();
                        opt_section("Set up");
                    }
#ifndef SW_METAL
                    if (shader_precompile_available()) {
                        if (busy) opt_disable_next();
                        {   // the background (ui/splash.mm), from the next start
                            static const char *const pics[START_PICTURE_COUNT] = {"Savage Wind", "A screenshot", "Latest save"};
                            if (opt_choice("Background", &g_settings.start_picture, pics, START_PICTURE_COUNT,
                                           START_PICTURE_SCREENSHOT, "The picture behind this screen and while the game loads. A splash.jpg or splash.png of yours in the data folder always comes first."))
                                settings_save();
                            if (opt_toggle("Loading picture", &g_settings.boot_picture, true, "Shows that picture while the game loads. Turned off, the window stays black until the game's title screen: loading takes just as long."))
                                settings_save();
                        }
                        if (opt_toggle("Precompile all shaders", &g_settings.precompile_shaders, true,
                                       "After the setup, and at a start when they are missing or out of date (a new graphics "
                                       "driver, another PC), translates and compiles every shader of the game, so that none "
                                       "stutters the first time it is drawn, also in places never visited. A few more "
                                       "minutes and about 1.5 GB of disk. It can be done later too, from the game "
                                       "files page of Savage Wind Configuration."))
                            settings_save();
                    }
#endif
                    if (dlss_fetch_offered() && !dlss_fetch_present()) {  // (an NVIDIA driver, NVIDIA's DLLs not here)
                        if (busy) opt_disable_next();
                        if (opt_toggle("Download NVIDIA DLSS", &g_settings.dlss_download, true, k_dlss_text))
                            settings_save();
                    }
                    if (xess_fetch_offered() && !xess_fetch_present()) {  // (an Intel graphics card, Intel's DLL not here)
                        if (busy) opt_disable_next();
                        if (opt_toggle("Download Intel XeSS", &g_settings.xess_download, true, k_xess_text))
                            settings_save();
                    }
#ifndef SW_METAL
                    {   // Savage Wind's own colour look (runtime/color_grade.h): on at the first setup unless the player
                        // chose a LUT before; Options > Colour changes it later. It comes with the Vivid colour preset,
                        // which suits the LUT best (the user's pick); turning the look off puts Natural back from Vivid.
                        const int vivid = 3;  // (color_grade.c g_color_presets)
                        if (!ready && !g_settings.color_lut_set) {
                            snprintf(g_settings.color_lut, sizeof g_settings.color_lut, "%s", COLOR_LUT_RECOMMENDED);
                            g_settings.color_lut_strength = COLOR_LUT_RECOMMENDED_STRENGTH;
                            g_settings.color_lut_set = true;
                            if (color_preset_current() == 0) color_preset_apply(vivid);
                        }
                        bool look = !strcmp(g_settings.color_lut, COLOR_LUT_RECOMMENDED);
                        if (busy) opt_disable_next();
                        if (opt_toggle("Savage Wind colour look", &look, true,
                                       "Recommended. The game's picture with Savage Wind's own colour look. Change it or turn it off any time in the game's Options > "
                                       "Colour (LUT).")) {
                            snprintf(g_settings.color_lut, sizeof g_settings.color_lut, "%s", look ? COLOR_LUT_RECOMMENDED : "");
                            g_settings.color_lut_strength = look ? COLOR_LUT_RECOMMENDED_STRENGTH : 100;
                            if (look && color_preset_current() == 0) color_preset_apply(vivid);
                            else if (!look && color_preset_current() == vivid) color_preset_apply(0);
                            settings_save();
                        }
                    }
#endif
                    // Companion apps (map and tracker apps): the read-only companion socket (runtime/control.h).
                    // On opens it at once; off takes effect at the next start. No app is named: supported, not
                    // promoted.
                    if (opt_toggle("Companion apps", &g_settings.companion_apps, false,
                                   "Lets companion apps on this computer, such as a live map or a checklist, show "
                                   "where Link is while you play. They can only read the game, never change it, and "
                                   "only apps on this computer can connect. Turning it off takes effect the next time "
                                   "Savage Wind starts.")) {
                        if (g_settings.companion_apps) control_companion_start(CONTROL_COMPANION_PORT);
                        settings_save();
                    }
                    if (shipped_release) {  // (runtime/post_update.h)
                        if (const char *by = update_launcher())  // (installed by a launcher, which updates it: a row that
                            opt_action("Check for updates", by,  //  only says so - pressing it does nothing)
                                       "Updates come from the launcher that installed Savage Wind (named on the right). "
                                       "After it updates Savage Wind, the next start sets the new version up by itself.");
                        else if (opt_toggle("Check for updates", &g_settings.check_updates, true,
                                            "When Savage Wind Configuration opens, asks GitHub if there is a new version and "
                                            "offers it. Nothing is installed until you press Update."))
                            settings_save();
                        if (!update_launcher()) {  // the update channel (runtime/post_update.h update_channel_apply)
                            static const char *const channels[] = {"Stable", "Nightly"};
                            int ch = update_channel_nightly() ? 1 : 0;
                            if (opt_choice("Updates", &ch, channels, 2, 0,
                                           "Stable: the releases. Nightly: a test build made from every change, before it "
                                           "is in a release; it can have new bugs, and the bug reports from it help most. "
                                           "Going back to Stable offers the latest release.", false)) {
                                g_settings.update_channel = ch ? 2 : 1;
                                settings_save();
                                if (g_settings.check_updates) update_check_again();
                            }
                        }
                        if (opt_toggle("Open this screen first", &g_settings.start_in_config, true,
                                       "Starting Savage Wind opens this screen, where updates are offered. Turned off, "
                                       "savagewind.exe goes straight into the game."))
                            settings_save();
                    }
                }
                if (failed && !busy && post_update_can_rollback()) {  // (the previous version's files are still there)
                    if (opt_action_button("Go back to the previous version", "", tr("Puts back the version you had before this update. "
                                   "Your saves and game files are kept."), OPT_BUTTON_PRIMARY)) {
                        settings_save();
                        if (update_rollback_start()) exit(0);
                    }
                }
                if (!busy && !g_confirm_delete && !g_nup_ask) {  // (also while setting up: the game code build is when many decide)
                    opt_section("Developer options");
                    bool dev = launch_flags_dev();
                    if (opt_toggle("Developer options", &dev, false, k_dev_options_desc)) launch_flags_set_dev(dev);
                }
                if (!job_line.empty()) {  // the current step / result
                    ImGui::Dummy(ImVec2(0, 14 * sc));
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextColored(failed ? ImVec4(1, 0.5f, 0.4f, 1) : busy ? ImVec4(0.93f, 0.76f, 0.33f, 1)
                                              : ImVec4(0.45f, 0.95f, 0.55f, 1), "%s", trv(job_line).c_str());
                    if (failed && !job_hint.empty())  // (what to do next, in the rows' own text colour)
                        ImGui::TextColored(ImVec4(0.86f, 0.85f, 0.80f, 1), "%s", trv(job_hint).c_str());
                    // (below the fold once there are game files: a setup that has just stopped shows why)
                    static std::string shown;
                    static int scroll;
                    std::string now = failed ? job + job_hint : "";
                    if (now != shown) shown = now, scroll = failed ? 4 : 0;  // (a few frames: the text's height settles)
                    if (scroll > 0) scroll--, ImGui::SetScrollHereY(1.0f);
                    ImGui::PopTextWrapPos();
                }
                if (g_setup_only && !busy) {  // where the rest is, later
                    ImGui::Dummy(ImVec2(0, 14 * sc));
                    ImGui::PushTextWrapPos(0);
#ifdef _WIN32
                    ImGui::TextDisabled("%s", tr("To change settings or the game files later, open Savage Wind Configuration."));
#elif defined(__APPLE__)
                    ImGui::TextDisabled("%s", tr("To change settings or the game files later, hold Option while you open Savage Wind."));
#else
                    ImGui::TextDisabled("%s", tr("To change settings or the game files later, start Savage Wind with --config."));
#endif
                    ImGui::PopTextWrapPos();
                }
                if (setup_bar) {  // the page's actions: Add to Steam, then Set up game files. The next step has the accent:
                    // setting up at first, Add to Steam once set up (setting up again is the rare one)
                    // (set up already: asked first, a misclick would throw away the game code build and its shaders, #1079)
                    bool confirm = ready && g_confirm_setup && !busy, steam = !confirm && steam_supported();
                    opt_footer(confirm || steam ? 2 : 1);
                    bool start_setup = false;
                    if (confirm) {
                        if (opt_footer_button("Cancel", "", "Keeps the current game files.", OPT_BUTTON_SECONDARY)) g_confirm_setup = false;
                        if (opt_footer_button("Yes, set up again", "", "Re-extracts and recompiles the game files now.", OPT_BUTTON_PRIMARY))
                            g_confirm_setup = false, start_setup = true;
                    } else {
                        if (steam) {
                            bool sb = g_steam_busy;
                            if (sb || busy) opt_disable_next();
                            if (opt_footer_button("Add to Steam", sb ? tr("Working...") : "", tr("Adds two entries to your Steam library: Savage Wind, which goes straight into the game, and Savage Wind Configuration. Steam closes for a moment and opens again. Do it again if you move this folder."), ready ? OPT_BUTTON_PRIMARY : OPT_BUTTON_SECONDARY)) {
                                g_steam_busy = true;
                                set_job(tr("Add to Steam") + std::string("..."));
                                pthread_t st;
                                pthread_create(&st, NULL, steam_thread, NULL);
                                pthread_detach(st);
                            }
                        }
                        if (busy || (src.empty() && !check_copied_files(g_root).empty())) opt_disable_next();
                        if (opt_footer_button("Set up game files", busy ? tr("Working...") : "", ready ? again_d.c_str() : ex_d.c_str(),
                                              !ready ? OPT_BUTTON_PRIMARY : OPT_BUTTON_SECONDARY)) {
                            if (ready) g_confirm_setup = true;
                            else start_setup = true;
                        }
                    }
                    if (start_setup) {
                        settings_save();  // (the colour look as chosen above)
                        g_file_size.set_suspended(true);
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                }
                opt_end();
                if ((g_confirm_delete || g_confirm_setup || g_nup_ask || g_ask_copy) && !busy && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                                              ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    g_confirm_delete = g_confirm_setup = g_nup_ask = false, g_ask_copy = 0, back = true;  // (B / Esc: back out of the question first)
                content_focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
                static bool test_busy = getenv("SAVAGEWIND_LAUNCHER_SHOT") && strstr(getenv("SAVAGEWIND_LAUNCHER_SHOT"), ":extracting");
                static bool test_convert = getenv("SAVAGEWIND_LAUNCHER_SHOT") && strstr(getenv("SAVAGEWIND_LAUNCHER_SHOT"), ":converting");
                if (busy || test_busy || test_convert) {  // working: everything dimmed, a card with a progress bar in front (input waits)
                    ImDrawList *fg = ImGui::GetForegroundDrawList();
                    ImVec2 o = ImGui::GetMainViewport()->Pos;
                    fg->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), IM_COL32(0, 0, 0, 150));
                    // (the dimming and the card are only drawn: an empty, see-through window over all of it takes the
                    //  mouse, the wheel and the controller's cursor, so nothing under it can be pressed until the work ends)
                    ImGui::SetNextWindowPos(o);
                    ImGui::SetNextWindowSize(ds);
                    ImGui::SetNextWindowFocus();
                    ImGui::Begin("##busy", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                                     ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
                    bool converting = g_converting || test_convert;
                    float f = test_busy ? 0.42f : extract_progress();
                    // (while the game code is built: what's happening, on whose files - runtime/gamebuild.c)
                    bool recompiling = g_build_frac >= 0, dlc_check = g_dlc_checking;
                    const char *title = tr(dlc_check ? "Downloadable content"
                                           : recompiling ? "Recompiling the game" : "Setting up the game files");
                    const char *notes[3] = {tr("This only needs to be done once and may take a while."),
                                            tr("Esc or B stops it: what is done is kept."), NULL};
                    int nnotes = dlc_check ? 0 : recompiling ? 1 : 0;
                    if (update_apply_progress() >= 0) {
                        f = update_apply_progress();
                        title = tr("Updating Savage Wind");
                        nnotes = 0;
                    }
#ifndef SW_METAL
                    bool shaders = g_precompiling;
                    if (shaders) {
                        f = shader_precompile_progress(&g_pc);
                        title = tr("Precompiling shaders");
                        nnotes = 2;
                        // (which graphics card builds them: on a laptop with two, the one the game will draw with, #1502)
                        static char gpu_note[200];
                        if (const char *gpu = renderer_gpu_name()) {
                            snprintf(gpu_note, sizeof gpu_note, tr("Graphics card: %s"), gpu);
                            notes[nnotes++] = gpu_note;
                        }
                        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
                            atomic_store(&g_pc.cancel, true);
                    }
#endif
                    static char left_note[160];
                    if (converting) {
                        int left = -1;
                        f = test_convert ? 0.42f : conv_progress(&left);
                        if (test_convert) left = 2;
                        title = tr(g_conv_file.empty() && !test_convert ? "Back to a folder" : "Convert to a NUP file");
                        if (left > 0) snprintf(left_note, sizeof left_note, tr("About %d min left"), left);
                        else snprintf(left_note, sizeof left_note, "%s", tr("Working out how long it takes..."));
                        notes[0] = left_note, notes[1] = tr("Cancel, Esc or B stops it and leaves everything as it was."), nnotes = 2;
                        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) g_conv_cancel = true;
                    }
                    if (g_dlss_fetching) f = g_dlss_frac, title = tr("Downloading NVIDIA DLSS"), nnotes = 0;
                    if (g_xess_fetching) f = g_xess_frac, title = tr("Downloading Intel XeSS"), nnotes = 0;
                    ImFont *tf = g_ui.bold, *bf = g_ui.body;
                    float tfs = 20 * u, sfs = 14 * u, nfs = 13 * u;
                    ImVec2 ts = tf->CalcTextSizeA(tfs, FLT_MAX, 0, title);
                    float line_h = bf->CalcTextSizeA(sfs, FLT_MAX, 0, "A").y;
                    float pw = fminf(ds.x * 0.6f, 560 * u), bar_y = 28 * u + ts.y + 20 * u;
                    for (int i = 0; i < nnotes; i++)  // (wide enough for its text, within the window)
                        pw = fmaxf(pw, bf->CalcTextSizeA(nfs, FLT_MAX, 0, notes[i]).x + 64 * u);
                    pw = fminf(fmaxf(pw, ts.x + 64 * u), ds.x - 32 * u);
                    const float ch = 36 * u;  // (converting: a Cancel button under it, for the mouse and touch)
                    float ph = bar_y + 6 * u + 18 * u + line_h + (nnotes ? 10 * u + nnotes * line_h : 0) + 28 * u + (converting ? ch + 16 * u : 0);
                    ImVec2 a(o.x + (ds.x - pw) * 0.5f, o.y + (ds.y - ph) * 0.5f), b(a.x + pw, a.y + ph);
                    fg->AddRectFilled(a, b, UI_RAISED, 10 * u);
                    fg->AddRect(a, b, UI_BORDER, 10 * u, 0, 1.0f);
                    fg->AddText(tf, tfs, ImVec2(a.x + 32 * u, a.y + 28 * u), UI_TEXT, title);
                    ImVec2 ba(a.x + 32 * u, a.y + bar_y), bb(b.x - 32 * u, a.y + bar_y + 6 * u);
                    fg->AddRectFilled(ba, bb, UI_TRACK, 3 * u);
                    if (f > 0) fg->AddRectFilled(ba, ImVec2(ba.x + (bb.x - ba.x) * f, bb.y), UI_ACCENT, 3 * u);
                    char line[200];
#ifndef SW_METAL
                    std::string step = shaders ? precompile_line() : tr(test_busy ? "Setting up the game files..." : test_convert ? "Packing the game files..." : job.c_str());
#else
                    std::string step = tr(test_busy ? "Setting up the game files..." : job.c_str());
#endif
                    if (dlc_check) snprintf(line, sizeof line, "%s", step.c_str());
                    else snprintf(line, sizeof line, "%s   %d%%", step.c_str(), (int)(f * 100));
                    fg->AddText(bf, sfs, ImVec2(a.x + 32 * u, bb.y + 18 * u), UI_TEXT_DIM, line);
                    for (int i = 0; i < nnotes; i++)
                        fg->AddText(bf, nfs, ImVec2(a.x + 32 * u, bb.y + 18 * u + (i + 1) * line_h + 10 * u), UI_MUTED, notes[i]);
                    if (converting) {
                        const char *c = tr(g_conv_cancel ? "Stopping..." : "Cancel");
                        ImVec2 cs = bf->CalcTextSizeA(sfs, FLT_MAX, 0, c), cb(b.x - 32 * u, b.y - 24 * u), ca(cb.x - fmaxf(120 * u, cs.x + 40 * u), cb.y - ch);
                        ImGui::SetCursorScreenPos(ca);
                        if (ImGui::InvisibleButton("##stop", ImVec2(cb.x - ca.x, cb.y - ca.y))) g_conv_cancel = true;
                        fg->AddRectFilled(ca, cb, ImGui::IsItemHovered() ? UI_TRACK : UI_RAISED, 6 * u);
                        fg->AddRect(ca, cb, UI_BORDER, 6 * u, 0, 1.0f);
                        fg->AddText(bf, sfs, ImVec2((ca.x + cb.x - cs.x) * 0.5f, (ca.y + cb.y - cs.y) * 0.5f), UI_TEXT, c);
                    }
                    ImGui::End();
                }
                if (back) content_focus = false;  // (that B was the question's)
            }
            ImGui::EndChild();
            // B / Esc: in a page with the controller's cursor, back to its sidebar item; on the sidebar, back Home
            {
                int cap_dev;
                bind_capture_active(&cap_dev, NULL, NULL);
                bool b = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
                if (b && !popup_open && !typing && !busy && cap_dev < 0 && !saves_tab_busy() && !(nav == NAV_FILES && !content_focus && (g_confirm_delete || g_confirm_setup || g_nup_ask || g_ask_copy))) {
                    if (content_focus && ImGui::GetCurrentContext()->NavCursorVisible) focus_side_req = nav;
                    else if (side_focus && nav != NAV_HOME && !g_setup_only) {
                        bind_capture_cancel();
                        settings_save();
                        nav = NAV_HOME, focus_side_req = NAV_HOME, page = MAIN, last_page = MAIN;
                    }
                }
            }
            {   // the status bar: how things stand on the left; the game, its DLC, mods and this version on the right
                pthread_mutex_lock(&g_lock);
                std::string job_now = g_job;
                pthread_mutex_unlock(&g_lock);
                ImFont *font = g_ui.body;
                float fs = 12 * u, y = ds.y - foot + (foot - fs) * 0.5f;
                const char *icon = ICON_CHECK;
                ImU32 icol = UI_GREEN;
                std::string text = tr("Ready");
                if (busy) icon = ICON_ROTATE, icol = UI_BLUE, text = job_now.empty() ? tr("Working...") : trv(job_now);
                else if (!status.empty()) icon = ICON_WARNING, icol = UI_YELLOW, text = trv(status);
                wdl->AddText(font, fs, ImVec2(12 * u, y), icol, icon);
                wdl->AddText(font, fs, ImVec2(12 * u + fs * 1.6f, y), UI_TEXT_DIM, text.c_str());
                std::string right;
                auto add = [&](const std::string &part) { right += (right.empty() ? "" : "   \xc2\xb7   ") + part; };  // (i18n-skip)
                if (status.empty()) add(trv("Game %s"));
                if (status.empty() && dlc_st.state == RT_DLC_READY) add(std::string("DLC ") + dlc_st.version);  // (i18n-skip)
                {
                    int on = mods_enabled_count() + (g_settings.swmm_mods ? (int)swmm_mods().names.size() : 0);
                    char m[48];
                    snprintf(m, sizeof m, tr(on == 1 ? "%d mod" : "%d mods"), on);
                    add(m);
                }
                add(std::string("Savage Wind ") + SW_VERSION);  // (i18n-skip)
                float rw = font->CalcTextSizeA(fs, FLT_MAX, 0, right.c_str()).x;
                wdl->AddText(font, fs, ImVec2(ds.x - 14 * u - rw, y), UI_TEXT_DIM, right.c_str());
            }

            // the first start's note on where the settings are: after Play, or in setup mode once the game files are
            // ready; OK starts the game
            if (different_open) ImGui::OpenPopup("##different"), different_open = false;
            if (different_note(s) && different_then_play) {
                different_then_play = false;
                if (g_settings.menu_tip_seen) play = true;
                else tip_then_play = true;
            }
            if (g_tip_test) ImGui::OpenPopup("##menutip"), g_tip_test = false;
            if (tip_then_play) ImGui::OpenPopup("##menutip"), tip_then_play = false;
            if (menu_tip(s)) play = true;
            swmm_question(s);  // (an SWMM+ button: Configuration closes for it)
            swmm_install_dialog(s);  // (Install SWMM+: asked, then installed and set up)
            ImGui::End();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();

            ImGui::Render();
#ifdef SW_METAL
            ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
            [enc endEncoding];
            id<MTLTexture> shot = nil;
            if (shot_at && ++frame == shot_at) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:drawable.texture.pixelFormat
                                             width:drawable.texture.width height:drawable.texture.height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                shot = [dev newTextureWithDescriptor:td];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:drawable.texture toTexture:shot];
                [bl endEncoding];
            }
            [cb presentDrawable:drawable];
            [cb commit];
            if (shot) {
                [cb waitUntilCompleted];
                save_png(shot, getenv("SAVAGEWIND_SHOT_PATH") ? getenv("SAVAGEWIND_SHOT_PATH") : "build/launcher.png");
                exit(0);
            }
#else
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            bool shot = shot_at && ++frame == shot_at;
            vk_frame_end(shot ? getenv("SAVAGEWIND_SHOT_PATH") ? getenv("SAVAGEWIND_SHOT_PATH") : "build/launcher.png" : NULL);
            if (shot) exit(0);
            if (pictures < 2) pictures++;
            if (!shown) {
                rec_drain();  // (the picture goes to the window on the recorder thread)
                ui_window_show();
                shown = true;
                fprintf(stderr, "[launcher] the window's first picture: %.0f ms\n", (plat_now_ns() - start_ns) / 1e6);
            }
#endif
        }
        // At most 60 frames a second, 20 without focus (#131): the present mode is the game's (Video > VSync), and with
        // Fast (mailbox) or Off nothing else held this screen back, so it drew at the display's rate or faster (half a
        // GPU on a 240 Hz display) for a picture that moves slowly, also while the setup builds the game code.
        if (!shot_at) {
            static uint64_t next;
            uint64_t now = plat_now_ns(), period = 1000000000ull / (SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS ? 60 : 20);
            if (next > now + period) next = now;  // (focus came back, or the clock jumped)
            if (next > now) plat_sleep_until_ns(next);
            next = (next > now ? next : now) + period;
        }
    }
    // play: cancel the size traversal before handing the window to the game
    g_file_size.stop();
    if (own_window) {
        winsize_config_note(win, true);  // (saved below)
        winsize_config_mode(false), winsize_apply(win);  // (the game's own Video settings: fullscreen...)
    }
    settings_save();
    SDL_SetWindowTitle(win, "Savage Wind");
    splash_unload();
    saves_tab_unload();
    ui_wordmark_free();  // (its texture is this context's renderer's)
#ifdef SW_METAL
    ImGui_ImplMetal_Shutdown();
#else
    vk_imgui_backend_shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
}
