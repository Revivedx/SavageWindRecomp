// Which of the game's meshes are window glass, so that ray-traced sun shadows let the sun through them
// (rt_glass.c: the reading thread; rt_glass_keys.c: the parts with no thread and no game files, tests/test_rt_glass.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What a draw is matched by: its index count, the vertices its indices use, and a checksum of the first
// RT_GLASS_HEAD bytes of its first vertex buffer.
typedef struct { uint32_t count, used, vcrc; } GlassKey;
typedef struct { GlassKey *k; uint32_t n, cap; } GlassKeys;
#define RT_GLASS_HEAD 64

uint32_t rt_glass_crc(const uint8_t *p, size_t n);
// One unpacked model file: adds a key for each level of detail of each shape whose material's name says glass.
// Any bytes may be given: nothing is read past n. false: no memory.
bool rt_glass_file_keys(GlassKeys *out, const uint8_t *d, size_t n);
void rt_glass_sort(GlassKeys *t);  // sorted, each key once
bool rt_glass_has(const GlassKey *t, uint32_t n, uint32_t count, uint32_t used, uint32_t vcrc);  // (t sorted)
// A number that changes when a model file is added, removed, renamed or changes size: start from RT_GLASS_MARK0 and
// give every file in the image's order.
#define RT_GLASS_MARK0 0xcbf29ce484222325ull
uint64_t rt_glass_mark(uint64_t mark, const char *path, uint64_t size);
// The keys kept between starts: that number and the keys, nothing else of the files.
bool rt_glass_cache_save(const char *path, uint64_t mark, const GlassKey *k, uint32_t n);
// 1: read into out (sorted as saved); 2: written for other model files; 0: no file, or not one of ours
int rt_glass_cache_load(const char *path, uint64_t mark, GlassKeys *out);

// The renderer's side (GPU thread). rt_glass_start: reads the keys in a thread of its own, once.
void rt_glass_start(void);
int rt_glass_is(uint32_t count, uint32_t used, uint32_t vcrc);  // 0: the keys are not read yet; 1: not glass; 2: glass
