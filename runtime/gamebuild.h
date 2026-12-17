// Builds the game code library (runtime/gamelib.h) on the player's machine, from their own game files: the generator
// (tools/gen.py; shipped frozen as swgen/) turns exefs/main and exefs/sdk into C, the bundled compiler (zig/) builds
// that into <game_dir>/swgame.*. The C and the objects are deleted afterwards.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // now and then, from the calling thread: how far the whole build is (0..1) and what it's doing
    void (*progress)(double fraction, const char *step);
    int jobs;  // compiler processes at once (>= 1)
} GameBuildOpts;

// Builds it (a few minutes). false: why says what went wrong (details in the log).
bool gamebuild_run(const char *game_dir, const GameBuildOpts *opts, char *why, size_t why_size);
// Builds the library of a code mod's module (runtime/codemods.c): nso, for the guest address base, into lib. dir: a
// folder for the work files. idle: called now and then while it works (a few seconds).
bool gamebuild_mod(const char *nso, uint64_t base, const char *dir, const char *lib, void (*idle)(void), char *why,
                   size_t why_size);
// The same for the functions of a game module (nso: its file) that mods' code patches change (tools/gen.py patch).
typedef struct {
    const char *module;   // main, subsdk0, sdk
    const char *changes;  // a file with a line for each change: its offset in the image and its bytes, in hex
    const char *entries;  // a file with the addresses of the module's functions, one a line
    const char *splits;   // a file with the addresses in their middle that are to be functions too, or NULL
} GamePatch;
bool gamebuild_patch(const char *nso, uint64_t base, const GamePatch *patch, const char *dir, const char *lib,
                     void (*idle)(void), char *why, size_t why_size);
// The generator and the compiler are there (shipped builds; a source checkout with tools/venv and clang).
bool gamebuild_available(void);

#ifdef __cplusplus
}
#endif
