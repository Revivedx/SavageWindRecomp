// Music volume (the music_volume setting): the game's music gets its own volume, sound effects and voices keep theirs
// (issue #1083, as the Silence of the Wild mod did for Cemu by editing the game's own volume table).
//
// The game plays music as DSP-ADPCM voices of the nn::audio renderer, one per channel: the BGM streams
// (Sound/Resource/Stream/BGM_*.bfstm, Bgm*.bfstm) and the music banks (Sound/Resource/*Bgm*.bars: the field's phrases,
// the towns', Kass's songs). Each channel carries its own 16 ADPCM coefficients, computed per sound, so they tell a music
// voice from every other sound (runtime/shrine_sensor.c tells the sensor's voices apart the same way):
//   - when the game first reads a music file (runtime/services/fs.c), its channels' coefficient tables are noted here;
//   - a voice acquired with one of them (nn::audio::AcquireVoiceSlot, runtime/services/audio.c) is a music voice until
//     it is released, and the volume the game sets on it (nn::audio::SetVoiceVolume) is multiplied by the setting's
//     gain. A changed setting is applied at the game's next renderer update (RequestUpdateAudioRenderer).
// Only the volume value changes: the samples, the mix and the sound effects stay as the game made them, on the sdk's own
// renderer and on our audren:u mixer alike. Cutscene streams (Event*, Demo*) mix music with sound effects and stay as they
// are, whatever the volumes (scene_path): the sound effects' volume took the music of the cutscenes with it.
#include "music_volume.h"
#include "dualsense_speaker.h"
#include "hle.h"
#include "settings.h"
#include "tilinkbeats.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static inline uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline int32_t rd32i(const uint8_t *p) { int32_t v; memcpy(&v, p, 4); return v; }

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// ------------------------------------------------------------------ music files
bool music_path(const char *path) {
    if (!path) return false;
    static const char res[] = "Sound/Resource/";
    if (strncmp(path, res, sizeof res - 1)) return false;
    const char *name = path + sizeof res - 1;
    size_t n = strlen(name);
    if (!strncmp(name, "Stream/", 7)) {
        const char *s = name + 7;
        size_t sn = strlen(s);
        return sn > 6 && !strcasecmp(s + sn - 6, ".bfstm") && (!strncmp(s, "BGM_", 4) || !strncmp(s, "Bgm", 3));
    }
    if (strchr(name, '/') || n < 8 || strcasecmp(name + n - 5, ".bars")) return false;
    for (const char *p = name; p + 3 <= name + n - 5; p++)
        if (!strncmp(p, "Bgm", 3)) return true;
    return false;
}

bool voice_path(const char *path) {
    if (!path || strncmp(path, "Voice/", 6)) return false;
    size_t n = strlen(path);
    return (n > 5 && !strcasecmp(path + n - 5, ".bars")) || (n > 6 && !strcasecmp(path + n - 6, ".bfstm"));
}

bool scene_path(const char *path) {
    static const char dir[] = "Sound/Resource/Stream/";
    if (!path || strncmp(path, dir, sizeof dir - 1)) return false;
    const char *s = path + sizeof dir - 1;
    size_t n = strlen(s);
    return n > 6 && !strcasecmp(s + n - 6, ".bfstm") && (!strncmp(s, "Demo", 4) || !strncmp(s, "Event", 5) || !strncmp(s, "rEvent", 6));
}

// Coefficient tables, by a 64-bit hash of their 32 bytes: open addressing, a slot taken once and never freed.
#define COEF_CAP 32768
static uint64_t g_coef[COEF_CAP];
static uint64_t g_voice_coef[COEF_CAP];
static uint64_t g_scene_coef[COEF_CAP];
static int g_ncoef;
static int g_nvoice_coef, g_nscene_coef;
static int g_dirty;   // a voice acquired or a table noted since: music_voice_changed looks again

static uint64_t coef_hash(const uint8_t *k) {
    uint64_t h = 0xcbf29ce484222325ull;   // FNV-1a
    for (int i = 0; i < 32; i++) h = (h ^ k[i]) * 0x100000001b3ull;
    return h | 1;                         // 0 marks a free slot
}

static int all_zero(const uint8_t *k) {
    for (int i = 0; i < 32; i++)
        if (k[i]) return 0;
    return 1;
}

