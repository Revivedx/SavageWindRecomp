// See more_armor.h.
#include "more_armor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "services/save_convert.h"
#include "services/save_profiles.h"

static uint32_t u32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

// A save is a list of pairs after 12 bytes: the CRC-32 of a flag's name and four bytes of its value. The pouch's names
// are one flag, 420 texts of 64 bytes, so 16 pairs each, all in a row.
int save_armor_count(const uint8_t *d, size_t n) {
    enum { HEADER = 12, ITEMS = 420, WORDS = 16 };
    if (n < HEADER + 4 || (n - HEADER) % 8 != 4 || u32(d) >= 0x10000 || u32(d + n - 4) != 0xffffffffu) return -1;
    const uint32_t key = (uint32_t)crc32(0, (const Bytef *)"PorchItem", 9);
    size_t at = HEADER, end = n - 4;
    while (at < end && u32(d + at) != key) at += 8;
    if ((end - at) / 8 < ITEMS * WORDS) return -1;
    for (int i = 0; i < ITEMS * WORDS; i++)
        if (u32(d + at + 8 * (size_t)i) != key) return -1;
    if (at + 8 * ITEMS * WORDS < end && u32(d + at + 8 * ITEMS * WORDS) == key) return -1;  // (a longer list: not ours)
    int count = 0;
    for (int i = 0; i < ITEMS; i++) {
        const uint8_t *w = d + at + 8 * (size_t)i * WORDS + 4;
        count += !memcmp(w, "Armo", 4) && !memcmp(w + 8, "r_", 2);
    }
    return count;
}

static void look_in(const char *save, MoreArmorSaves *s) {
    bool any = false;
    for (int slot = 0; slot < 16; slot++) {  // (the game's are 0 to 5, two of them Master Mode's: some room over)
        char path[1200];
        snprintf(path, sizeof path, "%s/save_0/%d/game_data.sav", save, slot);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        any = true;
        enum { CAP = 8 << 20 };
        uint8_t *d = malloc(CAP);
        size_t n = d ? fread(d, 1, CAP, f) : 0;
        fclose(f);
        int c = n && n < CAP ? save_armor_count(d, n) : -1;
        free(d);
        if (c < 0) s->unread++;
        else if (c > s->most) s->most = c;
    }
    if (!any) return;
    if (!s->profiles++) sc_backup_path(save, s->backup, sizeof s->backup);
}

// Every save folder once, the active one first
static bool each(void (*look)(const char *, MoreArmorSaves *), bool (*copy)(const char *, MoreArmorSaves *, char *, size_t),
                 MoreArmorSaves *s, char *why, size_t cap) {
    char active[1100], dir[1100];
    sp_active_save_dir(NULL, active, sizeof active);
    if (look) look(active, s);
    else if (!copy(active, s, why, cap)) return false;
    if (sp_override_active()) return true;
    SpProfile *list = NULL;
    int n = sp_list(NULL, &list);
    bool ok = true;
    for (int i = 0; ok && i < n; i++) {
        if (list[i].active || !sp_save_dir(NULL, list[i].name, dir, sizeof dir) || !strcmp(dir, active)) continue;
        if (look) look(dir, s);
        else ok = copy(dir, s, why, cap);
    }
    free(list);
    return ok;
}

void more_armor_look(MoreArmorSaves *s) {
    *s = (MoreArmorSaves){0};
    each(look_in, NULL, s, NULL, 0);
}

static bool copy_one(const char *save, MoreArmorSaves *s, char *why, size_t cap) {
    char to[1100];
    static ScReport r;
    sc_backup_path(save, to, sizeof to);
    ScCode c = sc_backup(save, to, &r);
    if (c == SC_OK && !s->profiles++) snprintf(s->backup, sizeof s->backup, "%s", to);
    if (c == SC_OK || c == SC_NO_SAVE) return true;
    snprintf(why, cap, "%s", save);
    return false;
}

bool more_armor_backup(MoreArmorSaves *s, char *why, size_t cap) {
    s->profiles = 0;
    return each(NULL, copy_one, s, why, cap);
}
