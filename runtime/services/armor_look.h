// Gameplay > Armor look: a piece of armor that looks like another one (runtime/services/armor_look.c).
#pragma once
#include <stddef.h>
#include <stdint.h>

// The actor pack (a SARC) of the armor `real` with the look of `look`, from the two armors' own packs, unpacked;
// malloc'd (free it), its size in *out_n, and how much bigger the two files in it that change are than real's.
// NULL if a pack isn't as expected.
uint8_t *armor_look_pack(const char *real, const uint8_t *rp, size_t rn, const char *look, const uint8_t *lp, size_t ln,
                         size_t *out_n, uint32_t *link_grow, uint32_t *param_grow);

// The same in ActorInfo.product.byml (unpacked, changed in place, its size stays): every armor with `part` in its name
// ("_Head") names the model file and model of `look`, which is what the game loads before the pack's own links count.
// How many armors changed, 0 if the file isn't as expected.
int armor_look_info(uint8_t *d, size_t n, const char *part, const char *look);
