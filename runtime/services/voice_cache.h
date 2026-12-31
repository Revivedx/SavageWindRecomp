// What fs.c's voice_redirect makes of the voice banks, kept in one file (cache/voices.bin) for the next start: making it
// reads some 1500 small files and packs StaticVoicePack.ssarc again for each language, 3 s, and over 10 s with a busy disk.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { int file; uint8_t *data; uint64_t size; } VoiceMade;  // file: which of the RomFS's files it stands for

// key: a hash of everything it was made from. *made is malloc'd, and so is each data. false: no file, another key, or
// damaged (nothing is given then)
bool voice_cache_load(const char *path, uint64_t key, VoiceMade **made, int *n);
bool voice_cache_store(const char *path, uint64_t key, const VoiceMade *made, int n);

#ifdef __cplusplus
}
#endif
