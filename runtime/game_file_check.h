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
    GFC_EXTRA,      // a file in romfs/ the game doesn't have (a mod copied into the game files)
    GFC_UNREADABLE, // a file that can't be read
} GfcResult;

// root holds exefs/, romfs/ and, with the DLC, aoc1/. progress(done, total) in bytes, from the checking threads.
// On a problem, path gets the file ("romfs/Pack/Bootup_Graphics.pack"); the first one found (sorted by path).
GfcResult gfc_check(const char *root, const char *version, bool with_dlc, void (*progress)(uint64_t, uint64_t),
                    char *path, size_t cap);

// The table's own consistency (tools/test_game_file_check.c): its sections sorted, its counts.
bool gfc_table_info(const char *version, unsigned counts[3]);

uint64_t gfc_path_hash(const char *path);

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
