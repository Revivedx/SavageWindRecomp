// Playing straight from the player's .nup, without a copy of it on the disk: the game files' folder has the exefs/ the
// game code is built from and a small text file, nup.txt, that says which .nup the rest is read from (runtime/gamefs.h).
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "nup.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NUP_RECORD "nup.txt"

typedef enum {
    NUP_MOUNT_NONE = 0,  // the game files' folder has no nup.txt: extracted files, or none
    NUP_MOUNT_OK,
    NUP_MOUNT_MISSING,   // the .nup isn't where it was: moved, renamed, or on a disk that isn't connected
    NUP_MOUNT_CHANGED,   // another file is there now
    NUP_MOUNT_BAD,       // it can't be read, or nup.txt can't
} NupMountState;

// Serves <root>/romfs, aoc1 and aoc2 from the .nup that <root>/nup.txt names, if it is still the same one (its size and
// its index's SHA-256). With a romfs/ folder there as well, the .nup only counts while that is the very folder it was made from
// (runtime/nup_convert.h: nup.txt says which); a folder set up since, by an older version for example, is what is used, and so is
// the one it was made from when the .nup isn't right: NUP_MOUNT_NONE. Again for a folder already served does nothing but look
// at the .nup when that failed before.
NupMountState nup_mount(const char *root);
void nup_unmount(void);
// Serves every file picked in n (nup_plan), the ExeFS too, under root, a name that isn't a folder: for the setup to check
// what is in it before it touches the game files there are. n stays the caller's, until nup_unmount.
bool nup_mount_check(const char *root, Nup *n);
NupMountState nup_mount_state(void);
// Played from the extracted copy beside nup.txt because its .nup isn't right: what is wrong with it, and in path which one it is.
// NUP_MOUNT_NONE: not so.
NupMountState nup_mount_fallback(char *path, size_t cap);
const char *nup_mount_path(void);  // the first .nup of nup.txt, there or not; "" with none

// Writes nup.txt for the files of n. A .nup inside the data root is named from there, so that a portable folder can move.
// kept: root's romfs/ stays beside it and has the same files.
bool nup_record_write(const char *root, const Nup *n, bool kept);
// The .nup files that nup.txt names (0: no nup.txt), and whether n is those same ones, wherever it is now
enum { NUP_RECORD_MAX = 8 };
int nup_record_paths(const char *root, char path[][1100], int max);
bool nup_record_same(const char *root, const Nup *n);

#ifdef __cplusplus
}
#endif
