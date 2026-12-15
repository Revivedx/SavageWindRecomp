// Many small cache entries in one file (the translations and the SPIR-V: shaders.c, spirv.c). As a file each, the
// 44000 that setup stores cost as long to create as to make (#1502). tests/test_cache_pack.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct CachePack CachePack;

// The pack in folder dir (made when missing): pack.bin, the entries' bytes one after another, and pack.idx, where each
// is. One process at a time adds to it: in any other cache_pack_put says false and the caller keeps its own file.
// NULL: the folder can't be used. Thread safe from here on.
CachePack *cache_pack_open(const char *dir);
bool cache_pack_has(CachePack *p, uint64_t id);
uint8_t *cache_pack_get(CachePack *p, uint64_t id, size_t *n);  // malloc'd; NULL: not there, or damaged (then forgotten)
bool cache_pack_put(CachePack *p, uint64_t id, const void *data, size_t n);  // (an id again: the last one counts)
void cache_pack_close(CachePack *p);  // (tests: the game leaves it open)
