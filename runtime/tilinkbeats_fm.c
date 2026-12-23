// Hyrule FM, Tilink Beats' station of the game's own music (tilinkbeats.h).
//
// The tracks are the game's music streams, read from the player's game files (<romfs>/Sound/Resource/Stream/*.bfstm)
// and decoded here as they play; nothing of the game ships with Savage Wind. A BFSTM is a header (INFO: rate,
// channels, loop points, block sizes, each channel's DSP-ADPCM coefficients; SEEK: every block's starting history per
// channel) and a DATA section of blocks, each holding one run of bytes per channel. BOTW's are 48 kHz DSP-ADPCM,
// 8192 bytes (14336 samples) a block. The first two channels are played (the others are layers or surround).
//
// A thread keeps a quarter of a second queued on an SDL audio stream of its own, next to the game's. A looping track
// plays its loop once more when it is short, then fades into the next one of a shuffled order.
#include "tilinkbeats.h"

#include <math.h>
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gamefs.h"
#include "input_bind.h"
#include "platform.h"
#include "benchmark.h"
#include "rt.h"
#include "settings.h"

typedef struct {
    const char *file, *name;
} Track;
// Places and journeys; no boss or ending music (a radio shouldn't spoil the game)
#define FM_LEVEL 1.0f

static const Track k_tracks[] = {
    {"BGM_Spot_KakarikoVillage_Allday", "Kakariko Village"},
    {"BGM_Spot_NewHatenoVillage_Allday", "Hateno Village"},
    {"BGM_Spot_NewZoraVillage_Allday", "Zora's Domain"},
    {"BGM_Spot_NewGoronCity_Allday", "Goron City"},
    {"BGM_Spot_NewGerudoCity_Allday", "Gerudo Town"},
    {"BGM_Spot_RitoVillage_Allday", "Rito Village"},
    {"BGM_Spot_NewKoroguForest_Allday", "Korok Forest"},
    {"BGM_Spot_SouthernVillage_Allday", "Lurelin Village"},
    {"BGM_Spot_FrontierVillage_Married", "Tarrey Town"},
    {"BGM_Spot_Umayado", "Stable"},
    {"BGM_horseDay_loop", "Riding (Day)"},
    {"BGM_horseNight_loop", "Riding (Night)"},
    {"BGM_SpSpot_Musician", "Kass"},
    {"BGM_Spot_TempleOfTime", "Temple of Time"},
    {"BGM_Spot_FairySpring", "Great Fairy Fountain"},
    {"BGM_SpSpot_MazeForest_main", "Lost Woods"},
    {"BGM_spSpot_CastleTown", "Castle Town Ruins"},
    {"Bgm_Spot_HatenoAncinetLabo", "Hateno Ancient Tech Lab"},
    {"Bgm_Spot_AkkareAncientLabo", "Akkala Ancient Tech Lab"},
    {"Bgm_Spot_MamonoShop", "Fang and Bone"},
    {"BGM_Spot_HorseGod", "Horse God"},
};
#define NTRACKS ((int)(sizeof k_tracks / sizeof k_tracks[0]))

#define RATE 48000
#define SHORT_TRACK (120 * RATE)   // a looping track shorter than this plays its loop once more
#define LONG_TRACK (240 * RATE)    // a track fades into the next one after this long
#define FADE_OUT (2 * RATE)

typedef struct {
    GfFile *f;
    uint32_t nch, loop, loop_start, samples, nblocks, block_size, block_samples, last_size, last_samples, last_padded;
    long data, seek;                // file offsets: the first block, the SEEK section's entries (0: none)
    int16_t coef[2][16];
    int h1[2], h2[2];               // the decoder's history, per played channel
    uint32_t block;                 // the next block to decode
    uint32_t skip;                  // samples of it to drop (a loop start inside a block)
    uint64_t played;                // samples given out since the track started
    bool looped;
} Stream;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static bool g_started;
static _Atomic bool g_want, g_skip, g_back;
static _Atomic int g_now = -1;      // the playing track's index in k_tracks
static int g_avail = -1;            // (-1: not looked yet)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static bool read_at(GfFile *f, long at, void *to, size_t n) { return at >= 0 && gf_pread(f, to, n, (uint64_t)at) == (int64_t)n; }

