// The game's RomFS image, laid out from a folder of game files (runtime/romfs_build.c). The game reads its data through
// one raw RomFS image; runtime/romfs_image.c serves that image from this layout - the header and tables in memory,
// each file's data straight from its file in the player's romfs/ folder - so no second copy of the game data is kept.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ROMFS_DATA_START 0x200u
// start: offset in the image; date: when the file was last written, in the system's own units (0: not known)
typedef struct { uint64_t start, size; char *path; uint64_t date; } RomfsLayoutFile;
typedef struct {
    uint8_t header[ROMFS_DATA_START];  // the image's first bytes (the 0x50-byte header, then zeros)
    uint64_t tables_off, tables_size;  // dir hash, dir entries, file hash and file entries, one blob
    uint8_t *tables;
    RomfsLayoutFile *files;  // sorted by start; the bytes between files read as zeros
    int nfiles;
    uint64_t size;  // the whole image
} RomfsLayout;

// Lays out the RomFS image of the folder `dir`. false = failed (why: a short message).
bool romfs_layout(const char *dir, RomfsLayout *out, char *why, size_t why_size);
void romfs_layout_free(RomfsLayout *l);

// Bytes of file data under dir (the image is about this plus its tables).
uint64_t romfs_dir_bytes(const char *dir);

// Copies the folder tree src to dst (hard links where the file system allows: no second copy of 6 GB). progress as
// above. false = failed.
bool romfs_copy_tree(const char *src, const char *dst, void (*progress)(uint64_t done, uint64_t total));

// The same without the files that skip says (rel: the path under src), nor the folders that held nothing else.
typedef bool (*RomfsSkip)(void *ctx, const char *rel);
bool romfs_copy_tree_but(const char *src, const char *dst, RomfsSkip skip, void *ctx, void (*progress)(uint64_t done, uint64_t total));

// Every file under dir but those that skip says, in no order; links (or NULL): set when dir, or anything in it, is a link.
// false: a folder can't be read
bool romfs_list(const char *dir, RomfsSkip skip, void *skip_ctx, void (*each)(void *ctx, const char *rel, uint64_t size), void *ctx, bool *links);
// The three that copy: a file there is is replaced by a new one, whole or not at all, and never written into (gamefs.h, gf_put).
// After one that failed, the file it stopped at because a program has it open; "" when it was something else.
const char *romfs_copy_held(void);
// One file, as romfs_copy_tree copies them
bool romfs_copy_file(const char *src, const char *dst, uint64_t size, uint64_t *done, uint64_t total,
                     void (*progress)(uint64_t done, uint64_t total));

#ifdef __cplusplus
}
#endif
