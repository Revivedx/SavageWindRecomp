// The game's own options (the console game's pause menu > System > Options), for the F1 menu's Gameplay page: game data
// flags kept in option.sav (save format 7 in the player's Bootup.pack: GameData/savedataformat), with their kinds,
// defaults and ranges from GameData/gamedata. While the game runs they are read in its memory (achievements_live.c
// ach_live_flag), where the game reads them as it goes (camera, jump button, minimap...), and set through the game's
// own code on its thread (game_opt_tick), as its Options screen does. The game keeps the image of option.sav in memory
// and only a flag set that way gets into it: every autosave writes that image over the file, and loading a save reads
// the options back from the file, so a value only put in the flag came back as it was before (#1652). Set in
// option.sav too, so the next start has it even without a save in between.
//
// option.sav: u32 version (0x4730), u32 0xffffffff, u32 1, then (u32 crc32 of the flag's name, u32 value) pairs.
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "achievements.h"
#include "game_flags.h"
#include "game_sites.h"
#include "hle.h"
#include "services/save_profiles.h"
#include "settings.h"

typedef struct { const char *name; bool s32; int def, lo, hi; } GameOpt;
static const GameOpt k_opts[GOPT_COUNT] = {
    [GOPT_INVERT_Y] = {"CameraUpDownReverse", false, 0, 0, 1},
    [GOPT_INVERT_X] = {"CameraRLReverse", false, 0, 0, 1},
    [GOPT_JUMP_SWAP] = {"JumpButtonChange", false, 0, 0, 1},
    [GOPT_MOTION_AIM] = {"GyroOnOff", false, 1, 0, 1},
    [GOPT_RUBY] = {"TextRubyOnOff", false, 1, 0, 1},
    [GOPT_MINIMAP_NORTH] = {"MiniMapDirection", false, 0, 0, 1},
    [GOPT_CAMERA_SPEED] = {"StickSensitivity", true, 2, 0, 4},
    [GOPT_AMIIBO] = {"AmiiboItemOnOff", false, 0, 0, 1},
    [GOPT_HUD_PRO] = {"MainScreenOnOff", false, 0, 0, 1},
    [GOPT_MESSAGE_OPAQUE] = {"TextWindowChange", true, 1, 1, 2},
};

static uint32_t crc32_of(const char *s) {
    uint32_t c = 0xffffffffu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
    }
    return ~c;
}

static uint32_t hash_of(int id) {
    static uint32_t h[GOPT_COUNT];
    if (!h[id]) h[id] = crc32_of(k_opts[id].name);
    return h[id];
}

// <save root>/save_0/option.sav: the game's session's (what the game mounted), or the active profile's before a game
static void option_path(char *out, size_t cap) {
    snprintf(out, cap, "%s/save_0/option.sav", sp_session_save_dir());
}

