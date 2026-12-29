// The game files set up before, brought up to date from the folder they were copied from (runtime/copy_update.c). An
// update through a launcher that prepares the game again (`--prepare`) used to delete the 15 GB and copy them once more,
// with nothing changed in them (discussion #1971). The copy that is there is checked in full, and only the files that are
// wrong, missing or different are copied. What it leaves is what a fresh copy would have been.
#pragma once
#include "romfs_build.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;  // the folder in the copy: "romfs"
    const char *from;  // the player's folder it comes from; NULL: none now (the DLC taken away), so the copy's goes
    RomfsSkip skip;    // (files of from that are left out, and skip's ctx)
    void *skip_ctx;
    bool keep;         // (behind a link: the names in it are the player's only ones, and nothing there may be replaced or deleted)
} CopyPart;

typedef struct CopyUpdate CopyUpdate;
typedef struct {
    const char *root;       // the copy's folder
    const CopyPart *parts;
    int nparts;
    const char *last;       // the file without which the copy isn't one ("exefs/main"): gone before the first change, back after the last
    // Before the first change, or when a check fails: what is built from the copy must not be used as it is. false: it can't
    // be taken away, and nothing is changed
    bool (*changing)(void *ctx);
    // A file whose contents check() tells (rel: with its part's name); the others are compared with the player's
    bool (*known)(void *ctx, const char *rel);
    // Reads the whole copy; copy_update_wrong for each file that isn't right. true: all right
    bool (*check)(void *ctx, CopyUpdate *u);
    void (*progress)(uint64_t done, uint64_t total);
    void *ctx;
} CopyUpdateJob;

typedef struct {
    unsigned files, copied, deleted;  // (copied: a file twice counts twice)
    uint64_t bytes;                   // (of the files copied)
    bool checked;                     // every file of the copy was found right after the last change
    char held[1200];                  // (failed) a file it has to replace is open in a program: this one; "": something else
    bool kept;                        // (failed) something is to be changed in a part with keep: nothing was changed
} CopyUpdateResult;

// false: it can't be done, or failed half-way: a fresh copy is needed, and the folder doesn't pass for one (last is missing
// if anything was changed). A copy with a link in it is refused, but for a part
// with keep: nothing is ever written or deleted through one.
bool copy_update(const CopyUpdateJob *job, CopyUpdateResult *out);

// For check(): this file is copied again. or_same: not if it is the same as the player's (a video that differs in both)
void copy_update_wrong(CopyUpdate *u, const char *rel, bool or_same);

#ifdef __cplusplus
}
#endif
