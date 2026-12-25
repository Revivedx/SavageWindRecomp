// Code mods: a mod's own module for the console (an exefs/subsdk<N>, as exlaunch and Skyline plugins ship), recompiled
// on the player's machine like the game's and loaded beside it (runtime/codemods.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gamelib.h"

#ifdef __cplusplus
extern "C" {
#endif

// In an overlay layer: <mod>/subsdk<N>, or <mod>/1.6.0/subsdk<N> for a module made for that version of the game
#define CODE_MODS_DIR "savagewind-code"

#define CODE_PATCHES "patches.txt"  // beside them, what the mod changes in the game's own code (runtime/codemods.c)

// Before loader_load: finds the active overlay layers' code mods and gets each one's library, building those that
// aren't in the cache. One that can't be had is left out, with a line in the log: the game runs without it.
// idle: called now and then during a build.
void codemods_load(const char *exefs, void (*idle)(void));
// The i-th one loaded (false: no more). Any of the pointers may be NULL.
bool codemods_get(int i, const char **name, const char **nso, const GameLibModule **module);
// Puts the mods' patches in the image of a game module that was just loaded, before its relocations
void codemods_patch_image(const char *module, uint64_t base);
// Once the mods' modules have started, before the game's own code does: gets the functions they hook in the middle or
// change instructions of, and takes those hooks
void codemods_started(void);
// Places in the game's code that only patches or hooks jump to, for the dispatcher (false: no more)
bool codemods_extra(int i, const uint64_t **addrs, const GuestFn **fns, uint64_t *count);
// Three pages that stand in for rtld below the game's modules (0: no code mod is loaded). After loader_load
uint64_t codemods_rtld(void);
// What the code at pc is to see in the place of the game's main module: true in a module made for an earlier version of
// the game (runtime/codemods_old.h). Right behind codemods_rtld's pages
bool codemods_old_main(uint64_t pc, uint64_t *base, uint64_t *size);
// The names of the mods whose code was left out because it is for another version of the game, once (false: none).
// names NULL: whether there are any
bool codemods_left_out(char *names, size_t size);

// Svc MapProcessMemory / UnmapProcessMemory (runtime/kernel.c): dst holds a copy of src
void codemods_map(uint64_t dst, uint64_t src, uint64_t size);
void codemods_unmap(uint64_t dst);
// Carries what mods wrote to such copies over to the code, and takes the hooks in it
void codemods_sync(void);

// From a hooked function's entry (runtime/fnprof.c): runs its hook. 0: no hook there, the function itself runs
int codemods_enter(Cpu *c, uint64_t addr);
// What an address in a mod's module runs when it is a hook's trampoline, code the mod wrote itself (NULL: it isn't)
GuestFn codemods_resolve(uint64_t pc);

#ifdef __cplusplus
}
#endif