// The file's value for a hash (false: no file, or the flag isn't in it)
static bool file_get(uint32_t hash, uint32_t *v) {
    char path[1100];
    option_path(path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint32_t head[3], pair[2];
    bool found = false;
    if (fread(head, 4, 3, f) == 3)
        while (fread(pair, 4, 2, f) == 2)
            if (pair[0] == hash) { *v = pair[1], found = true; break; }
    fclose(f);
    return found;
}

static bool file_set(uint32_t hash, uint32_t v) {
    char path[1100];
    option_path(path, sizeof path);
    FILE *f = fopen(path, "r+b");
    if (!f) return false;
    uint32_t head[3], pair[2];
    bool done = false;
    if (fread(head, 4, 3, f) == 3)
        for (long at = 12; fread(pair, 4, 2, f) == 2; at += 8)
            if (pair[0] == hash) {
                done = fseek(f, at + 4, SEEK_SET) == 0 && fwrite(&v, 4, 1, f) == 1;
                break;
            }
    fclose(f);
    return done;
}

static int clamp(int id, int v) {
    return v < k_opts[id].lo ? k_opts[id].lo : v > k_opts[id].hi ? k_opts[id].hi : v;
}

bool game_opt_live(int id) {
    uint64_t obj;
    bool s32;
    return id >= 0 && id < GOPT_COUNT && ach_live_flag(hash_of(id), &obj, &s32);
}

// The flag's value in the game's memory (false: not found there)
static bool live_get(int id, int *v) {
    uint64_t obj;
    bool s32;
    if (!ach_live_flag(hash_of(id), &obj, &s32)) return false;
    *v = s32 ? (int)*(volatile int32_t *)(uintptr_t)(obj + 0x18) : *(volatile uint8_t *)(uintptr_t)(obj + 0xb) & 1;
    return true;
}

static _Atomic int want[GOPT_COUNT];  // a value to set on the game's thread, + 1 (0: none)
static _Atomic bool ticking;          // the game runs its frames: it takes them

// Before the first game there is no option.sav (the game makes it): what the player set in Savage Wind Configuration
// went nowhere, and every switch jumped back (#1848). Those values wait in savagewind.ini (game_options_first: three
// bits for each option, its value + 1), go to the game once it runs, and leave the settings when option.sav has them.
_Static_assert(GOPT_COUNT * 3 <= 32, "game_options_first holds every option");
static int first_get(int id) { return (int)(__atomic_load_n(&g_settings.game_options_first, __ATOMIC_RELAXED) >> id * 3 & 7) - 1; }
static void first_set(int id, int v) {  // (-1: none)
    unsigned old = __atomic_load_n(&g_settings.game_options_first, __ATOMIC_RELAXED), now;
    do now = (old & ~(7u << id * 3)) | (unsigned)(v + 1) << id * 3;
    while (!__atomic_compare_exchange_n(&g_settings.game_options_first, &old, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    if (now != old) settings_save();
}
static bool first_looked;    // this game was looked at once: an option.sav from now on is one it makes
static unsigned first_wait;  // frames until the next look
static void first_tick(void) {
    if (!__atomic_load_n(&g_settings.game_options_first, __ATOMIC_RELAXED)) return;
    if (first_wait) { first_wait--; return; }
    first_wait = 15;
    for (int id = 0; id < GOPT_COUNT; id++) {
        int first = first_get(id), v;
        uint32_t file;
        if (first < 0) continue;
        bool made = file_get(hash_of(id), &file);
        if (made && !first_looked) { first_set(id, -1); continue; }  // (a save that was there: its own options stay)
        if (atomic_load(&want[id]) || !live_get(id, &v)) continue;
        // Starting without an option.sav, the game sets its defaults, also after it was given these: given again, until
        // the game and its option.sav both have them
        if (v != clamp(id, first)) atomic_store(&want[id], clamp(id, first) + 1);
        else if (made && file_set(hash_of(id), (uint32_t)v)) first_set(id, -1);
    }
    first_looked = true;
}

RT_ON_RESET(game_opt_reset) {
    atomic_store(&ticking, false);
    first_looked = false; first_wait = 0;
    for (int i = 0; i < GOPT_COUNT; i++) atomic_store(&want[i], 0);
}

// The game's option entry (0x30 bytes: +8 the flag's name) for an option: its index in the Options screen's table, -1: none
static int entry_of(int id) {
    uint32_t n = LD32(g_site.opt_table);
    uint64_t e = LD64(g_site.opt_table + 8);
    for (uint32_t i = 0; e && i < n; i++) {
        uint64_t name = LD64(e + i * 0x30ull + 8);
        if (name && !strcmp((const char *)(uintptr_t)name, k_opts[id].name)) return (int)i;
    }
    return -1;
}

// The player set a row of the game's own Options screen, or it went back to its default (runtime/ui/game_options.mm
// rt_opt_store, rt_opt_reset; row +0x50 its entry, +0x54 on/off, +0x58 value): that is the value to keep now
static bool storing;  // (game_opt_tick's own call)
void game_opt_row(uint64_t row, bool to_default) {
    if (storing || !__atomic_load_n(&g_settings.game_options_first, __ATOMIC_RELAXED)) return;
    for (int id = 0; id < GOPT_COUNT; id++)
        if (first_get(id) >= 0 && entry_of(id) == (int)LD32(row + 0x50)) {
            int v = to_default ? k_opts[id].def : k_opts[id].s32 ? (int)LD32(row + 0x58) : LD8(row + 0x54) != 0;
            atomic_store(&want[id], 0);
            first_set(id, clamp(id, v));
        }
}

// The game's thread, once a frame (runtime/hle/framepace.c rt_vfr_update): the values asked for, stored by the code that
// stores a row of its Options screen (opt_store). It refuses while a save is being loaded: asked again the next frame.
void game_opt_tick(void) {
    atomic_store_explicit(&ticking, true, memory_order_relaxed);
    first_tick();
    for (int id = 0; id < GOPT_COUNT; id++) {
        int w = atomic_load_explicit(&want[id], memory_order_relaxed), v, entry;
        Cpu *c;
        if (!w || !live_get(id, &v)) continue;
        if (v != w - 1) {
            if ((entry = entry_of(id)) < 0 || !(c = kernel_current_cpu())) continue;
            // a row object, as far as opt_store reads it: +0x50 entry, +0x54 on/off, +0x58 value, +0x64 button state,
            // +0x68 the flag's type (0 bool, 1 s32)
            Cpu saved = *c;
            uint64_t row = (c->sp - 0x100) & ~15ull;
            memset((void *)(uintptr_t)row, 0, 0x98);
            ST32(row + 0x50, (uint32_t)entry);
            ST8(row + 0x54, w - 1 != 0);
            ST32(row + 0x58, (uint32_t)(w - 1));
            ST8(row + 0x64, w - 1 != 0);
            ST32(row + 0x68, k_opts[id].s32);
            c->sp = row, c->x[0] = row;
            storing = true;
            guest_call(c, g_site.opt_store);
            storing = false;
            cpu_put_back(c, &saved);
            if (!live_get(id, &v) || v != w - 1) continue;
        }
        atomic_compare_exchange_strong(&want[id], &w, 0);  // (not a newer one)
    }
}

int game_opt_get(int id) {
    if (id < 0 || id >= GOPT_COUNT) return 0;
    int w = atomic_load(&want[id]), cur;
    if (w) return w - 1;
    if (live_get(id, &cur)) return clamp(id, cur);
    uint32_t v;
    if (file_get(hash_of(id), &v)) return clamp(id, (int)v);
    return first_get(id) >= 0 ? clamp(id, first_get(id)) : k_opts[id].def;
}

void game_opt_set(int id, int v) {
    if (id < 0 || id >= GOPT_COUNT) return;
    v = clamp(id, v);
    uint64_t obj;
    bool s32;
    if (g_site.opt_store && g_site.opt_table && atomic_load(&ticking)) atomic_store(&want[id], v + 1);
    else if (ach_live_flag(hash_of(id), &obj, &s32)) {
        if (s32) *(volatile int32_t *)(uintptr_t)(obj + 0x18) = v;
        else {
            volatile uint8_t *b = (volatile uint8_t *)(uintptr_t)(obj + 0xb);
            *b = (uint8_t)((*b & ~1u) | (v & 1));
        }
    }
    if (file_set(hash_of(id), (uint32_t)v)) first_set(id, -1);
    else {
        first_set(id, v);
        fprintf(stderr, "[options] %s = %d: kept in the settings until the game has made its option.sav\n", k_opts[id].name, v);
    }
}

int game_opt_default(int id) { return id >= 0 && id < GOPT_COUNT ? k_opts[id].def : 0; }

void game_opt_defaults(void) {
    for (int i = 0; i < GOPT_COUNT; i++) game_opt_set(i, k_opts[i].def);
}