static GfFile *track_open(int i) {
    char path[1024];
    if (!g_romfs_dir) return NULL;
    snprintf(path, sizeof path, "%s/Sound/Resource/Stream/%s.bfstm", g_romfs_dir, k_tracks[i].file);
    return gf_open(path);
}

bool st_fm_available(void) {
    if (g_avail < 0) {
        int n = 0;
        for (int i = 0; i < NTRACKS; i++) {
            GfFile *f = track_open(i);
            if (f) n++, gf_close(f);
        }
        g_avail = n;
        LOG("[tilinkbeats] Hyrule FM: %d of %d tracks in the game files\n", n, NTRACKS);
    }
    return g_avail > 0;
}

// The header of the open file; false when it isn't a stream this decoder plays
static bool stream_header(Stream *s) {
    uint8_t h[0x80];   // (up to 8 sections: the village streams have a fourth one)
    if (!read_at(s->f, 0, h, sizeof h) || memcmp(h, "FSTM", 4) || rd16(h + 4) != 0xFEFF) return false;
    uint32_t info = 0, seek = 0, data = 0;
    for (unsigned i = 0, n = rd16(h + 0x10); i < n && i < 8; i++) {
        const uint8_t *r = h + 0x14 + i * 12;
        if (rd16(r) == 0x4000) info = rd32(r + 4);
        if (rd16(r) == 0x4001) seek = rd32(r + 4);
        if (rd16(r) == 0x4002) data = rd32(r + 4);
    }
    uint8_t b[0x800];
    int64_t n = info && data ? gf_pread(s->f, b, sizeof b, info) : 0;
    if (n < 0x80 || memcmp(b, "INFO", 4)) return false;
    const uint8_t *body = b + 8;
    size_t blen = (size_t)n - 8;
    uint32_t si = rd32(body + 4), tab = rd32(body + 20);
    if (si + 0x38 > blen || tab + 4 > blen || body[si] != 2) return false;   // DSP-ADPCM only
    const uint8_t *st = body + si;
    s->loop = st[1], s->nch = st[2];
    s->loop_start = rd32(st + 8), s->samples = rd32(st + 0xC), s->nblocks = rd32(st + 0x10);
    s->block_size = rd32(st + 0x14), s->block_samples = rd32(st + 0x18);
    s->last_size = rd32(st + 0x1C), s->last_samples = rd32(st + 0x20), s->last_padded = rd32(st + 0x24);
    uint32_t seek_interval = rd32(st + 0x2C), data_off = rd32(st + 0x34);
    if (rd32(st + 4) != RATE || !s->nch || s->nch > 16 || !s->nblocks || !s->block_samples || s->block_size > 65536 ||
        s->block_samples > s->block_size / 8 * 14 || s->last_samples > s->block_samples || s->last_size > s->block_size)
        return false;
    for (uint32_t c = 0; c < 2; c++) {
        uint32_t src = c < s->nch ? c : 0;   // (mono: the one channel on both sides)
        if (tab + 4 + (src + 1) * 8 > blen) return false;
        uint32_t ci = tab + rd32(body + tab + 4 + src * 8 + 4);
        if (ci + 8 > blen) return false;
        uint32_t a = ci + rd32(body + ci + 4);
        if (a + 32 > blen) return false;
        for (int k = 0; k < 16; k++) s->coef[c][k] = (int16_t)rd16(body + a + k * 2);
    }
    s->data = (long)data + 8 + (long)data_off;
    s->seek = seek && seek_interval == s->block_samples ? (long)seek + 8 : 0;
    return true;
}

