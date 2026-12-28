// Runtime actor parameter patches (runtime/services/actor_patch.c): changes to the player's own files in memory.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The crc32 of the paths fs.c hands over: an actor pack (Actor/Pack) and a map unit (Map/MainField), the kind whose
// objects can depend on others: in Pack/TitleBG.pack, or in the add-on content's Pack/AocMainField.pack or beside it
#define ACTOR_PATCH_PACK 0xbd603524u
#define ACTOR_PATCH_MAP 0xc943d385u
// What the map unit's entry in the ResourceSizeTable grows by (more than map_unit_patch adds to the file)
#define ACTOR_PATCH_MAP_GROW 0x10000u

// An actor pack (a SARC, unpacked), changed in place: its size stays. false: not laid out as expected, nothing changed.
bool actor_params_patch(uint8_t *pack, size_t n);

// The table of all actors (a BYML, unpacked), whose copy of a parameter the menus read: changed in place, its size stays,
// for the actor of actor_patch_name. false: not laid out as expected, or no actor; nothing changed.
bool actor_info_patch(uint8_t *d, size_t n);

// A map unit (a BYML, unpacked) with the actor's entries added; malloc'd (free it), its size in *out_n. What is in it
// stays as it is, a mod's too. NULL if it isn't laid out as expected, or has them already.
uint8_t *map_unit_patch(const uint8_t *d, size_t n, const char *actor, size_t *out_n);

// A pack (a SARC) of map units with ACTOR_PATCH_MAP in it changed the same way: the unit goes to the pack's end, the
// rest stays where it is. malloc'd (free it), its size in *out_n; NULL if the pack hasn't got it or as above.
uint8_t *map_pack_patch(const uint8_t *pack, size_t n, const char *actor, size_t *out_n);

// The game's thread, once a frame: whether the added entries are in use, from what the game has in its memory
void actor_patch_tick(void);
// The game reads a save to load it (any thread)
void actor_patch_save_read(void);
// The actor the two patches above are for, from its pack's path (kept until the next one)
void actor_patch_name(const char *pack_path);
