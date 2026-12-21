// Cheats > Map > More map stamps: see runtime/map_stamps.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "cpu.h"

#define STAMPS_GAME 100
#define STAMPS_MAX 99999
#define STAMPS_ICONS 3000  // at most on the map screen at once (tools/patches.py has it too)

// The game's map (tools/patches.py _stamp*)
uint32_t rt_stamps_max(uint32_t made);
int rt_stamps_max_moved(void);
uint32_t rt_stamps_left(uint32_t used);
uint64_t rt_stamp_next(uint64_t map);
void rt_stamps_load(Cpu *c, uint64_t map);
void rt_stamps_loaded(Cpu *c, uint64_t map);
void rt_stamps_store(uint64_t map);
void rt_stamps_view(Cpu *c, uint64_t map);
void rt_stamps_free(uint64_t map);

// The save's files (services/fs.c). `data`: what the game reads instead of the file (NULL: the file itself);
// `from`: the folder of the checkpoint that data comes from, if any.
void map_stamps_save_read(const char *game_data, const uint8_t *data, size_t size, const char *from);
void map_stamps_save_written(const char *game_data);
