// save_armor_count (runtime/more_armor.c) on saves made up here
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "more_armor.h"
#include "services/save_convert.h"
#include "services/save_profiles.h"

// (the save folders' side is not under test)
void sp_active_save_dir(const char *r, char *o, size_t c) { (void)r, (void)o, (void)c; }
bool sp_override_active(void) { return true; }
int sp_list(const char *r, SpProfile **o) { (void)r, (void)o; return 0; }
bool sp_save_dir(const char *r, const char *n, char *o, size_t c) { (void)r, (void)n, (void)o, (void)c; return false; }
void sc_backup_path(const char *s, char *o, size_t c) { (void)s, (void)o, (void)c; }
ScCode sc_backup(const char *s, const char *b, ScReport *r) { (void)s, (void)b, (void)r; return SC_OK; }

static uint8_t *b;
static size_t n;
static void w32(uint32_t v) { memcpy(b + n, &v, 4), n += 4; }
static void save(int items, int armors) {
    uint32_t key = (uint32_t)crc32(0, (const Bytef *)"PorchItem", 9);
    n = 0;
    w32(0x471b), w32(0xffffffff), w32(1);
    w32(5), w32(7);  // another flag before
    for (int i = 0; i < items; i++) {
        char name[64] = "";
        if (i >= 10 && i < 10 + armors) snprintf(name, sizeof name, "Armor_%03d_Head", i);
        else if (i < 10) snprintf(name, sizeof name, i & 1 ? "Weapon_Sword_%03d" : "ArmoX_%d", i);
        for (int k = 0; k < 16; k++) { uint32_t v; memcpy(&v, name + 4 * k, 4); w32(key), w32(v); }
    }
    w32(0xfffffff0), w32(7);
    w32(0xffffffff);
}

int main(void) {
    b = calloc(1, 1 << 20);
    static const int counts[] = {0, 1, 100, 101, 200, 410};
    for (size_t i = 0; i < sizeof counts / sizeof *counts; i++) {
        save(420, counts[i]);
        assert(save_armor_count(b, n) == counts[i]);
    }
    assert(save_armor_count(b, n - 4) == -1);           // cut short
    assert(save_armor_count(b, 8) == -1 && save_armor_count(b, 0) == -1);
    save(419, 5), assert(save_armor_count(b, n) == -1);  // a list of another length
    save(421, 5), assert(save_armor_count(b, n) == -1);
    save(420, 5), b[0] = 0, b[3] = 0x47, assert(save_armor_count(b, n) == -1);  // the other byte order
    free(b);
    puts("more armor: ok");
    return 0;
}