static int coef_add_to(uint64_t *tab, int *cnt, const uint8_t *k) {   // g_lock held; 1 when new
    if (all_zero(k)) return 0;            // (a table that names no sound)
    uint64_t h = coef_hash(k);
    for (uint32_t i = 0, at = (uint32_t)h; i < 64; i++, at++) {
        uint64_t *s = &tab[at % COEF_CAP];
        if (*s == h) return 0;
        if (!*s) return *s = h, (*cnt)++, __atomic_store_n(&g_dirty, 1, __ATOMIC_RELAXED), 1;
    }
    return 0;                             // (a full probe run: the table counts as a sound effect)
}

// BFSTM, or the BFSTP prefetch a bank keeps of a stream's start (little endian): the INFO block's channel table; each
// channel's DSP-ADPCM info starts with its coefficients. The prefetch's are the stream's, and the game may start a
// stream's voices from its prefetch before it reads the stream.
static int note_bfstm(const uint8_t *d, size_t n, uint64_t *dst, int *cnt) {
    if (n < 0x40 || (memcmp(d, "FSTM", 4) && memcmp(d, "FSTP", 4)) || rd16(d + 4) != 0xFEFF) return 0;
    uint16_t nsec = rd16(d + 0x10);
    uint32_t info = 0;
    for (uint16_t s = 0; s < nsec && 0x14 + (size_t)(s + 1) * 12 <= n; s++)
        if (rd16(d + 0x14 + s * 12) == 0x4000) info = rd32(d + 0x14 + s * 12 + 4);
    if (!info || (uint64_t)info + 0x20 > n || memcmp(d + info, "INFO", 4)) return 0;
    const uint8_t *body = d + info + 8;
    size_t blen = n - info - 8;
    if (rd16(body) != 0x4100 || rd16(body + 16) != 0x0101) return 0;
    int32_t si = rd32i(body + 4);   // the stream info, whose first byte is the encoding
    if (si <= 0 || (size_t)si >= blen || body[si] != 2) return 0;   // DSP-ADPCM only
    int32_t tab = rd32i(body + 20);   // the channel info table (references relative to it)
    if (tab <= 0 || (size_t)tab + 4 > blen) return 0;
    uint32_t nch = rd32(body + tab);
    int found = 0;
    for (uint32_t c = 0; c < nch && c < 64 && (size_t)tab + 4 + (c + 1) * 8 <= blen; c++) {
        int32_t ci = rd32i(body + tab + 4 + c * 8 + 4);
        if (ci <= 0 || (size_t)tab + ci + 8 > blen) continue;
        const uint8_t *chan = body + tab + ci;
        int32_t a = rd32i(chan + 4);    // its DSP-ADPCM info, relative to the channel info
        if (rd16(chan) != 0x0300 || a <= 0 || (size_t)tab + ci + a + 32 > blen) continue;
        found += coef_add_to(dst, cnt, chan + a);
    }
    return found;
}

// FWAV inside a BARS bank: the INFO section's channel table, as runtime/shrine_sensor.c reads the sensor's.
static int note_fwav(const uint8_t *w, size_t n, uint64_t *dst, int *cnt) {
    if (n < 0x20 || memcmp(w, "FWAV\xFF\xFE", 6)) return 0;
    uint16_t nsec = rd16(w + 0x10);
    uint32_t io = 0, isz = 0;
    for (uint16_t s = 0; s < nsec && 0x14 + (size_t)(s + 1) * 12 <= n; s++)
        if (rd16(w + 0x14 + s * 12) == 0x7000) io = rd32(w + 0x14 + s * 12 + 4), isz = rd32(w + 0x14 + s * 12 + 8);
    if (!io || isz < 0x20 || (uint64_t)io + isz > n) return 0;
    const uint8_t *info = w + io;
    if (memcmp(info, "INFO", 4) || info[8] != 2) return 0;   // DSP-ADPCM only
    uint32_t nch = rd32(info + 0x1C);
    int found = 0;
    for (uint32_t c = 0; c < nch && c < 16 && 0x20 + (uint64_t)(c + 1) * 8 <= isz; c++) {
        int32_t rel = rd32i(info + 0x1C + 4 + c * 8 + 4);
        if (rel < 0 || 0x1C + (size_t)rel + 16 > isz) continue;
        const uint8_t *ci = info + 0x1C + rel;
        int32_t a = rd32i(ci + 12);
        if (a <= 0 || 0x1C + (size_t)rel + (size_t)a + 32 > isz) continue;
        found += coef_add_to(dst, cnt, ci + a);
    }
    return found;
}

