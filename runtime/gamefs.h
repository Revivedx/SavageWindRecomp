// The game's files by their usual paths, wherever they are: loose under the game files' folder (<root>/romfs, <root>/aoc1,
// <root>/aoc2), as the setup copies them, or inside a file the player keeps them in (a NUP: runtime/nup_mount.h). Host
// code that reads the player's game files goes through here, and what it asks for is the same path either way.
//
// A path that isn't in what is mounted is the disk's: a mod's file, a DLC set up from a folder beside a NUP.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GfFile GfFile;
GfFile *gf_open(const char *path);  // NULL: not there, or not a file
uint64_t gf_size(const GfFile *f);
// n bytes at off, any thread; fewer at the end of the file, -1 when they can't be read
int64_t gf_pread(GfFile *f, void *dst, uint64_t n, uint64_t off);
void gf_close(GfFile *f);

// The whole file, malloc'd, with a NUL after it; NULL: not there, larger than max, or unreadable
uint8_t *gf_load(const char *path, size_t max, size_t *n);

bool gf_is_file(const char *path, uint64_t *size);  // (size: NULL when it isn't wanted)
bool gf_is_dir(const char *path);
bool gf_mounted(const char *path);  // inside what is mounted rather than on the disk
uint64_t gf_stamp(const char *path);  // the stamp of what is mounted there (GfPack); 0: the disk's
// Every entry of a folder, but . and .. : no order. each returns false to stop. false: not a folder
typedef bool (*GfEach)(void *ctx, const char *name, bool is_dir, uint64_t size);
bool gf_list(const char *dir, GfEach each, void *ctx);

// ---- writing one (the setup's copy, what is taken out of a NUP)
// The copy's file can be a hard link to the player's own, the same file under two names, so one that is there is never opened
// to be written. A new one is made whole under gf_part's name, in the same folder (n: one for each thread that writes), and
// gf_put gives it the file's name in one step. false: the file there stays as it was, and the new one is deleted;
// *held (or NULL): a program has the one there open (Windows)
void gf_part(char *out, size_t size, const char *to, int n);
bool gf_put(const char *part, const char *to, bool *held);
// Windows: the first file under dir (or dir itself, a file) that can't be deleted or replaced now because a program has it open. false: none
bool gf_held(const char *dir, char *path, size_t size);

// ---- what is mounted (runtime/nup_mount.c)
typedef struct {
    void *self;
    int files;
    const char *(*path)(void *self, int i);  // relative to the root: "romfs/Pack/Bootup.pack"
    uint64_t (*size)(void *self, int i);
    bool (*read)(void *self, int i, void *dst, uint64_t n, uint64_t off);  // any thread; n and off inside the file
    void (*free)(void *self);
    uint64_t stamp;  // another number for another pack: a hash of what is in it (0: not known)
} GfPack;
// Serves the pack's top folders ("romfs", "aoc1") under root (and abs_root, the same folder's absolute path) in place of
// the disk's. One at a time: another mount, or pack NULL, takes the last one away, which is freed once its files are
// closed. pack is taken, on failure too.
bool gf_mount(const char *root, const char *abs_root, const GfPack *pack);

#ifdef __cplusplus
}
#endif
