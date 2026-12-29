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
    GFC_EXTRA,      // a file in romfs/ the game doesn't have and could read (a mod copied into the game files)
    GFC_UNREADABLE, // a file that can't be read
    GFC_DIFFERENT,  // a video or a streamed song of the right size with other contents (gfc_media): only for each, never a
                    // result, and no reason to stop
} GfcResult;

// root holds exefs/, romfs/ and, with the DLC, aoc1/. progress(done, total) in bytes, from the checking threads.
// On a problem, path gets the file ("romfs/Pack/Bootup_Graphics.pack"); the first one found (sorted by path).
// each (or NULL) gets every file with a problem, sorted by path, once the check is over: the player fixes them all in one
// go instead of one per setup (#1699). Not the missing ones, whose names the table doesn't have.
typedef void (*GfcEach)(void *ctx, GfcResult result, const char *path);
GfcResult gfc_check(const char *root, const char *version, bool with_dlc, void (*progress)(uint64_t, uint64_t),
                    char *path, size_t cap, GfcEach each, void *ctx);

// The same for a folder about to be copied, from names and sizes alone (seconds, nothing read): romfs is the game's RomFS,
// whatever its folder is called; the paths still start with romfs/. A file of the right size can still be damaged.
GfcResult gfc_check_sizes(const char *romfs, const char *version, char *path, size_t cap, GfcEach each, void *ctx);

// A file in romfs/ (path relative to it) that isn't the game's and has none of its names: not one of its files, nor of the
// DLC's, nor of those inside their packs (runtime/data/game_names_<version>.bin). Without it the game is as it should be. Such are
// what the base game had and the update dropped, left there when the update's files are put over the base game's (#1699,
// #1847). No reason to stop: the setup says so in the log and leaves them out of its copy. A mod's own new files are only
// read through a file of the game's that it changed, and that one stops it. false for a version without a table.
bool gfc_unused(const char *version, const char *path);

// A video or a streamed song of the base game's (path with its romfs/): romfs/Movie/*.webm, romfs/Sound/Resource/Stream/*.bfstm.
// One of the right size with other contents only looks or sounds wrong, and the game goes on after it, so it is told and
// doesn't stop the setup nor the packing (#1937: the same two files in several players' copies). head: its first n bytes,
// GFC_HEAD of them. A song's header has to make sense, because the game crashed on one that didn't: false for such a one.
// A video's can be anything (runtime/hle/movie.c plays it, or a black picture).
enum { GFC_HEAD = 0x10000 };  // (the longest header of the game's songs: 0xBE00)
bool gfc_media(const char *path, const void *head, size_t n, uint64_t size);

// The table's own consistency (tools/test_game_file_check.c): its sections sorted, its counts.
bool gfc_table_info(const char *version, unsigned counts[3]);

uint64_t gfc_path_hash(const char *path);

// One file of the table: section 0 exefs, 1 romfs, 2 aoc1; path relative to it. false: the game has no such file.
// index: its place in the section, 0 to its count - 1 (gfc_table_info), for marking the files seen (runtime/nup.c).
bool gfc_entry(const char *version, int section, const char *path, unsigned *index, uint32_t *size);
uint32_t gfc_crc(const char *version, int section, unsigned index);  // (of a file gfc_entry found)

// What Savage Wind takes from exefs/main.npdm: nothing else in it is used, and these are the same in every copy of a
// version. So a main.npdm that isn't a clean dump's is no reason to stop (#1847): gfc_check says so in the log and goes
// on, and the game starts with the version's own values whatever the file says (runtime/main.c).
typedef struct { int priority; uint32_t stack; uint64_t program; } GfcNpdm;  // (the main thread's; the program id)
#define GFC_NPDM "main.npdm"
#define GFC_NPDM_MAX 0x10000  // larger than any (the game's is under 2 KB)
bool gfc_npdm_read(const void *data, size_t n, GfcNpdm *out);  // false: not an NPDM, or cut short
const GfcNpdm *gfc_npdm_known(const char *version);            // NULL: a version without a table
bool gfc_npdm_same(const GfcNpdm *a, const GfcNpdm *b);

// exefs/rtld, the Switch's own loader of the game's modules: nothing uses it. The game code is built and loaded without
// it (tools/layout.py LOAD_ORDER, runtime/loader.c) and code mods get blank pages in its place (codemods_rtld). Another
// one, or none, is no reason to stop.
#define GFC_RTLD "rtld"
#define GFC_RTLD_MAX 0x100000  // (what a .nup's is copied up to; the game's is 10 KB)

// A file that systems and dump tools leave in folders, by its name alone: never the player's, nor the game's
bool gfc_left_over(const char *name);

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