static int note_bars(const uint8_t *d, size_t n, uint64_t *dst, int *cnt) {
    if (n < 16 || memcmp(d, "BARS", 4) || memcmp(d + 8, "\xFF\xFE", 2)) return 0;
    uint32_t cnt_waves = rd32(d + 12);
    if (16 + (uint64_t)cnt_waves * 12 > n) return 0;
    int found = 0;
    for (uint32_t i = 0; i < cnt_waves; i++) {
        uint32_t wave = rd32(d + 20 + cnt_waves * 4 + i * 8);
        if (wave == 0xFFFFFFFFu || wave >= n) continue;
        found += !memcmp(d + wave, "FSTP", 4) ? note_bfstm(d + wave, n - wave, dst, cnt) : note_fwav(d + wave, n - wave, dst, cnt);
    }
    return found;
}

int music_note_file(const char *path, const uint8_t *data, size_t size) {
    if (!path || !data) return 0;
    bool is_voice = voice_path(path), is_scene = scene_path(path);
    uint64_t *dst = is_voice ? g_voice_coef : is_scene ? g_scene_coef : g_coef;
    int *cnt = is_voice ? &g_nvoice_coef : is_scene ? &g_nscene_coef : &g_ncoef;
    size_t pl = strlen(path);
    pthread_mutex_lock(&g_lock);
    int found = pl > 6 && !strcasecmp(path + pl - 6, ".bfstm") ? note_bfstm(data, size, dst, cnt) : note_bars(data, size, dst, cnt);
    int total = *cnt;
    pthread_mutex_unlock(&g_lock);
    static int logged;
    if (found && logged++ < 4)
        LOG("[music] %s: %d channel(s) noted as %s (%d in all)\n", path, found, is_voice ? "voice" : is_scene ? "cutscene" : "music", total);
    return found;
}

static float volume_gain(int volume_pct) {
    if (volume_pct >= 100) return 1.0f;
    if (volume_pct <= 0) return 0.0f;
    return powf(volume_pct / 100.0f, 1.5f);   // (perceptual, as the sensor's: 50 % sounds about half as loud)
}

float music_gain(int volume_pct) {
    if (tilinkbeats_music_gain() == 0.0f) return 0.0f;   // (a Tilink Beats station plays: the game's music gives way)
    return volume_gain(volume_pct);
}

// ------------------------------------------------------------------ music, voice, and SFX voices
// Every ADPCM voice the game acquires is kept with its coefficient table's hash: a stream's voices can be acquired from
// its prefetch before the stream file is read, so a table noted later still turns its voices into what they are (0 = sfx).
enum { VOICE_SFX = 0, VOICE_MUSIC = 1, VOICE_VOICE = 2, VOICE_SCENE = 3 };
#define VOICE_CAP 1024
typedef struct {
    uint64_t voice, hash;
    float asked;     // the volume the game set (1 until it sets one: nn::audio's start value)
    float applied;   // the gain the voice's volume carries now (1: as the game set it)
    uint8_t kind;    // VOICE_*
    uint32_t played; // dualsense_speaker_on_voice's answer: a DualSense plays it too
} Voice;
static Voice g_voice[VOICE_CAP];
static int g_nvoice;
static float g_seen_music = 1.0f, g_seen_voice = 1.0f, g_seen_sfx = 1.0f;   // the gains music_voice_changed last applied
static uint32_t g_seen_duck_epoch;

static int voice_index(uint64_t voice) {   // g_lock held
    for (int i = 0; i < g_nvoice; i++)
        if (g_voice[i].voice == voice) return i;
    return -1;
}

static bool hash_known_in(const uint64_t *tab, uint64_t h) {   // g_lock held
    for (uint32_t i = 0, at = (uint32_t)h; i < 64; i++, at++) {
        uint64_t s = tab[at % COEF_CAP];
        if (s == h) return true;
        if (!s) return false;
    }
    return false;
}

static uint8_t classify_hash(uint64_t h) {   // g_lock held
    if (hash_known_in(g_coef, h)) return VOICE_MUSIC;
    if (hash_known_in(g_voice_coef, h)) return VOICE_VOICE;
    if (hash_known_in(g_scene_coef, h)) return VOICE_SCENE;
    return VOICE_SFX;
}

static float kind_gain(uint8_t kind) {
    if (kind == VOICE_MUSIC) return music_gain(g_settings.music_volume);
    if (kind == VOICE_VOICE) return volume_gain(g_settings.voice_volume);
    return kind == VOICE_SCENE ? 1.0f : volume_gain(g_settings.sfx_volume);
}

