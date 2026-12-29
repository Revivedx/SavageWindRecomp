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
// What cache_pack_get has read from the files so far, all packs: how many entries, and the time in ns, every thread's
void cache_pack_reads(uint64_t *n, uint64_t *ns);
bool cache_pack_put(CachePack *p, uint64_t id, const void *data, size_t n);  // (an id again: the last one counts)
// The pack.bin of folder dir read whole, in file order, so that the system's file cache has it: the bytes read
// (shaders.c; by folder, without opening the pack, so the process's own one stays its only writer)
uint64_t cache_pack_read_ahead(const char *dir);
// Those of the n entries of ids that are in the pack, read in file order into memory of its own, for cache_pack_get to
// give out once each. Nothing when they take more than room bytes. The bytes held; *need: what they take.
uint64_t cache_pack_hold(CachePack *p, const uint64_t *ids, size_t n, uint64_t room, uint64_t *need);
void cache_pack_let_go(CachePack *p);  // (what of that nobody asked for)
bool cache_pack_on_hard_drive(const char *dir);  // (a seek penalty: what the read ahead is for)
void cache_pack_close(CachePack *p);  // (tests: the game leaves it open)
