// What the item get is told for one of an item (runtime/item_value.h), on a list of actors made up here.
#include <stdio.h>
#include <string.h>

#include "item_value.h"

static int failed;
#define CHECK(c) ((c) ? (void)0 : (failed++, (void)printf("%s:%d: %s\n", __FILE__, __LINE__, #c)))

static uint8_t f[1024];
static size_t fn = 16;
static uint32_t w32(uint32_t v) { memcpy(f + fn, &v, 4), fn += 4; return (uint32_t)fn - 4; }

int main(void) {
    static const char *const keys[] = {"generalLife", "tagA", "tagB", "tags"};
    const uint32_t k = w32(0xc2u | 4 << 8);
    uint32_t o = 8 + 4 * 4;
    for (int i = 0; i < 4; i++) w32(o), o += (uint32_t)strlen(keys[i]) + 1;
    w32(o);
    for (int i = 0; i < 4; i++) strcpy((char *)f + fn, keys[i]), fn += strlen(keys[i]) + 1;
    fn = (fn + 3) & ~(size_t)3;
    // tags: one with ArmorDye as its second, one without it
    const uint32_t dye = w32(0xc1 | 2 << 8);
    w32(0xd3000000u | 1), w32(item_tag("CanGetPouch")), w32(0xd3000000u | 2), w32(item_tag("ArmorDye"));
    const uint32_t plain = w32(0xc1 | 1 << 8);
    w32(0xd3000000u | 1), w32(item_tag("CanGetPouch"));
    const uint32_t can = w32(0xc1 | 1 << 8);
    w32(0xc1000000u | 3), w32(dye);
    const uint32_t cannot = w32(0xc1 | 2 << 8);
    w32(0xd1000000u), w32(27), w32(0xc1000000u | 3), w32(plain);
    const uint32_t none = w32(0xc1);
    const uint32_t head[4] = {0x00024259, k, 0, can};
    memcpy(f, head, sizeof head);
    Byml b;
    CHECK(byml_open(&b, f, fn));
    CHECK(item_tag("ArmorDye") == 0x216a3a63);  // (the tag the game's own item get asks for)
    CHECK(item_give_value(&b, can, ITEMCAT_ARMOR) == 0);
    CHECK(item_give_value(&b, cannot, ITEMCAT_ARMOR) == 1);
    CHECK(item_give_value(&b, none, ITEMCAT_ARMOR) == 1);
    CHECK(item_give_value(&b, can, ITEMCAT_MATERIAL) == 1);
    CHECK(item_give_value(&b, cannot, ITEMCAT_WEAPON) == 2700);
    CHECK(item_give_value(&b, none, ITEMCAT_SHIELD) == 100);
    printf(failed ? "%d failed\n" : "item values: ok\n", failed);
    return failed != 0;
}
