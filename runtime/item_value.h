// What the game's item get is told for one of an item (runtime/items.c), from its entry in the game's list of actors.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "items.h"
#include "services/formats.h"

static inline uint32_t item_tag(const char *s) {  // (the tags are CRC-32s of their names)
    uint32_t c = 0xffffffff;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320 & -(c & 1));
    }
    return ~c;
}
static inline bool item_has_tag(const Byml *b, uint32_t actor, uint32_t t) {
    uint8_t ty; uint32_t tags, v;
    if (!byml_get(b, actor, "tags", &ty, &tags) || ty != BYML_DICT) return false;
    uint32_t n = byml_count(b, tags);
    for (uint32_t i = 0; i < n; i++)
        if (byml_at(b, tags, i, &ty, &v, NULL) && v == t) return true;
    return false;
}
// A weapon, bow or shield: its durability x 100. Armour that can be dyed: the number of its dye, 0 being its own colours
// (1 is blue: what was handed out came dyed). Anything else: 1. The game tells its item get the same.
static inline int item_give_value(const Byml *b, uint32_t actor, int cat) {
    if (cat <= ITEMCAT_SHIELD) return byml_get_int(b, actor, "generalLife", 1) * 100;
    return cat == ITEMCAT_ARMOR && item_has_tag(b, actor, item_tag("ArmorDye")) ? 0 : 1;
}
