// Entries made by setup, shared by the size display and the deletion allowlist.
#pragma once
#include "gamelib.h"

// Only there while something is converted (runtime/nup_convert.c), or after that was cut off
#define NUP_NOTE "nup-unfinished.txt"
#define NUP_UNPACKED ".from-nup"   // folders being written from a .nup
#define NUP_UNUSED ".unused"       // a folder being deleted

static const char *const GAME_FILES[] = {"exefs", "romfs", "romfs.bin", "nup.txt", NUP_NOTE, NUP_UNPACKED, NUP_UNUSED,
    GAMELIB_NAME, GAMELIB_NAME ".id", ".gamebuild",
    ".extract", "extract.log", "xci_secure", "nso_raw", "update_pfs", ".DS_Store",
    "aoc1", "aoc1.bin", "aoc2", "aoc2.bin", "aoc3", "aoc3.bin", "aoc4", "aoc4.bin",
    "aoc5", "aoc5.bin", "aoc6", "aoc6.bin", "aoc7", "aoc7.bin", "aoc8", "aoc8.bin"};
