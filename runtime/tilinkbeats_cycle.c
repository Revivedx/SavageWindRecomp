// What happens to the Master Cycle Zero, for its radio (tilinkbeats.h), told by the sounds the game plays for it
// (Sound/Resource/GameROMMotorcycle.bars): Motorcycle_Disappear when the cycle vanishes (put away with the rune,
// wrecked, sunk), MotorcycleNoGas when its energy has run out, Motorcycle_Charge... when it is fed again. The game
// plays a sound as DSP-ADPCM voices that carry the sound's own 16 coefficients (runtime/music_volume.c tells music
// from the rest the same way), so a voice acquired with one of those sounds' coefficients says which it was.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"
#include "tilinkbeats.h"

static inline uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline int32_t rd32i(const uint8_t *p) { int32_t v; memcpy(&v, p, 4); return v; }

#define CYCLE_CHANS 24
static int16_t g_coefs[CYCLE_CHANS][16];
static int g_kind[CYCLE_CHANS];
static _Atomic int g_nch;
static atomic_bool g_loaded;

// A named sound's FWAV in a BARS file (as runtime/shrine_sensor.c finds the sensor's): its channels' coefficients
static int note_sound(const uint8_t *bars, size_t size, const char *sound, int kind, int n0) {
    if (size < 16 || memcmp(bars, "BARS", 4) || memcmp(bars + 8, "\xFF\xFE", 2)) return n0;
    uint32_t cnt = rd32(bars + 12);
    if (16 + (uint64_t)cnt * 12 > size) return n0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t at = rd32(bars + 16 + cnt * 4 + i * 8), wave = rd32(bars + 20 + cnt * 4 + i * 8);
        if ((uint64_t)at + 0x1C > size || memcmp(bars + at, "AMTA\xFF\xFE", 6)) continue;
        uint32_t strg = rd32(bars + at + 0x18);
        if ((uint64_t)at + strg + 8 > size || memcmp(bars + at + strg, "STRG", 4)) continue;
        size_t name = (size_t)at + strg + 8;
        if (!memchr(bars + name, '\0', size - name) || strcmp((const char *)bars + name, sound)) continue;
        if (wave >= size || size - wave < 0x2C || memcmp(bars + wave, "FWAV\xFF\xFE", 6)) return n0;
        const uint8_t *w = bars + wave;
        size_t wsize = size - wave;
        uint16_t nsec = rd16(w + 0x10);
        uint32_t io = 0, isz = 0;
        for (uint16_t s = 0; s < nsec && 0x14 + (size_t)(s + 1) * 12 <= wsize; s++)
            if (rd16(w + 0x14 + s * 12) == 0x7000) io = rd32(w + 0x14 + s * 12 + 4), isz = rd32(w + 0x14 + s * 12 + 8);
        if (!io || isz < 0x20 || (uint64_t)io + isz > wsize) return n0;
        const uint8_t *info = w + io;
        if (memcmp(info, "INFO", 4) || info[8] != 2) return n0;   // (DSP-ADPCM only)
        uint32_t nch = rd32(info + 0x1C);
        int n = n0;
        for (uint32_t c = 0; c < nch && n < CYCLE_CHANS && 0x20 + (uint64_t)(c + 1) * 8 <= isz; c++) {
            int32_t rel = rd32i(info + 0x1C + 4 + c * 8 + 4);
            if (rel < 0 || 0x1C + (size_t)rel + 20 > isz) continue;
            const uint8_t *ci = info + 0x1C + rel;
            int32_t a = rd32i(ci + 12);
            if (a <= 0 || 0x1C + (size_t)rel + (size_t)a + 32 > isz) continue;
            g_kind[n] = kind;
            memcpy(g_coefs[n++], ci + a, 32);
        }
        return n;
    }
    return n0;
}

// The bank, from the player's game files: in the game's own folder when the DLC was merged into it, else the DLC's
void st_cycle_load(void) {
    if (atomic_exchange(&g_loaded, true) || !g_romfs_dir) return;
    static const char *const where[] = {"%s/Sound/Resource/GameROMMotorcycle.bars", "%s/../aoc2/0010/Sound/Resource/GameROMMotorcycle.bars",
                                        "%s/../aoc1/0010/Sound/Resource/GameROMMotorcycle.bars", "%s/../aoc2/Sound/Resource/GameROMMotorcycle.bars",
                                        "%s/../aoc1/Sound/Resource/GameROMMotorcycle.bars"};
    int n = 0;
    for (size_t i = 0; i < sizeof where / sizeof *where && !n; i++) {
        char path[1024];
        snprintf(path, sizeof path, where[i], g_romfs_dir);
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        uint8_t *d = size > 0 && size < (64 << 20) ? malloc((size_t)size) : NULL;
        static const struct { const char *sound; int kind; } k_sounds[] = {
            {"Motorcycle_Disappear", ST_CYCLE_GONE}, {"MotorcycleNoGas", ST_CYCLE_NO_ENERGY}, {"MotorcycleNoGasSmokeShort", ST_CYCLE_NO_ENERGY},
            {"Motorcycle_ChargeEnergy", ST_CYCLE_CHARGED}, {"Motorcycle_ChargeEnergyFairy", ST_CYCLE_CHARGED}, {"Motorcycle_ChargeFinish", ST_CYCLE_CHARGED}};
        if (d && !fseek(f, 0, SEEK_SET) && fread(d, 1, (size_t)size, f) == (size_t)size)
            for (size_t k = 0; k < sizeof k_sounds / sizeof *k_sounds; k++) n = note_sound(d, (size_t)size, k_sounds[k].sound, k_sounds[k].kind, n);
        free(d);
        fclose(f);
    }
    atomic_store(&g_nch, n);
    LOG("[tilinkbeats] the cycle's sounds: %d voice(s) known%s\n", n, n ? "" : " (the radio stops by distance only)");
}

int st_cycle_voice(const int16_t *coefs) {
    int n = atomic_load(&g_nch);
    for (int i = 0; i < n; i++)
        if (!memcmp(g_coefs[i], coefs, 32)) return g_kind[i];
    return 0;
}
