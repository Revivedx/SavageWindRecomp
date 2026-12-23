// What `ach_tool list` adds to the achievements table (runtime/achievements_defs.c) for RecompLauncher's list of them:
// a number, points and a built-in icon name for each, and a title or description of our own where the table's is also
// a name the game uses. docs/LAUNCHER-ACHIEVEMENTS.md.
//
// The number is what players' unlocks are kept under: never change or reuse one that was published. A new
// achievement takes the next free one, wherever it goes in the table.
#pragma once

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"  // (rows without a title of their own)

typedef struct {
    const char *id;    // achievements_defs.c
    int number;        // stable
    int points;        // 5, 10, 25 or 50
    const char *type;  // "progression", "win", "missable" or NULL
    const char *icon;  // a built-in one of the list format, with a tile colour
    const char *title, *desc;  // NULL: the table's
} AchListRow;

static const AchListRow g_ach_list[] = {
    {"leave_shrine", 1, 5, "progression", "sun:gold", "Good Morning"},
    {"first_enemy", 2, 5, NULL, "sword:gray"},
    {"shrine_1", 3, 5, NULL, "done:blue"},
    {"shrine_4", 4, 5, NULL, "puzzle:blue"},
    {"paraglider", 5, 5, "progression", "mountain:green"},
    {"beedle", 6, 5, NULL, "coins:gold"},
    {"flurry_rush", 7, 5, NULL, "slow:cyan"},
    {"perfect_guard", 8, 5, NULL, "shield:gray"},
    {"shield_surf", 9, 5, NULL, "fast:cyan"},
    {"korok_1", 10, 5, NULL, "leaf:green"},
    {"horse_registered", 11, 5, NULL, "steps:orange"},
    {"horse_iwata", 12, 5, NULL, "heart:orange", "A Name to Remember"},
    {"cook_10", 13, 5, NULL, "flame:orange"},
    {"runes", 14, 5, NULL, "magic:cyan"},
    {"guardians_10", 15, 10, NULL, "target:red"},
    {"shrine_25", 16, 10, NULL, "compass:blue"},
    {"map_towers", 17, 10, NULL, "map:blue"},
    {"korok_100", 18, 10, NULL, "leaf:cyan"},
    {"beast_ruta", 19, 10, NULL, "anchor:blue"},
    {"beast_rudania", 20, 10, NULL, "flame:red"},
    {"beast_naboris", 21, 10, NULL, "bolt:gold"},
    {"beast_medoh", 22, 10, NULL, "sparkles:green"},
    {"beast_all", 23, 25, NULL, "done:gold"},
    {"hylian_shield", 24, 10, NULL, "shield:blue"},
    {"master_sword", 25, 10, NULL, "sword:blue", "Worth the Hearts"},
    {"lost_woods", 26, 5, NULL, "ghost:green"},
    {"maracas", 27, 5, NULL, "music:green"},
    {"gerudo_outfit", 28, 5, NULL, "secret:pink"},
    {"arrows", 29, 10, NULL, "crosshair:orange"},
    {"old_memories", 30, 10, NULL, "swords:blue"},
    {"ancient_parts", 31, 10, NULL, "build:cyan"},
    {"cook_50", 32, 10, NULL, "flame:gold"},
    {"ganon", 33, 50, "win", "castle:red"},
    {"ganon_no_beasts", 34, 50, "missable", "castle:purple"},
    {"yiga_leader", 35, 10, NULL, "secret:red"},
    {"hearts_20", 36, 10, NULL, "heart:pink"},
    {"shrine_60", 37, 25, NULL, "compass:cyan"},
    {"eventide", 38, 10, NULL, "sun:orange"},
    {"stables", 39, 10, NULL, "steps:green"},
    {"lynel_all", 40, 25, NULL, "crown:orange", "Four Bad Afternoons"},
    {"memories", 41, 25, NULL, "book:purple", "It All Comes Back"},
    {"korok_mask", 42, 10, NULL, "ghost:cyan"},
    {"majora_mask", 43, 10, NULL, "moon:purple"},
    {"phantom_ganon", 44, 10, NULL, "ghost:purple"},
    {"royal_guard", 45, 10, NULL, "castle:blue"},
    {"obliterator", 46, 25, NULL, "skull:purple", "One Hit Each"},
    {"song_mipha", 47, 25, NULL, "music:blue", "A Verse for the Water", "Finish Mipha's trials."},
    {"song_revali", 48, 25, NULL, "music:cyan", "A Verse for the Wind", "Finish Revali's trials."},
    {"song_daruk", 49, 25, NULL, "music:red", "A Verse for the Fire", "Finish Daruk's trials."},
    {"song_urbosa", 50, 25, NULL, "music:gold", "A Verse for the Lightning", "Finish Urbosa's trials."},
    {"maz_koshia", 51, 25, NULL, "swords:purple"},
    {"ballad", 52, 25, NULL, "music:purple", "The Whole Song", "Finish the trials of all four Champions and the last one after them."},
    {"champions_photo", 53, 25, NULL, "together:gold"},
    {"master_cycle", 54, 25, NULL, "car:blue"},
    {"great_fairy", 55, 25, NULL, "sparkles:pink"},
    {"korok_450", 56, 25, NULL, "leaf:gold"},
    {"hearts_30", 57, 25, NULL, "heart:red"},
    {"cook_100", 58, 25, NULL, "flame:pink"},
    {"dark_armor", 59, 10, NULL, "moon:gray"},
    {"dex_food", 60, 25, NULL, "book:green"},
    {"shrine_120", 61, 50, NULL, "medal:blue"},
    {"dex_creatures", 62, 50, NULL, "bug:green"},
    {"korok_900", 63, 50, NULL, "endless:green"},
    {"master_mode", 64, 50, NULL, "crown:red"},
    {"master_red_bokoblin", 65, 10, NULL, "target:pink"},
    {"all", 66, 50, NULL, "crown:gold", "Nothing Left to Prove"},
    {"plus_ultra", 67, 10, NULL, "magic:blue"},
};
