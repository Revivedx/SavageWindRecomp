// NUP containers (.nup: https://github.com/a55uka/nup, SPEC.md v1) as the setup's source of game files. A .nup holds
// files that are already decrypted, exefs/ and romfs/ as folders do: nothing here decrypts anything or takes keys.
//
// Written from the specification, for files made by anybody: what a file says is checked before it is used, a name is
// never a path, and only files the game has (runtime/game_file_check.h's table of a clean dump) are ever written.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NUP_OK = 0,
    NUP_UNREADABLE,     // can't be opened or read, or cut short
    NUP_NOT_NUP,        // another kind of file
    NUP_VERSION,        // a later version of the format (v2), or compression v1 readers don't have
    NUP_MALFORMED,      // breaks the format's rules, or a name that isn't one
    NUP_NO_GAME,        // no package has an exefs/main and a romfs/, nor the DLC
    NUP_OTHER_VERSION,  // a game, but not the supported version (found: its main module's build id)
    NUP_DLC_MERGED,     // the DLC is merged into the game's romfs (runtime/dlc_check.h)
    NUP_DAMAGED,        // a file of another size than the game's (found: which)
    NUP_MISSING,        // files of the game's not there (found: the folder and how many)
    NUP_EXTRA,          // a file in romfs/ the game doesn't have (found: which)
    NUP_ONE_DLC,        // only one of the two DLC
    NUP_DLC_VERSION,    // the DLC isn't version 3.0 (found: its version)
    NUP_WRITE,          // extracting: a file couldn't be written
} NupResult;

typedef struct Nup Nup;

// Opens the files as one set (a container, or one split into game, update and DLC). NULL: *result and found say why.
Nup *nup_open(const char *const *paths, int npaths, NupResult *result, char *found, size_t found_size);
void nup_close(Nup *n);

typedef struct {
    bool game, dlc;       // what the set has: the game (exefs/ and romfs/), both DLC (aoc1/ and aoc2/)
    const char *version;  // the game's ("1.9.0")
    unsigned files;
    uint64_t bytes;       // extracted
} NupContents;

// Picks the files to extract: the supported version's ExeFS by its build id; its RomFS, from that package and then from
// the base game under it (an update with the whole RomFS or only its own files); the DLC. Reads the index alone and
// the few bytes that tell a version: nothing is extracted yet.
NupResult nup_plan(Nup *n, NupContents *out, char *found, size_t found_size);

// Writes the files picked to root/exefs, root/romfs, root/aoc1 and root/aoc2 (root exists; they don't). progress(done,
// total) in bytes, from the extracting threads. Their contents are checked by the setup afterwards (gfc_check).
NupResult nup_extract(Nup *n, const char *root, void (*progress)(uint64_t, uint64_t), char *found, size_t found_size);

#ifdef __cplusplus
}
#endif