// Moves to a block: its starting history comes from the SEEK section (block 0 starts from silence)
static bool stream_seek(Stream *s, uint32_t block) {
    memset(s->h1, 0, sizeof s->h1), memset(s->h2, 0, sizeof s->h2);
    if (block) {
        if (!s->seek) return false;
        for (uint32_t c = 0; c < 2; c++) {
            uint8_t e[4];
            uint32_t src = c < s->nch ? c : 0;
            if (!read_at(s->f, s->seek + (long)(block * s->nch + src) * 4, e, 4)) return false;
            s->h1[c] = (int16_t)rd16(e), s->h2[c] = (int16_t)rd16(e + 2);
        }
    }
    s->block = block;
    return true;
}

// The next block as interleaved stereo; returns its samples (0 at the end or on a read error)
static uint32_t stream_block(Stream *s, int16_t *out) {
    static uint8_t raw[65536];
    if (s->block >= s->nblocks) return 0;
    bool last = s->block == s->nblocks - 1;
    uint32_t size = last ? s->last_size : s->block_size, count = last ? s->last_samples : s->block_samples;
    long at = s->data + (long)s->block * s->nch * s->block_size;
    for (uint32_t c = 0; c < 2; c++) {
        uint32_t src = c < s->nch ? c : 0;
        if (!read_at(s->f, at + (long)src * (last ? s->last_padded : s->block_size), raw, size))
            return 0;
        int h1 = s->h1[c], h2 = s->h2[c];
        const int16_t *coef = s->coef[c];
        for (uint32_t k = 0, fr = 0; k < count; fr += 8) {
            if (fr + 8 > size) { count = k; break; }
            int scale = 1 << (raw[fr] & 0xF), c1 = coef[(raw[fr] >> 4 & 7) * 2], c2 = coef[(raw[fr] >> 4 & 7) * 2 + 1];
            for (int j = 0; j < 14 && k < count; j++, k++) {
                int nib = j & 1 ? raw[fr + 1 + j / 2] & 0xF : raw[fr + 1 + j / 2] >> 4;
                if (nib >= 8) nib -= 16;
                int v = (((nib * scale) << 11) + 1024 + c1 * h1 + c2 * h2) >> 11;
                v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
                out[k * 2 + c] = (int16_t)v;
                h2 = h1, h1 = v;
            }
        }
        s->h1[c] = h1, s->h2[c] = h2;
    }
    s->block++;
    return count;
}

static void stream_close(Stream *s) {
    gf_close(s->f);
    memset(s, 0, sizeof *s);
}

static bool stream_open(Stream *s, int track) {
    stream_close(s);
    s->f = track_open(track);
    if (s->f && stream_header(s) && stream_seek(s, 0)) return true;
    if (s->f) LOG("[tilinkbeats] %s: not a stream Hyrule FM can play\n", k_tracks[track].file);
    stream_close(s);
    return false;
}

// A shuffled order of the tracks, dealt again when it runs out (never the same track twice in a row)
static int next_track(void) {
    static int order[NTRACKS], left, last = -1;
    static uint64_t rng;
    if (!rng) rng = plat_now_ns() | 1;
    for (int tries = 0; tries < NTRACKS * 3; tries++) {
        if (!left) {
            for (int i = 0; i < NTRACKS; i++) order[i] = i;
            for (int i = NTRACKS - 1; i > 0; i--) {
                rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
                int j = (int)(rng % (uint64_t)(i + 1)), t = order[i];
                order[i] = order[j], order[j] = t;
            }
            left = NTRACKS;
            if (order[left - 1] == last && NTRACKS > 1) { int t = order[0]; order[0] = order[left - 1], order[left - 1] = t; }
        }
        int t = order[--left];
        GfFile *f = track_open(t);
        if (!f) continue;
        gf_close(f);
        return last = t;
    }
    return -1;
}

