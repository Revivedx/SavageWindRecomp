// The game files checked against a clean dump's (runtime/game_file_check.c), once, at the end of the setup: every file of
// exefs/, romfs/ and the DLC's aoc1/ has the size and CRC-32 the game's own has. A copy of the right size but damaged
// (#1536: Bootup_Graphics.pack) passed the setup's count of files and bytes, and the game crashed with nothing that
// said why. Hashes only (runtime/data/game_files_<version>.bin, made by tools/game_file_hashes.py).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GFC_OK = 0,
    GFC_NO_TABLE,   // no hashes for this version: not checked
    GFC_DAMAGED,    // a file of the game's with other contents (or size)
    GFC_MISSING,    // a file of the game's not there
    GFC_UNREADABLE, // a file that can't be read
} GfcResult;

// root holds exefs/, romfs/ and, with the DLC, aoc1/. progress(done, total) in bytes, from the checking threads.
// On a problem, path gets the file ("romfs/Pack/Bootup_Graphics.pack"); the first one found (sorted by path).
// Extra files not in the table (e.g. obsolete base-game files left over when base and update folders are merged on
// disk, #1699) are logged and ignored rather than stopping setup; setup's copy skips them too.
GfcResult gfc_check(const char *root, const char *version, bool with_dlc, void (*progress)(uint64_t, uint64_t),
                    char *path, size_t cap);

// Whether a hash table is built in for version (e.g. "1.9.0").
bool gfc_has_table(const char *version);

// Whether rel (relative to romfs/, '/' separators) is one of version's game files.
// Returns true when no table exists for version so unknown versions are never filtered.
bool gfc_romfs_known(const char *version, const char *rel);

// The table's own consistency (tools/test_game_file_check.c): its sections sorted, its counts.
bool gfc_table_info(const char *version, unsigned counts[3]);

uint64_t gfc_path_hash(const char *path);

// One file of the table: section 0 exefs, 1 romfs, 2 aoc1; path relative to it. false: the game has no such file.
// index: its place in the section, 0 to its count - 1 (gfc_table_info), for marking the files seen (runtime/nup.c).
bool gfc_entry(const char *version, int section, const char *path, unsigned *index, uint32_t *size);

// Optional crash check. Initialise before game threads start; NULL disables it and clears the last eight opens.
void gfc_recent_init(const char *version);
// A successful open of an original loose game file; rel starts with romfs/ or aoc1/. Copies both paths.
void gfc_recent_open(const char *host, const char *rel);
// Best effort: no allocation or waiting for locks, at most 64 MiB read, newest first. Uncheckable files are skipped.
GfcResult gfc_recent_check(char *path, size_t cap);
void gfc_recent_report(void);

#ifdef __cplusplus
}
#endif
