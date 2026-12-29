// Where Savage Wind keeps its files (runtime/paths.c).
//
// Data root: everything the app writes or the user brings - extracted/ (game files), save/,
// cache/ (shaders / pipelines), fonts/ (imported), savagewind.ini. rt_paths_init() picks it and makes it the
// working directory, so the rest of the runtime opens those by their relative names. In order:
//   1. SAVAGEWIND_DATA_ROOT (tests, scratch installs)
//   2. dev / portable mode: the starting directory already has extracted/ (a source checkout: `./build/savagewind
//      extracted`, the test scripts) - used as is
//   3. macOS: ~/Library/Application Support/local.savagewind (the .app bundle itself is never written to)
//      Windows: the folder of the .exe (portable, no installer); refuses to start, with a message, if not writable
//      Linux: $XDG_DATA_HOME/savagewind (~/.local/share/savagewind)
//
// Resources: files that ship with the app (helper programs, the window icon) - next to the executable (the
// Windows folder, the .app's Contents/MacOS), in the .app's Contents/Resources, or in the source tree.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "game_file_size.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RT_BUNDLE_ID "local.savagewind"

void rt_paths_init(void);         // first thing in main(), after plat_init
const char *rt_data_root(void);   // absolute
const char *rt_start_dir(void);   // the working directory at startup, before rt_paths_init moved into the data root
// Where the data root will be, before rt_paths_init (which also makes the folder and moves into it): for what has to be
// read at the very start (runtime/launch_flags_boot.c). Same choice, nothing created.
bool rt_peek_data_root(char *out, size_t n);
bool rt_dev_mode(void);           // dev / portable mode (rule 2 above): e.g. a source checkout

// A shipped file: `name` next to the executable or in Contents/Resources, else `dev_rel` in the source tree (the
// starting directory or the executable's parent; NULL = shipped builds only). Absolute path in out; false = none.
bool rt_resource(const char *name, const char *dev_rel, char *out, size_t n);

// ---- the game files' folder: extracted/ in the data root, or one of Savage Wind's own in a place the player chose
// (settings.h game_files_dir): RT_PLACE_NAME in that place, with a marker file inside that says it is ours. Saves,
// settings, caches and the game code library stay in the data root.
#define RT_GAME_DIR_DEFAULT "extracted"
#define RT_PLACE_NAME "Savage Wind game files"
const char *rt_game_dir(void);             // RT_GAME_DIR_DEFAULT (in the working directory, the data root) or absolute
void rt_set_game_dir(const char *dir);     // ("" or NULL: the default)
bool rt_game_path(const char *rel, char *out, size_t n);  // the absolute path of a game file ("romfs/Pack/...")
// Whether the place the player chose can't be found now (a disk that isn't connected): not the same as no game files
bool rt_game_place_missing(const char *game_dir);
// The folder in the place `parent`, its name only (nothing is created). parent may be that folder itself.
bool rt_place_dir(const char *parent, char *out, size_t n);
// Makes it, with its marker. false: it can't be written to, or a folder of that name that isn't ours is there.
bool rt_place_create(const char *dir);
// Where the game code library for game_dir is: in game_dir, or, for a place the player chose, in the data root's
// extracted/ (a library can't be loaded from every disk: Linux mounts many of them noexec).
const char *rt_game_code_dir(const char *game_dir);

// With the game files in a place the player chose, extracted/ has links (junctions on Windows) to its exefs, romfs, aoc1
// and aoc2: SWMM+ and the versions of Savage Wind before that choice look for them there, so going back to one of those
// works too. update: makes, corrects or removes them for the folder in use; only links of ours are ever touched. place:
// the place they lead to (its disk connected or not), for a savagewind.ini that lost the choice: an older version
// writes it without it.
void rt_game_links_update(void);
bool rt_game_links_place(char *out, size_t n);
// path as the disk has it, links followed; false: not there
bool rt_real_path(const char *path, char *out, size_t n);

// The only way the app deletes game files. Removes the named entry of game_dir only if game_dir is
// <data root>/extracted itself or a marked folder of ours (above), symlinks resolved (a symlinked extracted/ is
// refused), and the entry is one the setup creates (exefs, romfs, leftover folders, an older version's romfs.bin) and not a link. The folder the
// user picked never gets here. true = removed or not there.
bool rt_remove_game_file(const char *game_dir, const char *name);
// All the game files set up there (rt_remove_game_file on each, then the empty folder). Saves, settings stay. The game
// code library goes with the folder in use (rt_game_dir), wherever it is.
bool rt_remove_game_files(const char *game_dir);
// A symlink or junction, a broken one too (not followed)
bool rt_is_link(const char *p);
// A link of the player's own at game_dir or at one of the folders in it (not ours, above): what is behind it is theirs.
// dlc_only: of the folders in it, only the DLC's. path: the link, to: where it leads
bool rt_player_link(const char *game_dir, bool dlc_only, char *path, size_t n, char *to, size_t nto);

typedef struct SDL_Window SDL_Window;
bool rt_user_splash(char *out, size_t n);  // the player's splash.jpg / .png in the data root, if any
void rt_window_icon(SDL_Window *w);  // the shipped icon.png, if any

#ifdef __cplusplus
}
#endif