static void *fm_thread(void *arg) {
    (void)arg;
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, RATE};
    SDL_AudioStream *out = SDL_InitSubSystem(SDL_INIT_AUDIO)
                               ? SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL) : NULL;
    if (!out) {
        LOG("[tilinkbeats] Hyrule FM: no audio stream (%s)\n", SDL_GetError());
        return NULL;
    }
    static int16_t pcm[16384 * 2];
    Stream s = {0};
    float fade = 0;            // 0..1, follows g_want
    bool device_on = false;
    uint32_t out_left = 0;     // samples left of the track's fade-out (0: not fading out)
    for (;;) {
        bool want = g_want;
        if (want && !device_on) SDL_ResumeAudioStreamDevice(out), device_on = true;
        fade += want ? 0.04f : -0.05f;   // (20 ms steps: half a second in, a little faster out)
        fade = fade < 0 ? 0 : fade > 1 ? 1 : fade;
        if (!want && fade == 0 && device_on) SDL_PauseAudioStreamDevice(out), device_on = false;
        float vol = (g_settings.mute_unfocused && !input_window_focused()) || bench_muted() ? 0.0f : g_settings.volume;
        // (the streams are mastered near full scale and the game mixes its music well under that: FM_LEVEL brings the
        // station to the game's level at 100 %; the setting is perceptual, as the music volume's)
        SDL_SetAudioStreamGain(out, vol * FM_LEVEL * tilinkbeats_level() * fade);
        if (atomic_exchange(&g_skip, false) && s.f) stream_close(&s), SDL_ClearAudioStream(out), out_left = 0;
        while (device_on && SDL_GetAudioStreamQueued(out) < RATE * 4 / 4) {   // a quarter of a second ahead
            if (!s.f) {
                // (5: the track before this one, once; then the shuffle goes on)
                static int before = -1;
                int back = atomic_exchange(&g_back, false) ? before : -1, t = back >= 0 ? back : next_track();
                if (t < 0 || !stream_open(&s, t)) { g_now = -1; break; }
                before = g_now >= 0 && g_now != t ? g_now : before;
                g_now = t, out_left = 0;
                LOG("[tilinkbeats] Hyrule FM: %s\n", k_tracks[t].name);
            }
            uint32_t n = stream_block(&s, pcm), from = 0;
            if (s.skip) from = s.skip < n ? s.skip : n, s.skip = 0;
            if (!n) {   // the end: a short looping track goes round once more, else the next track
                if (s.loop && !s.looped && s.played < SHORT_TRACK && s.loop_start < s.samples &&
                    stream_seek(&s, s.loop_start / s.block_samples)) {
                    s.looped = true, s.skip = s.loop_start % s.block_samples;
                    continue;
                }
                stream_close(&s);
                continue;
            }
            // the fade into the next track: before the last end of a track, or once it has played long enough
            uint64_t total = (uint64_t)s.samples + (s.looped ? s.samples - s.loop_start : 0);
            bool final_pass = !s.loop || s.looped || s.played >= SHORT_TRACK || !s.seek;
            if (!out_left && ((final_pass && s.played + FADE_OUT >= total) || s.played >= LONG_TRACK)) out_left = FADE_OUT;
            bool fading = out_left > 0;
            for (uint32_t k = from; k < n && out_left; k++, out_left--) {
                pcm[k * 2] = (int16_t)((int64_t)pcm[k * 2] * out_left / FADE_OUT);
                pcm[k * 2 + 1] = (int16_t)((int64_t)pcm[k * 2 + 1] * out_left / FADE_OUT);
                if (out_left == 1) n = k + 1;   // (the rest of the block is past the fade)
            }
            SDL_PutAudioStreamData(out, pcm + from * 2, (int)((n - from) * 4));
            s.played += n - from;
            if (fading && !out_left) stream_close(&s);
        }
        SDL_Delay(20);
    }
    return NULL;
}

void st_fm_play(bool on) {
    g_want = on;
    if (!on) return;
    pthread_mutex_lock(&g_lock);
    if (!g_started) g_started = !pthread_create(&g_thread, NULL, fm_thread, NULL);
    pthread_mutex_unlock(&g_lock);
}

void st_fm_next(void) { g_skip = true; }
void st_fm_prev(void) { g_back = true, g_skip = true; }

bool st_fm_now(char *title, size_t cap) {
    int t = g_now;
    if (t < 0 || t >= NTRACKS) return false;
    snprintf(title, cap, "%s", k_tracks[t].name);
    return true;
}
