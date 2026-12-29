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
    NUP_EXTRA,          // a file in romfs/ the game doesn't have and could read (found: which)
    NUP_ONE_DLC,        // only one of the two DLC
    NUP_DLC_VERSION,    // the DLC isn't version 3.0 (found: its version)
    NUP_WRITE,          // extracting: a file couldn't be written
    NUP_CANCELLED,      // the player stopped it
    // writing one (runtime/nup_write.h, nup_convert.h)
    NUP_FULL,           // no space left on the disk
    NUP_FILE_LIMIT,     // the disk can't hold a file this large (FAT32)
    NUP_EXISTS,         // there is a file with that name
    NUP_DIFFERENT,      // read back from the disk, a file isn't what was written (found: which)
    NUP_NO_MEMORY,
    NUP_BUSY,           // another Savage Wind is converting
    NUP_HELD,           // extracting: the file there can't be replaced, a program has it open (found: which)
    NUP_INSIDE,         // the .nup is, or would be, inside the game files' own folder, whose files are deleted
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

// How long work goes, for whoever waits for it. Everything may be NULL or 0; called from the working threads.
typedef struct {
    void (*progress)(uint64_t done, uint64_t total);  // bytes
    bool (*cancelled)(void);
    void (*thread_start)(void);  // each thread's first call (its priority)
    int threads;                 // 0: as many as suits the work
} NupRun;

// Writes the files picked to root/exefs, root/romfs, root/aoc1 and root/aoc2 (root exists; they don't); only: one of those
// folders ("exefs"), "!exefs" for all the others, NULL for all. root NULL: reads them through and writes nothing. sha: room for
// nup_files() of them, each file's SHA-256 as it was read (NULL: not wanted). The files' order changes: not while they are served.
NupResult nup_extract(Nup *n, const char *root, const char *only, const NupRun *run, uint8_t (*sha)[32], char *found, size_t found_size);

// ---- reading the files picked where they are, without extracting them (after nup_plan)
int nup_files(const Nup *n);
const char *nup_file_path(const Nup *n, int i);  // "romfs/Pack/Bootup.pack"
uint64_t nup_file_size(const Nup *n, int i);
bool nup_in_folder(const char *path, const char *only);  // (nup_extract's `only`)
// len bytes at off of file i, inside it; any thread. false: the .nup can't be read there, or is damaged.
bool nup_read(Nup *n, int i, void *dst, uint64_t len, uint64_t off);

// Which files these are: how many .nup, and each one's path, size and the SHA-256 of its index (every file's place and
// size: another .nup, or the same one packed again, has another)
int nup_parts(const Nup *n);
void nup_part(const Nup *n, int k, const char **path, uint64_t *size, uint8_t sha[32]);

// What the reading has cost since the start: decoded bytes, the time in it (all threads'), memory held now and at most
typedef struct { uint64_t reads, decoded, ns, held, held_max; } NupStats;
void nup_stats(NupStats *out);

#ifdef __cplusplus
}
#endif
