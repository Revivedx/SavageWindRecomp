// Packs the game files set up into one NUP file (.nup: https://github.com/a55uka/nup, SPEC.md v1), and checks it: the
// player's own files, already extracted, and nothing else. Written from the specification, like the reader (runtime/nup.h).
//
// Only a folder that is the game's own, whole, is packed: 1.9.0 alone or with both DLC, every file there with its size and
// CRC-32 (runtime/game_file_check.h; a video or a song may have other contents, gfc_media) and nothing beside them. The
// same files always give the same .nup, byte for byte.
#pragma once
#include "game_file_check.h"
#include "nup.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NupFolder NupFolder;

// Lists root's exefs/, romfs/ and aoc1/ + aoc2/ against the version's table, by names and sizes (seconds). NULL: *result and
// found say why (NUP_EXTRA: also a folder with nothing in it, its path ends in /); each as in gfc_check.
NupFolder *nup_folder_open(const char *root, const char *version, NupResult *result, char *found, size_t cap, GfcEach each, void *ctx);
void nup_folder_close(NupFolder *f);
uint64_t nup_folder_bytes(const NupFolder *f);
bool nup_folder_dlc(const NupFolder *f);

// Writes it to file, which must not exist. It isn't a .nup yet: it starts with NUP_UNFINISHED and id until nup_folder_seal,
// so nothing takes an unfinished one for a whole one. NUP_DAMAGED: found isn't the game's (its CRC-32).
#define NUP_UNFINISHED "SWNUPTMP"
NupResult nup_folder_write(NupFolder *f, const char *file, const uint8_t id[16], const NupRun *run, char *found, size_t cap);
const uint8_t *nup_folder_index_sha(const NupFolder *f);  // after nup_folder_write: how nup_part will know it
NupResult nup_folder_seal(NupFolder *f, const char *file);
// Reads the finished file from the disk, as the game will, and compares every file in it with what was read from the folder
NupResult nup_folder_compare(NupFolder *f, const char *file, const NupRun *run, char *found, size_t cap);

// The other way: the files nup_extract wrote under root, read back from the disk, are what it read (sha, in n's order)
NupResult nup_extracted_compare(const Nup *n, const char *root, const char *only, uint8_t (*sha)[32], const NupRun *run,
                                char *found, size_t cap);

#ifdef __cplusplus
}
#endif
