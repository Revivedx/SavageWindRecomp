// Between the game files' folder and a NUP file, both ways, without setting up again: the game code, the shaders, the saves,
// the settings and the mods stay as they are. What is played from changes in one step at the end, after everything written was
// read back from the disk and is the same; until then, whatever happens (stopped, no space, a crash, a power cut), the game is
// played from what it was, and what was left half made goes away at the next start (nup_convert_clean).
//
// The folder's exefs/ stays in both: the game code is built from it, and it is small.
#pragma once
#include "nup_write.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { NUP_STEP_LIST, NUP_STEP_PACK, NUP_STEP_UNPACK, NUP_STEP_READ, NUP_STEP_COMPARE } NupStep;

// root's folders into file (a new one), which is what the game is played from afterwards. The folders stay.
// NUP_INSIDE: file would be somewhere in root, through a link too, and go with the folders when they are deleted.
NupResult nup_convert(const char *root, const char *version, const char *file, const NupRun *run, void (*step)(NupStep),
                      char *found, size_t cap, GfcEach each, void *ctx);
// The .nup played from into root/romfs, aoc1 and aoc2, which are what the game is played from afterwards. The .nup stays.
// When the folders are still there they are compared with it instead (NUP_DIFFERENT: found isn't the same in them).
NupResult nup_back_to_folder(const char *root, const NupRun *run, void (*step)(NupStep), char *found, size_t cap);
// Deletes root's folders while the game is played from a .nup that has the same files (runtime/paths.h's rules: only
// Savage Wind's own copy, never a link). false: not deleted, or not all of it. Never while that .nup is inside one of them, or
// can't be found.
bool nup_delete_folder(const char *root);
// The .nup played from is inside one of those folders: the player moved it there and chose it again
bool nup_inside_folder(const char *root);
// ...or inside anything rt_remove_game_files (runtime/paths.h) deletes. false when it isn't where nup.txt says: there is none to lose
bool nup_inside_game_files(const char *root);
// What deleting them would free: the files that no other folder has too (hard links, as the setup makes them on the same disk).
// They are looked at one by one: seconds. false: stopped, or not all could be looked at
bool nup_folder_freed(const char *root, bool (*stop)(void), uint64_t *bytes);
// What a run that didn't finish left. Nothing while another Savage Wind is at it.
void nup_convert_clean(const char *root);

#ifdef __cplusplus
}
#endif