void music_voice_set(uint64_t voice, const int16_t *coefs) {
    if (coefs) tilinkbeats_voice(coefs);   // (the Master Cycle Zero's vanishing sound: runtime/tilinkbeats_cycle.c)
    const uint32_t played = coefs ? dualsense_speaker_on_voice(coefs) : 0;
    pthread_mutex_lock(&g_lock);
    int i = voice_index(voice);
    if (!coefs || all_zero((const uint8_t *)coefs)) {   // not ADPCM: a slot reused by another kind of voice
        if (i >= 0) g_voice[i] = g_voice[--g_nvoice];
    } else {
        if (i < 0 && g_nvoice < VOICE_CAP) i = g_nvoice++;
        if (i >= 0) {
            uint64_t h = coef_hash((const uint8_t *)coefs);
            uint8_t k = classify_hash(h);
            g_voice[i] = (Voice){voice, h, 1.0f, 1.0f, k, played};
            __atomic_store_n(&g_dirty, 1, __ATOMIC_RELAXED);   // its start volume may need the gain
            static int logged;
            if (k == VOICE_MUSIC && logged++ < 16)
                LOG("[music] voice %llx acquired as music (%d ADPCM voices tracked)\n", (unsigned long long)voice, g_nvoice);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void music_voice_drop(uint64_t voice) {
    pthread_mutex_lock(&g_lock);
    int i = voice_index(voice);
    if (i >= 0) g_voice[i] = g_voice[--g_nvoice];
    pthread_mutex_unlock(&g_lock);
}

int music_voice_volume(uint64_t voice, float asked, float *out) {
    pthread_mutex_lock(&g_lock);
    int i = voice_index(voice), hit = 0;
    if (i >= 0) {
        Voice *v = &g_voice[i];
        if (v->kind == VOICE_SFX) v->kind = classify_hash(v->hash);
        v->asked = asked;   // (recorded so sliders rescaling later know the game's level)
        float g = kind_gain(v->kind) * dualsense_speaker_duck_gain(v->hash, v->played);
        v->applied = g;
        if (v->kind != VOICE_SFX || g != 1.0f) {
            *out = asked * g;
            hit = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return hit;
}

int music_voice_changed(uint64_t *voice, float *vol, int max) {
    float gm = music_gain(g_settings.music_volume);
    float gv = volume_gain(g_settings.voice_volume);
    float gs = volume_gain(g_settings.sfx_volume);
    uint32_t spk_epoch = dualsense_speaker_duck_epoch();
    // (read without the lock: a change is seen at a later update at worst)
    if (gm == g_seen_music && gv == g_seen_voice && gs == g_seen_sfx && spk_epoch == g_seen_duck_epoch &&
        !__atomic_load_n(&g_dirty, __ATOMIC_RELAXED))
        return 0;
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_dirty, 0, __ATOMIC_RELAXED);
    int n = 0;
    for (int i = 0; i < g_nvoice; i++) {
        Voice *v = &g_voice[i];
        if (v->kind == VOICE_SFX) v->kind = classify_hash(v->hash);
        float base = v->kind == VOICE_MUSIC ? gm : v->kind == VOICE_VOICE ? gv : v->kind == VOICE_SCENE ? 1.0f : gs;
        float g = base * dualsense_speaker_duck_gain(v->hash, v->played);
        if (v->applied == g) continue;
        if (n == max) {   // the rest at the next update
            __atomic_store_n(&g_dirty, 1, __ATOMIC_RELAXED);
            break;
        }
        voice[n] = v->voice, vol[n++] = v->asked * g, v->applied = g;
    }
    int changed = gm != g_seen_music || gv != g_seen_voice || gs != g_seen_sfx;
    g_seen_music = gm, g_seen_voice = gv, g_seen_sfx = gs, g_seen_duck_epoch = spk_epoch;
    pthread_mutex_unlock(&g_lock);
    if (changed) LOG("[audio] volume m=%d%% v=%d%% sfx=%d%%: %d voice(s) updated\n",
                     g_settings.music_volume, g_settings.voice_volume, g_settings.sfx_volume, n);
    return n;
}

// Voices are guest pointers: forgotten at a reboot (the noted coefficient tables describe files and stay).
RT_ON_RESET(music_voices_reset) {
    pthread_mutex_lock(&g_lock);
    g_nvoice = 0;
    g_seen_music = g_seen_voice = g_seen_sfx = 1.0f, g_seen_duck_epoch = 0, g_dirty = 0;
    pthread_mutex_unlock(&g_lock);
}
