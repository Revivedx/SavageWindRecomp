// Controls > DualSense speaker (settings.h dualsense_speaker_mode): handheld cues (Sheikah Slate, Sensor, Korok,
// Champion ready) and tactile layers (bow release twang, raindrops, weapon/shield/paraglider) on a wired DualSense's
// built-in speaker. Shares the controller's four-channel 48 kHz USB audio stream with dualsense_haptics.c (Ch 1-2
// speaker, Ch 3-4 VCM haptics), and merges HID audio routing into vibration.c's 47-byte DualSense output reports.
//
// Off by default: while dualsense_speaker_mode == DS_SPEAKER_OFF, no .bars banks are opened or decoded, no audio
// routing bytes are sent, main-speaker ducking returns 1.0 immediately, and feed() does no speaker work.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "../achievements.h"
#include "../dualsense_speaker.h"
#include "../framepace.h"
#include "../game_place.h"
#include "../game_sites.h"
#include "../gamefs.h"
#include "../hle.h"
#include "../kernel.h"
#include "../paths.h"
#include "../rt.h"
#include "../services/archive.h"
#include "../settings.h"
#include "../shrine_sensor.h"
#include "../vibration.h"

#if defined(_WIN32) && !defined(DS_SPEAKER_TEST)
#define COBJMACROS
#include <windows.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#endif

#define TAU 6.283185307179586f

// ------------------------------------------------------------------ curated cues
enum {
    CUE_SHEIK_SENSOR = 0,
    CUE_SLATE_OPEN,
    CUE_SLATE_CLOSE,
    CUE_CAMERA_SHUTTER,
    CUE_CAMERA_DETECT,
    CUE_DIVINE_CHARGED,
    CUE_KAGO_READY,
    CUE_KOROK_SOLVE,
    CUE_KOROK_APPEAR,
    CUE_HEART_ALERT_L,
    CUE_HEART_ALERT_S,
    CUE_LOCKON,
    CUE_REMOTE_BOMB,
    CUE_ICE_FREEZE,
    CUE_ICE_SHATTER,
    CUE_BOW_RELEASE,
    CUE_BOW_EMPTY,
    CUE_WEAPON_BROKEN,
    CUE_SHIELD_BROKEN,
    CUE_SHIELD_GUARD,
    CUE_PARASHAWL,
    CUE_COUNT,
    CUE_SYNTH_BOW = -1,
};

typedef struct {
    const char *pattern;
    bool prefix;
    uint8_t duck_kind;
    float gain;
    uint64_t cooldown_ns;
} CueDef;

static const CueDef k_cue_defs[CUE_COUNT] = {
    [CUE_SHEIK_SENSOR]   = {"Sys_Item_SheikSensor", false, DS_DUCK_SENSOR,   0.65f,  70000000ull},
    [CUE_SLATE_OPEN]     = {"SheikerStoneOpen_04_light", false, DS_DUCK_DIEGETIC, 0.70f,  80000000ull},
    [CUE_SLATE_CLOSE]    = {"SheikerStoneClose_04", false, DS_DUCK_DIEGETIC, 0.70f,  80000000ull},
    [CUE_CAMERA_SHUTTER] = {"Sys_Camera_Shutter", false, DS_DUCK_DIEGETIC, 0.72f,  80000000ull},
    [CUE_CAMERA_DETECT]  = {"Sys_Camera_Detect", false, DS_DUCK_DIEGETIC, 0.68f,  80000000ull},
    [CUE_DIVINE_CHARGED] = {"Sys_DivineProtection_Charged", false, DS_DUCK_DIEGETIC, 0.72f, 120000000ull},
    [CUE_KAGO_READY]     = {"Pl_Kago_Ready", false, DS_DUCK_DIEGETIC, 0.72f, 120000000ull},
    [CUE_KOROK_SOLVE]    = {"FindKorog_Solve", false, DS_DUCK_DIEGETIC, 0.72f, 120000000ull},
    [CUE_KOROK_APPEAR]   = {"NV_Korogu_Man_Young_Normal00_HiddenKorok_Appear00", false, DS_DUCK_DIEGETIC, 0.72f, 150000000ull},
    [CUE_HEART_ALERT_L]  = {"Sys_HeartAlert_L", false, DS_DUCK_DIEGETIC, 0.65f, 160000000ull},
    [CUE_HEART_ALERT_S]  = {"Sys_HeartAlert_S", false, DS_DUCK_DIEGETIC, 0.65f, 160000000ull},
    [CUE_LOCKON]         = {"Sys_MainScreen_Lockon", false, DS_DUCK_DIEGETIC, 0.62f,  60000000ull},
    [CUE_REMOTE_BOMB]    = {"RemoteBomb", false, DS_DUCK_DIEGETIC, 0.65f,  80000000ull},
    // (not Sys_Item_IceMaker_Making: the game repeats it all the time Cryonis is aimed at water, #1676)
    [CUE_ICE_FREEZE]     = {"IceMakerBlock_TouchMaking", false, DS_DUCK_DIEGETIC, 0.68f, 100000000ull},
    [CUE_ICE_SHATTER]    = {"IceMakerBlock_Crush", false, DS_DUCK_DIEGETIC, 0.68f, 100000000ull},
    [CUE_BOW_RELEASE]    = {"Bow_Release", true,  DS_DUCK_NONE,     0.62f, 120000000ull},
    [CUE_BOW_EMPTY]      = {"SE_BW_SHOT_EMPTY", false, DS_DUCK_NONE,     0.60f, 120000000ull},
    [CUE_WEAPON_BROKEN]  = {"Weapon_Broken", false, DS_DUCK_NONE,     0.68f, 100000000ull},
    [CUE_SHIELD_BROKEN]  = {"Pl_KagoShield_Broken00", false, DS_DUCK_NONE,     0.68f, 100000000ull},
    [CUE_SHIELD_GUARD]   = {"SE_SH_GIRD_UP", false, DS_DUCK_NONE,     0.60f,  80000000ull},
    [CUE_PARASHAWL]      = {"Pl_Parashawl_Equip", true,  DS_DUCK_NONE,     0.55f, 120000000ull},
};

typedef struct {
    atomic_bool pcm_ready;  // release-published after pcm and pcm_len are written once
    float *pcm;             // 48 kHz mono normalized float samples (immutable once pcm_ready)
    uint32_t pcm_len;
    atomic_uint_fast64_t last_play_ns;
} CueData;

static CueData g_cues[CUE_COUNT];

// Open-addressed table mapping 32-byte DSP-ADPCM coefficient FNV-1a hash -> cue id and ducking class.
// Same hash as runtime/music_volume.c so music_voice_volume can look up directly by Voice.hash.
#define DS_COEF_CAP 512
typedef struct {
    atomic_uint_fast64_t hash;  // 0 = empty; FNV-1a | 1 (release-written after cue_id & duck_kind)
    uint8_t cue_id;
    uint8_t duck_kind;
} DsCoefEntry;
static DsCoefEntry g_coef_tab[DS_COEF_CAP];

static uint64_t ds_coef_hash(const uint8_t *k) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 32; i++) h = (h ^ k[i]) * 0x100000001b3ull;
    return h | 1;
}

static bool ds_all_zero32(const uint8_t *k) {
    for (int i = 0; i < 32; i++)
        if (k[i]) return false;
    return true;
}

static void coef_tab_insert(const uint8_t coef_bytes[32], int cue_id) {
    if (ds_all_zero32(coef_bytes) || cue_id < 0 || cue_id >= CUE_COUNT) return;
    uint64_t h = ds_coef_hash(coef_bytes);
    for (uint32_t i = 0, at = (uint32_t)h; i < 64; i++, at++) {
        DsCoefEntry *e = &g_coef_tab[at % DS_COEF_CAP];
        uint64_t cur = atomic_load_explicit(&e->hash, memory_order_relaxed);
        if (cur == h) return;
        if (!cur) {
            e->cue_id = (uint8_t)cue_id;
            e->duck_kind = k_cue_defs[cue_id].duck_kind;
            atomic_store_explicit(&e->hash, h, memory_order_release);
            return;
        }
    }
}

static int coef_tab_lookup(uint64_t h, uint8_t *duck_kind) {
    if (!h) return -1;
    for (uint32_t i = 0, at = (uint32_t)h; i < 64; i++, at++) {
        DsCoefEntry *e = &g_coef_tab[at % DS_COEF_CAP];
        uint64_t cur = atomic_load_explicit(&e->hash, memory_order_acquire);
        if (cur == h) {
            if (duck_kind) *duck_kind = e->duck_kind;
            return (int)e->cue_id;
        }
        if (!cur) return -1;
    }
    return -1;
}

// ------------------------------------------------------------------ cross-thread state
static atomic_bool g_want_stream;     // wired DualSense + speaker mode != Off + not headset-blocked
static atomic_bool g_stream_ready;    // dualsense_haptics.c has the 4-ch USB stream open for speaker
static atomic_bool g_focused;         // window / pad focused
static atomic_bool g_headset_blocked; // default playback device is the DualSense itself (3.5 mm headphones)
static atomic_bool g_scene_blocked;   // pause, menu, loading, cutscene, pre-rendered movie, or dialogue active
static atomic_bool g_speaker_active;  // want_stream && stream_ready && focused && !headset_blocked
static atomic_int g_active_mode;      // cached g_settings.dualsense_speaker_mode while active
static atomic_int g_active_vol = DS_SPEAKER_VOL_DEFAULT;
static atomic_int g_active_main = DS_SPEAKER_MAIN_MODE;  // cached g_settings.dualsense_speaker_main
static atomic_uint g_play_run = 1;    // a new number each time the controller starts to play cues: what it played before is over
static atomic_int g_rain_level;       // 0 = off, 1 = light rain, 2 = heavy / thunder rain
static atomic_uint g_duck_epoch;      // bumped with release semantics whenever ducking state changes

// Lock-free trigger pool (MPSC: voice / main threads -> audio callback thread)
#define DS_TRIGGER_RING 32
typedef struct {
    atomic_int state;  // 0 = free, 1 = writing, 2 = ready
    int cue_id;        // 0..CUE_COUNT-1 or CUE_SYNTH_BOW
    float gain;
} DsTriggerMsg;

static DsTriggerMsg g_trig_ring[DS_TRIGGER_RING];
static atomic_uint g_trig_hint;

static bool trigger_push(int cue_id, float gain) {  // false: the controller won't play it
    if (gain <= 0.0f) return false;
    uint32_t start = atomic_fetch_add_explicit(&g_trig_hint, 1, memory_order_relaxed);
    for (uint32_t i = 0; i < DS_TRIGGER_RING; i++) {
        DsTriggerMsg *m = &g_trig_ring[(start + i) & (DS_TRIGGER_RING - 1)];
        if (atomic_load_explicit(&m->state, memory_order_relaxed) != 0) continue;
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(&m->state, &expected, 1,
                                                    memory_order_acquire, memory_order_relaxed)) {
            m->cue_id = cue_id;
            m->gain = gain;
            atomic_store_explicit(&m->state, 2, memory_order_release);
            return true;
        }
    }
    return false;  // Pool saturated in an extreme burst: drop rather than block.
}

static bool trigger_cue_cooldown(int cue_id, uint64_t now) {
    if (cue_id < 0 || cue_id >= CUE_COUNT) return true;
    uint64_t prev = atomic_load_explicit(&g_cues[cue_id].last_play_ns, memory_order_relaxed);
    if (ds_within_ns(now, prev, k_cue_defs[cue_id].cooldown_ns)) return false;
    atomic_store_explicit(&g_cues[cue_id].last_play_ns, now ? now : 1, memory_order_relaxed);
    return true;
}

static void refresh_active_state(void) {
    int mode = g_settings.dualsense_speaker_mode;
    if (mode < DS_SPEAKER_OFF || mode >= DS_SPEAKER_COUNT) mode = DS_SPEAKER_OFF;
    bool want = atomic_load_explicit(&g_want_stream, memory_order_relaxed);
    bool ready = atomic_load_explicit(&g_stream_ready, memory_order_relaxed);
    bool foc = atomic_load_explicit(&g_focused, memory_order_relaxed);
    bool hs = atomic_load_explicit(&g_headset_blocked, memory_order_relaxed);
    bool blocked = atomic_load_explicit(&g_scene_blocked, memory_order_relaxed);
    bool active = mode != DS_SPEAKER_OFF && want && ready && foc && !hs;
    int duck_mode = (active && !blocked) ? mode : DS_SPEAKER_OFF;

    bool prev_active = atomic_exchange_explicit(&g_speaker_active, active, memory_order_acq_rel);
    int prev_mode = atomic_exchange_explicit(&g_active_mode, duck_mode, memory_order_acq_rel);
    int main_pct = g_settings.dualsense_speaker_main;
    int prev_main = atomic_exchange_explicit(&g_active_main, main_pct, memory_order_acq_rel);
    if (prev_mode == DS_SPEAKER_OFF && duck_mode != DS_SPEAKER_OFF) {
        unsigned run = atomic_load_explicit(&g_play_run, memory_order_relaxed) + 1;
        atomic_store_explicit(&g_play_run, run ? run : 1, memory_order_release);
    }
    if (prev_active != active || prev_mode != duck_mode || prev_main != main_pct) {
        atomic_fetch_add_explicit(&g_duck_epoch, 1, memory_order_release);
    }
    if (!active || blocked) atomic_store_explicit(&g_rain_level, 0, memory_order_relaxed);
}

// ------------------------------------------------------------------ lazy RomFS .bars pre-decoder
static pthread_mutex_t g_loader_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_loader_thread;
static bool g_loader_running;
static bool g_loader_started;
static atomic_bool g_loader_done;
static atomic_bool g_loader_cancel;

static uint32_t bars_rd32(const uint8_t *p, bool be) {
    return be ? ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3])
              : ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
}
static uint16_t bars_rd16(const uint8_t *p, bool be) {
    return (uint16_t)(be ? (p[0] << 8 | p[1]) : (p[0] | p[1] << 8));
}
static bool bars_big(const uint8_t *bom) { return bom[0] == 0xFE && bom[1] == 0xFF; }
static bool bars_fits(size_t n, size_t off, size_t len) { return off <= n && len <= n - off; }

static int match_cue_name(const char *name) {
    for (int i = 0; i < CUE_COUNT; i++) {
        const char *pat = k_cue_defs[i].pattern;
        if (k_cue_defs[i].prefix) {
            if (!strncmp(name, pat, strlen(pat))) return i;
        } else {
            if (!strcmp(name, pat)) return i;
        }
    }
    return -1;
}

static bool all_exact_cues_loaded(void) {
    for (int i = 0; i < CUE_COUNT; i++)
        if (!atomic_load_explicit(&g_cues[i].pcm_ready, memory_order_relaxed)) return false;
    return true;
}

static void note_fwav_coefs(const uint8_t *b, size_t n, size_t o, int cue_id) {
    if (!bars_fits(n, o, 0x14) || memcmp(b + o, "FWAV", 4)) return;
    bool be = bars_big(b + o + 4);
    size_t info = 0, info_sz = 0;
    for (unsigned i = 0, nsec = bars_rd16(b + o + 0x10, be); i < nsec && i < 8; i++) {
        size_t r = o + 0x14 + (size_t)i * 12;
        if (!bars_fits(n, r, 12)) return;
        if (bars_rd16(b + r, be) == 0x7000) {
            info = o + bars_rd32(b + r + 4, be);
            info_sz = bars_rd32(b + r + 8, be);
        }
    }
    if (!info || info_sz < 0x20 || !bars_fits(n, info, info_sz) || memcmp(b + info, "INFO", 4) || b[info + 8] != 2)
        return;  // DSP-ADPCM only
    uint32_t nch = bars_rd32(b + info + 0x1C, be);
    for (uint32_t ch = 0; ch < nch && ch < 16 && 0x20 + (size_t)(ch + 1) * 8 <= info_sz; ch++) {
        uint32_t rel = bars_rd32(b + info + 0x20 + (size_t)ch * 8 + 4, be);
        if (0x1C + (size_t)rel + 16 > info_sz) continue;
        const uint8_t *ci = b + info + 0x1C + rel;
        uint32_t a = bars_rd32(ci + 12, be);
        if (!a || 0x1C + (size_t)rel + (size_t)a + 32 > info_sz) continue;
        if (!be) {
            coef_tab_insert(ci + a, cue_id);
        } else {
            uint8_t le_coefs[32];
            for (int k = 0; k < 16; k++) {
                uint16_t v = bars_rd16(ci + a + (size_t)k * 2, true);
                le_coefs[k * 2] = (uint8_t)(v & 0xFF);
                le_coefs[k * 2 + 1] = (uint8_t)(v >> 8);
            }
            coef_tab_insert(le_coefs, cue_id);
        }
    }
}

static void decode_and_store_cue(const uint8_t *bars, size_t n, const char *exact_name, int cue_id) {
    if (atomic_load_explicit(&g_cues[cue_id].pcm_ready, memory_order_relaxed)) return;
    int rate = 0;
    size_t count = 0;
    int16_t *pcm16 = ach_bars_sound(bars, n, exact_name, &rate, &count);
    if (!pcm16 || rate <= 0 || count == 0) {
        free(pcm16);
        return;
    }
    // Resample mono PCM to 48 kHz float (capped at 4 seconds so unexpected banks never waste RAM).
    double ratio = (double)DS_SPEAKER_RATE / (double)rate;
    size_t out_n = (size_t)llround((double)count * ratio);
    if (out_n == 0) out_n = 1;
    if (out_n > (size_t)(DS_SPEAKER_RATE * 4)) out_n = (size_t)(DS_SPEAKER_RATE * 4);
    float *out = malloc(out_n * sizeof *out);
    if (!out) {
        free(pcm16);
        return;
    }
    double inv = (double)rate / (double)DS_SPEAKER_RATE;
    float pk = 0.0f;
    for (size_t i = 0; i < out_n; i++) {
        double src = (double)i * inv;
        size_t i0 = (size_t)src;
        if (i0 >= count) i0 = count - 1;
        size_t i1 = i0 + 1 < count ? i0 + 1 : i0;
        float frac = (float)(src - (double)i0);
        float s0 = (float)pcm16[i0] * (1.0f / 32768.0f);
        float s1 = (float)pcm16[i1] * (1.0f / 32768.0f);
        float v = s0 + (s1 - s0) * frac;
        out[i] = v;
        if (fabsf(v) > pk) pk = fabsf(v);
    }
    if (pk > 0.65f) {
        float scale = 0.65f / pk;
        for (size_t i = 0; i < out_n; i++) out[i] *= scale;
    }
    free(pcm16);
    g_cues[cue_id].pcm = out;
    g_cues[cue_id].pcm_len = (uint32_t)out_n;
    atomic_store_explicit(&g_cues[cue_id].pcm_ready, true, memory_order_release);
}

static int parse_bars_buffer(const uint8_t *b, size_t n) {
    if (!b || !bars_fits(n, 0, 0x10) || memcmp(b, "BARS", 4)) return 0;
    bool be = bars_big(b + 8);
    uint32_t entries = bars_rd32(b + 0xC, be);
    size_t pairs = 0x10 + (size_t)entries * 4;
    if (entries == 0 || entries > 4096 || !bars_fits(n, pairs, (size_t)entries * 8)) return 0;
    int matched = 0;
    for (uint32_t i = 0; i < entries; i++) {
        size_t amta = bars_rd32(b + pairs + (size_t)i * 8, be);
        size_t audio = bars_rd32(b + pairs + (size_t)i * 8 + 4, be);
        if (!bars_fits(n, amta, 0x1C) || memcmp(b + amta, "AMTA", 4)) continue;
        bool abe = bars_big(b + amta + 4);
        size_t strg = amta + bars_rd32(b + amta + 0x18, abe);
        if (!bars_fits(n, strg, 8) || memcmp(b + strg, "STRG", 4)) continue;
        size_t len = bars_rd32(b + strg + 4, abe);
        if (!bars_fits(n, strg + 8, len) || len == 0 || len >= 256) continue;
        char name[256];
        size_t copy_n = strnlen((const char *)(b + strg + 8), len);
        memcpy(name, b + strg + 8, copy_n);
        name[copy_n] = '\0';
        int cue_id = match_cue_name(name);
        if (cue_id < 0) continue;
        matched++;
        if (audio != 0xFFFFFFFFu && audio < n) {
            note_fwav_coefs(b, n, audio, cue_id);
            decode_and_store_cue(b, n, name, cue_id);
        }
    }
    return matched;
}

// Fast metadata-only probe: reads only the BARS header + AMTA table before loading the full audio payload.
static bool bars_file_has_match(const char *path) {
    GfFile *f = gf_open(path);
    if (!f) return false;
    uint64_t fsz = gf_size(f);
    uint8_t hdr[16];
    if (fsz < 0x40 || fsz > (64u << 20) || gf_pread(f, hdr, 16, 0) != 16 || memcmp(hdr, "BARS", 4)) {
        gf_close(f);
        return false;
    }
    bool be = bars_big(hdr + 8);
    uint32_t entries = bars_rd32(hdr + 0xC, be);
    size_t pairs = 0x10 + (size_t)entries * 4;
    if (entries == 0 || entries > 4096 || pairs + (size_t)entries * 8 > fsz) {
        gf_close(f);
        return false;
    }
    uint8_t *ptab = malloc((size_t)entries * 8);
    if (!ptab) {
        gf_close(f);
        return false;
    }
    if (gf_pread(f, ptab, (uint64_t)entries * 8, pairs) != (int64_t)(entries * 8)) {
        free(ptab);
        gf_close(f);
        return false;
    }
    size_t meta_lo = (size_t)fsz, meta_hi = 0;
    for (uint32_t i = 0; i < entries; i++) {
        size_t amta = bars_rd32(ptab + (size_t)i * 8, be);
        if (amta >= fsz) continue;
        if (amta < meta_lo) meta_lo = amta;
        if (amta > meta_hi) meta_hi = amta;
    }
    size_t read_end = meta_hi + 4096;
    if (read_end > (size_t)fsz) read_end = (size_t)fsz;
    bool hit = false;
    if (meta_lo < read_end && read_end - meta_lo <= (2u << 20)) {
        size_t msz = read_end - meta_lo;
        uint8_t *mbuf = malloc(msz);
        if (mbuf && gf_pread(f, mbuf, msz, meta_lo) == (int64_t)msz) {
            for (uint32_t i = 0; i < entries && !hit; i++) {
                size_t amta = bars_rd32(ptab + (size_t)i * 8, be);
                if (amta < meta_lo || amta - meta_lo + 0x1C > msz) continue;
                const uint8_t *a = mbuf + (amta - meta_lo);
                if (memcmp(a, "AMTA", 4)) continue;
                bool abe = bars_big(a + 4);
                size_t strg_rel = bars_rd32(a + 0x18, abe);
                if (amta - meta_lo + strg_rel + 8 > msz) continue;
                const uint8_t *s = a + strg_rel;
                if (memcmp(s, "STRG", 4)) continue;
                size_t slen = bars_rd32(s + 4, abe);
                if (amta - meta_lo + strg_rel + 8 + slen > msz || slen == 0 || slen >= 256) continue;
                char name[256];
                size_t copy_n = strnlen((const char *)(s + 8), slen);
                memcpy(name, s + 8, copy_n);
                name[copy_n] = '\0';
                if (match_cue_name(name) >= 0) hit = true;
            }
        }
        free(mbuf);
    }
    free(ptab);
    gf_close(f);
    return hit;
}

static int load_bars_path(const char *path) {
    if (atomic_load_explicit(&g_loader_cancel, memory_order_relaxed)) return 0;
    if (!bars_file_has_match(path)) return 0;
    size_t sz = 0;
    uint8_t *buf = gf_load(path, 64u << 20, &sz);
    if (!buf) return 0;
    int n = parse_bars_buffer(buf, sz);
    free(buf);
    return n;
}

// One bank of a pack, without reading the rest of the pack (TitleBG.pack: 140 MB)
static int load_pack_bars(const char *path, const char *name) {
    GfFile *f = gf_open(path);
    if (!f) return 0;
    uint64_t fsz = gf_size(f);
    uint8_t head[0x20], *index = NULL, *bars = NULL;
    uint32_t data = 0;
    int hits = 0;
    if (gf_pread(f, head, sizeof head, 0) == (int64_t)sizeof head && !memcmp(head, "SARC", 4) && !bars_big(head + 6)) data = bars_rd32(head + 0xC, false);
    if (data > sizeof head && data <= (4u << 20) && data <= fsz && (index = malloc(data)) && gf_pread(f, index, data, 0) == (int64_t)data) {
        int count = sarc_count(index, data);
        for (int i = 0; i < count; i++) {
            const uint8_t *node = index + 0x20 + (size_t)i * 16;
            uint32_t attr = bars_rd32(node + 4, false), start = bars_rd32(node + 8, false), end = bars_rd32(node + 12, false);
            size_t at = 0x20 + (size_t)count * 16 + 8 + (size_t)(attr & 0xFFFFFF) * 4;
            if (!(attr >> 24) || at >= data || strncmp((const char *)index + at, name, data - at)) continue;
            size_t size = end > start ? end - start : 0;
            if (size && size <= (64u << 20) && data + (uint64_t)end <= fsz && (bars = malloc(size)) &&
                gf_pread(f, bars, size, data + (uint64_t)start) == (int64_t)size)
                hits = parse_bars_buffer(bars, size);
            break;
        }
    }
    free(bars);
    free(index);
    gf_close(f);
    return hits;
}

typedef struct {
    const char *dir;
    int hits;
} ScanDirCtx;

static bool scan_bars_entry(void *ctx, const char *name, bool is_dir, uint64_t size) {
    ScanDirCtx *sc = ctx;
    if (atomic_load_explicit(&g_loader_cancel, memory_order_relaxed)) return false;
    if (is_dir || size < 0x40 || size > (64u << 20)) return true;
    size_t nl = strlen(name);
    if (nl <= 5 || strcasecmp(name + nl - 5, ".bars")) return true;
    // Skip music banks (*Bgm*.bars): none of our handheld/tactile cues live in BGM banks.
    if (strstr(name, "Bgm") || strstr(name, "BGM")) return true;
    char full[1400];
    if ((size_t)snprintf(full, sizeof full, "%s/%s", sc->dir, name) >= sizeof full) return true;
    sc->hits += load_bars_path(full);
    return !all_exact_cues_loaded();
}

static void *cue_loader_main(void *arg) {
    (void)arg;
    static const char *const priority[] = {
        "romfs/Sound/Resource/M_UI.bars",
        "romfs/Sound/Resource/M_SceneStatic.bars",
        "romfs/Sound/Resource/GameROMPlayer.bars",
        "romfs/Voice/Common/NV_Korogu_Man_Young_Normal00.bars",
    };
    int hits = 0;
    char path[1200];
    for (size_t i = 0; i < sizeof priority / sizeof *priority; i++) {
        if (atomic_load_explicit(&g_loader_cancel, memory_order_relaxed)) break;
        if (rt_game_path(priority[i], path, sizeof path)) hits += load_bars_path(path);
    }
    // Fallback for Pack/Bootup.pack -> Sound/Resource/M_UI.bars when loose M_UI.bars is absent.
    if (!atomic_load_explicit(&g_loader_cancel, memory_order_relaxed) &&
        !atomic_load_explicit(&g_cues[CUE_SHEIK_SENSOR].pcm_ready, memory_order_relaxed) &&
        rt_game_path("romfs/Pack/Bootup.pack", path, sizeof path)) {
        size_t psz = 0;
        uint8_t *pack = gf_load(path, 64u << 20, &psz);
        if (pack) {
            uint32_t doff = 0, ds = 0, de = 0;
            if (sarc_find(pack, psz, "Sound/Resource/M_UI.bars", &doff, &ds, &de) >= 0 && de > ds &&
                (size_t)doff + de <= psz) {
                hits += parse_bars_buffer(pack + doff + ds, de - ds);
            }
            free(pack);
        }
    }
    if (!atomic_load_explicit(&g_loader_cancel, memory_order_relaxed) && rt_game_path("romfs/Pack/TitleBG.pack", path, sizeof path))
        hits += load_pack_bars(path, "Sound/Resource/Obj_IceMakerBlock.bars");
    // Scan remaining Sound/Resource/*.bars metadata to collect weapon/bow/paraglider/rune cues.
    if (!atomic_load_explicit(&g_loader_cancel, memory_order_relaxed) && !all_exact_cues_loaded() &&
        rt_game_path("romfs/Sound/Resource", path, sizeof path)) {
        ScanDirCtx sc = {path, 0};
        gf_list(path, scan_bars_entry, &sc);
        hits += sc.hits;
    }
    int ready_cues = 0;
    for (int i = 0; i < CUE_COUNT; i++)
        if (atomic_load_explicit(&g_cues[i].pcm_ready, memory_order_relaxed)) ready_cues++;
    if (hits > 0) atomic_fetch_add_explicit(&g_duck_epoch, 1, memory_order_release);
    if (!atomic_load_explicit(&g_loader_cancel, memory_order_relaxed))
        atomic_store_explicit(&g_loader_done, true, memory_order_release);
    LOG("[input] DualSense speaker: %d/%d cues decoded from RomFS (%d bank matches)\n",
        ready_cues, CUE_COUNT, hits);
    return NULL;
}

static void loader_start_once(void) {
    pthread_mutex_lock(&g_loader_lock);
    if (!g_loader_started) {
        atomic_store_explicit(&g_loader_cancel, false, memory_order_relaxed);
        if (pthread_create(&g_loader_thread, NULL, cue_loader_main, NULL) == 0) {
            g_loader_started = true;
            g_loader_running = true;
        }
    }
    pthread_mutex_unlock(&g_loader_lock);
}

static void loader_stop_and_join(void) {
    pthread_mutex_lock(&g_loader_lock);
    bool running = g_loader_running;
    pthread_t th = g_loader_thread;
    if (running) {
        atomic_store_explicit(&g_loader_cancel, true, memory_order_relaxed);
        g_loader_running = false;
    }
    pthread_mutex_unlock(&g_loader_lock);
    if (running) {
        pthread_join(th, NULL);
        pthread_mutex_lock(&g_loader_lock);
        if (!atomic_load_explicit(&g_loader_done, memory_order_acquire)) g_loader_started = false;
        pthread_mutex_unlock(&g_loader_lock);
    }
}

// ------------------------------------------------------------------ bow transition & weather (main / frame thread)
// Link's bow state machine (same 1.9.0 offset as runtime/hle/input.c): 0 IDLE, 1 NOCK, 2 DRAW, 3 SHOT, 4 NOCK_AGAIN.
enum { DS_BOW_IDLE = 0, DS_BOW_NOCK = 1, DS_BOW_DRAW = 2, DS_BOW_SHOT = 3, DS_BOW_NOCK_AGAIN = 4 };
static uint32_t g_bow_prev;

static uint32_t read_bow_state_safe(void) {
    if (g_rt_unwind || !g_site.player_info || !g_game_version || strcmp(g_game_version, "1.9.0")) return DS_BOW_IDLE;
    uint64_t heap_sz = kernel_heap_size();
    if (heap_sz < 0x1f90) return DS_BOW_IDLE;
    uint64_t pinfo = *(const volatile uint64_t *)(uintptr_t)g_site.player_info;
    if ((pinfo & 7) || pinfo < HEAP_BASE || pinfo - HEAP_BASE > heap_sz - 0x68) return DS_BOW_IDLE;
    uint64_t player = *(const volatile uint64_t *)(uintptr_t)(pinfo + 0x60);
    if ((player & 7) || player < HEAP_BASE || player - HEAP_BASE > heap_sz - 0x1f90) return DS_BOW_IDLE;
    uint32_t state = *(const volatile uint32_t *)(uintptr_t)(player + 0x1f8c);
    return state <= DS_BOW_NOCK_AGAIN ? state : DS_BOW_IDLE;
}

static void check_bow_transition(void) {
    uint32_t cur = read_bow_state_safe();
    if (dualsense_speaker_bow_shot(g_bow_prev, cur)) {
        uint64_t now = plat_now_ns();
        if (trigger_cue_cooldown(CUE_BOW_RELEASE, now)) {
            bool have_pcm = atomic_load_explicit(&g_cues[CUE_BOW_RELEASE].pcm_ready, memory_order_acquire);
            trigger_push(have_pcm ? CUE_BOW_RELEASE : CUE_SYNTH_BOW, k_cue_defs[CUE_BOW_RELEASE].gain);
        }
    }
    g_bow_prev = cur;
}

static int win32_default_playback_is_controller(void) {
#if defined(_WIN32) && !defined(DS_SPEAKER_TEST)
    static const GUID k_clsid_enum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
    static const GUID k_iid_enum   = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
    static const PROPERTYKEY k_pkey_friendly = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool uninit = SUCCEEDED(hr);
    int match = -1;
    IMMDeviceEnumerator *en = NULL;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_enum, NULL, CLSCTX_ALL, &k_iid_enum, (void **)&en)) && en) {
        IMMDevice *dev = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eMultimedia, &dev)) && dev) {
            IPropertyStore *ps = NULL;
            if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(IPropertyStore_GetValue(ps, &k_pkey_friendly, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                    char utf8[256] = "";
                    if (WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, utf8, (int)sizeof utf8, NULL, NULL) > 1)
                        match = dualsense_speaker_device_is_controller(utf8) ? 1 : 0;
                }
                PropVariantClear(&pv);
                IPropertyStore_Release(ps);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (uninit) CoUninitialize();
    return match;
#else
    return -1;
#endif
}

void dualsense_speaker_weather_frame(void) {
    if (g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF) return;
    bool active = atomic_load_explicit(&g_speaker_active, memory_order_relaxed);
    if (!active || g_rt_unwind) {
        atomic_store_explicit(&g_rain_level, 0, memory_order_relaxed);
        return;
    }
    extern volatile int g_movie_playing;
    extern bool input_window_focused(void);
    bool movie = __atomic_load_n(&g_movie_playing, __ATOMIC_RELAXED) > 0;
    bool paused = framepace_paused() || framepace_menu_ui() || framepace_title_ui() ||
                  framepace_loading_ui() || movie;
    bool in_event = framepace_in_event();
    bool dialogue = framepace_dialogue_ui();
    bool blocked = paused || in_event || dialogue;
    bool prev_blocked = atomic_exchange_explicit(&g_scene_blocked, blocked, memory_order_acq_rel);
    if (prev_blocked != blocked) refresh_active_state();
    if (blocked || !g_site.world_mgr) {
        atomic_store_explicit(&g_rain_level, 0, memory_order_relaxed);
        return;
    }
    uint64_t heap_sz = kernel_heap_size();
    uint64_t wm = *(const volatile uint64_t *)(uintptr_t)g_site.world_mgr;
    if (!wm || (wm & 7) || heap_sz < 0x7e0 || wm < HEAP_BASE || wm - HEAP_BASE > heap_sz - 0x7e0 ||
        !*(const volatile uint32_t *)(uintptr_t)(wm + 0x5c0)) {
        atomic_store_explicit(&g_rain_level, 0, memory_order_relaxed);
        return;
    }
    uint8_t cur = *(const volatile uint8_t *)(uintptr_t)(wm + 0x7d1);
    bool cutscene_weather = *(const volatile uint8_t *)(uintptr_t)(wm + 0x7d6) != 0;
    int lvl = dualsense_speaker_rain_for_state(cur, active, input_window_focused(),
                                               game_place_interior(), paused,
                                               in_event, cutscene_weather);
    atomic_store_explicit(&g_rain_level, lvl, memory_order_relaxed);
}

// ------------------------------------------------------------------ event-thread sync & headset guard
void dualsense_speaker_sync(SDL_Gamepad *pad, bool focused) {
    int mode = g_settings.dualsense_speaker_mode;
    if (mode == DS_SPEAKER_OFF) {
        if (atomic_load_explicit(&g_want_stream, memory_order_relaxed) ||
            atomic_load_explicit(&g_speaker_active, memory_order_relaxed)) {
            atomic_store_explicit(&g_want_stream, false, memory_order_relaxed);
            atomic_store_explicit(&g_focused, false, memory_order_relaxed);
            g_bow_prev = DS_BOW_IDLE;
            refresh_active_state();
        }
        return;
    }

    bool wired_ps5 = pad && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5 &&
                     SDL_GetGamepadConnectionState(pad) != SDL_JOYSTICK_CONNECTION_WIRELESS;
    atomic_store_explicit(&g_focused, focused, memory_order_relaxed);
    atomic_store_explicit(&g_active_vol, g_settings.dualsense_speaker_volume, memory_order_relaxed);

    // Periodically inspect system default playback device so 3.5 mm headphones routed via DualSense are never muted.
    static uint64_t next_hs_check;
    static int hs_logged = -1;
    static bool audio_init;
    uint64_t now_ms = SDL_GetTicks();
    if (wired_ps5 && (!next_hs_check || now_ms >= next_hs_check)) {
        next_hs_check = now_ms + 2000;
        int win_match = win32_default_playback_is_controller();
        const char *def_name = NULL;
        bool blocked = false;
        if (win_match >= 0) {
            blocked = win_match == 1;
        } else {
            if (!audio_init) audio_init = SDL_InitSubSystem(SDL_INIT_AUDIO);
            def_name = audio_init ? SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) : NULL;
            blocked = dualsense_speaker_device_is_controller(def_name);
        }
        atomic_store_explicit(&g_headset_blocked, blocked, memory_order_relaxed);
        if ((int)blocked != hs_logged) {
            hs_logged = (int)blocked;
            if (blocked)
                LOG("[input] DualSense speaker: paused while default playback device is controller%s%s%s\n",
                    def_name ? " (" : "", def_name ? def_name : "", def_name ? ")" : "");
        }
    } else if (!wired_ps5) {
        next_hs_check = 0;
    }

    bool hs = atomic_load_explicit(&g_headset_blocked, memory_order_relaxed);
    bool want = wired_ps5 && !hs;
    atomic_store_explicit(&g_want_stream, want, memory_order_relaxed);
    refresh_active_state();

    if (want && focused && atomic_load_explicit(&g_speaker_active, memory_order_relaxed)) {
        loader_start_once();
        if (!atomic_load_explicit(&g_scene_blocked, memory_order_relaxed))
            check_bow_transition();
        else
            g_bow_prev = DS_BOW_IDLE;
    } else {
        g_bow_prev = DS_BOW_IDLE;
    }
}

bool dualsense_speaker_want_stream(void) {
    return g_settings.dualsense_speaker_mode != DS_SPEAKER_OFF &&
           atomic_load_explicit(&g_want_stream, memory_order_relaxed);
}

void dualsense_speaker_set_stream_ready(bool ready) {
    atomic_store_explicit(&g_stream_ready, ready, memory_order_relaxed);
    refresh_active_state();
}

bool dualsense_speaker_hid_state(int *vol) {
    bool on = atomic_load_explicit(&g_speaker_active, memory_order_acquire);
    if (vol) *vol = on ? atomic_load_explicit(&g_active_vol, memory_order_relaxed) : 0;
    return on;
}

// ------------------------------------------------------------------ music_volume.c voice & ducking hooks
uint32_t dualsense_speaker_on_voice(const int16_t *coefs) {
    if (g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF ||
        !atomic_load_explicit(&g_speaker_active, memory_order_acquire) ||
        atomic_load_explicit(&g_scene_blocked, memory_order_acquire))
        return 0;
    if (!coefs || ds_all_zero32((const uint8_t *)coefs)) return 0;
    const uint32_t run = atomic_load_explicit(&g_play_run, memory_order_acquire);
    uint64_t h = ds_coef_hash((const uint8_t *)coefs);
    int cue_id = coef_tab_lookup(h, NULL);
    if (cue_id < 0) return 0;

    float gain = k_cue_defs[cue_id].gain;
    if (cue_id == CUE_SHEIK_SENSOR) {
        if (g_settings.shrine_sensor_volume <= 0) return 0;
        gain *= shrine_sensor_gain(g_settings.shrine_sensor_volume);
    }
    uint64_t now = plat_now_ns();
    const bool ready = atomic_load_explicit(&g_cues[cue_id].pcm_ready, memory_order_acquire);
    if (!trigger_cue_cooldown(cue_id, now)) return ready ? run : 0;  // (its other channel: the controller has just begun it)
    if (ready) return trigger_push(cue_id, gain) ? run : 0;
    if (cue_id == CUE_BOW_RELEASE || cue_id == CUE_BOW_EMPTY) trigger_push(CUE_SYNTH_BOW, gain);
    return 0;
}

float dualsense_speaker_duck_gain(uint64_t coef_hash, uint32_t played) {
    int mode = atomic_load_explicit(&g_active_mode, memory_order_acquire);
    if (mode == DS_SPEAKER_OFF) return 1.0f;
    bool active = atomic_load_explicit(&g_speaker_active, memory_order_acquire);
    bool hs = atomic_load_explicit(&g_headset_blocked, memory_order_relaxed);
    if (!active || hs) return 1.0f;
    uint8_t duck_kind = DS_DUCK_NONE;
    if (coef_tab_lookup(coef_hash, &duck_kind) < 0) return 1.0f;
    int main_pct = atomic_load_explicit(&g_active_main, memory_order_acquire);
    if (main_pct == DS_SPEAKER_MAIN_MODE) return dualsense_speaker_duck_factor(mode, active, hs, (int)duck_kind);
    // (the slider was moved, maybe to 0: lowered only while the controller plays this very sound. One that began before the
    // speaker did, or that a pause cut off there, would be heard nowhere.)
    if (!played || played != atomic_load_explicit(&g_play_run, memory_order_acquire)) return 1.0f;
    return dualsense_speaker_main_gain(mode, main_pct, (int)duck_kind);
}

uint32_t dualsense_speaker_duck_epoch(void) {
    return atomic_load_explicit(&g_duck_epoch, memory_order_acquire);
}

// ------------------------------------------------------------------ lock-free audio-thread mixer
enum { SLOT_FREE = 0, SLOT_PCM = 1, SLOT_BOW_SYNTH = 2 };

typedef struct {
    int kind;
    const float *pcm;
    uint32_t len, pos;
    float gain;
    uint64_t age;
    // Procedural bowstring twang fallback state (all energy >= 350 Hz)
    float phase1, phase2, phase3;
    float freq;
    float env;
} DsVoiceSlot;

typedef struct {
    bool active;
    float phase, freq, amp, decay;
} DsDroplet;

static DsVoiceSlot g_slots[DS_SPEAKER_SLOTS];
static uint64_t g_slot_clock;
static DsDroplet g_drops[4];
static DsBiquad g_hpf;
static float g_rain_env;
static float g_rain_hp_prev_x, g_rain_hp_prev_y;
static float g_sw_gain_slew = 0.15f;
static uint32_t g_rng = 0x5EED1234u;

static inline float rng_unit(void) {
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return (float)(x & 0xFFFFFFu) * (1.0f / 16777216.0f);
}

static DsVoiceSlot *alloc_slot(void) {
    DsVoiceSlot *oldest = &g_slots[0];
    for (int i = 0; i < DS_SPEAKER_SLOTS; i++) {
        if (g_slots[i].kind == SLOT_FREE) return &g_slots[i];
        if (g_slots[i].age < oldest->age) oldest = &g_slots[i];
    }
    return oldest;
}

static void drain_triggers(void) {
    for (int i = 0; i < DS_TRIGGER_RING; i++) {
        DsTriggerMsg *m = &g_trig_ring[i];
        if (atomic_load_explicit(&m->state, memory_order_acquire) != 2) continue;
        int cue_id = m->cue_id;
        float gain = m->gain;
        atomic_store_explicit(&m->state, 0, memory_order_release);

        DsVoiceSlot *s = alloc_slot();
        memset(s, 0, sizeof *s);
        s->age = ++g_slot_clock;
        s->gain = gain;
        if (cue_id == CUE_SYNTH_BOW) {
            s->kind = SLOT_BOW_SYNTH;
            s->len = (uint32_t)(DS_SPEAKER_RATE * 14 / 100);  // 140 ms crisp bowstring twang
            s->freq = 410.0f;
            s->env = 1.0f;
        } else if (cue_id >= 0 && cue_id < CUE_COUNT &&
                   atomic_load_explicit(&g_cues[cue_id].pcm_ready, memory_order_acquire) &&
                   g_cues[cue_id].pcm && g_cues[cue_id].pcm_len > 0) {
            s->kind = SLOT_PCM;
            s->pcm = g_cues[cue_id].pcm;
            s->len = g_cues[cue_id].pcm_len;
        }
    }
}

static float rain_step(int level) {
    float target = level == 2 ? 1.0f : level == 1 ? 0.55f : 0.0f;
    // Exact 100 ms fade-out (4800 samples at 48 kHz) to 0.0f, gentle 250 ms fade-in.
    if (g_rain_env < target) {
        g_rain_env += 1.0f / 12000.0f;
        if (g_rain_env > target) g_rain_env = target;
    } else if (g_rain_env > target) {
        g_rain_env -= 1.0f / 4800.0f;
        if (g_rain_env < target) g_rain_env = target;
    }
    if (g_rain_env <= 0.0f) {
        for (int d = 0; d < 4; d++) g_drops[d].active = false;
        return 0.0f;
    }

    // Delicate high-passed ambient rain whisper (never harsh white-noise hiss).
    float white = rng_unit() * 2.0f - 1.0f;
    float hp = 0.85f * (g_rain_hp_prev_y + white - g_rain_hp_prev_x);
    g_rain_hp_prev_x = white;
    g_rain_hp_prev_y = hp;
    float sum = hp * 0.008f;

    // Sparse, delicate fine droplet pings (950..3200 Hz, well above 350 Hz HPF).
    float spawn_prob = (level == 2 ? 15.0f : 6.0f) / (float)DS_SPEAKER_RATE;
    if (level > 0 && rng_unit() < spawn_prob) {
        for (int d = 0; d < 4; d++) {
            if (!g_drops[d].active) {
                g_drops[d].active = true;
                g_drops[d].phase = 0.0f;
                g_drops[d].freq = 950.0f + rng_unit() * 2250.0f;
                g_drops[d].amp = 0.045f + rng_unit() * 0.055f;
                g_drops[d].decay = 0.992f + rng_unit() * 0.0045f;
                break;
            }
        }
    }
    for (int d = 0; d < 4; d++) {
        if (!g_drops[d].active) continue;
        g_drops[d].phase += g_drops[d].freq * (TAU / DS_SPEAKER_RATE);
        if (g_drops[d].phase > TAU) g_drops[d].phase -= TAU;
        g_drops[d].freq *= 1.00025f;  // subtle upward water-drop chirp
        sum += sinf(g_drops[d].phase) * g_drops[d].amp;
        g_drops[d].amp *= g_drops[d].decay;
        if (g_drops[d].amp < 0.0005f) g_drops[d].active = false;
    }
    return sum * g_rain_env;
}

void dualsense_speaker_mix(float *out_mono, int frames) {
    if (!out_mono || frames <= 0) return;
    if (!atomic_load_explicit(&g_speaker_active, memory_order_acquire)) {
        // Still allow rain envelope to decay cleanly while inactive so re-entering never clicks.
        g_rain_env = 0.0f;
        memset(out_mono, 0, (size_t)frames * sizeof *out_mono);
        return;
    }

    bool blocked = atomic_load_explicit(&g_scene_blocked, memory_order_acquire);
    if (blocked) {
        // Silence controller speaker immediately during cutscenes, movies, dialogue, menus, and pause
        // (native HD Rumble on Ch 3-4 continues untouched via dualsense_haptics.c).
        for (int i = 0; i < DS_TRIGGER_RING; i++) {
            DsTriggerMsg *m = &g_trig_ring[i];
            if (atomic_load_explicit(&m->state, memory_order_acquire) == 2)
                atomic_store_explicit(&m->state, 0, memory_order_release);
        }
        memset(g_slots, 0, sizeof g_slots);
    } else {
        drain_triggers();
    }
    int rain_lvl = blocked ? 0 : atomic_load_explicit(&g_rain_level, memory_order_relaxed);
    float master = g_settings.volume;
    if (!isfinite(master) || master < 0.0f) master = 0.0f;
    if (master > 1.0f) master = 1.0f;
    float target_gain = dualsense_speaker_sw_gain(atomic_load_explicit(&g_active_vol, memory_order_relaxed)) * master;

    for (int i = 0; i < frames; i++) {
        float mix = rain_step(rain_lvl);
        for (int k = 0; k < DS_SPEAKER_SLOTS; k++) {
            DsVoiceSlot *s = &g_slots[k];
            if (s->kind == SLOT_PCM) {
                mix += s->pcm[s->pos++] * s->gain;
                if (s->pos >= s->len) s->kind = SLOT_FREE;
            } else if (s->kind == SLOT_BOW_SYNTH) {
                float f = s->freq;
                s->phase1 += f * (TAU / DS_SPEAKER_RATE);
                s->phase2 += (f * 2.01f) * (TAU / DS_SPEAKER_RATE);
                s->phase3 += (f * 3.03f) * (TAU / DS_SPEAKER_RATE);
                if (s->phase1 > TAU) s->phase1 -= TAU;
                if (s->phase2 > TAU) s->phase2 -= TAU;
                if (s->phase3 > TAU) s->phase3 -= TAU;
                float snap = s->pos < 320 ? (1.0f - (float)s->pos / 320.0f) * 0.35f : 0.0f;
                float sig = (0.55f * sinf(s->phase1) + 0.30f * sinf(s->phase2) + 0.15f * sinf(s->phase3)) * s->env + snap * sinf(s->phase3);
                mix += sig * s->gain * 0.55f;
                s->freq = 365.0f + (s->freq - 365.0f) * 0.9992f;
                s->env *= 0.99935f;
                if (++s->pos >= s->len) s->kind = SLOT_FREE;
            }
        }
        g_sw_gain_slew += (target_gain - g_sw_gain_slew) * 0.005f;
        float y = ds_hpf_350_step(&g_hpf, mix * g_sw_gain_slew);
        out_mono[i] = 0.55f * tanhf(y / 0.55f);
    }
}

// ------------------------------------------------------------------ reset & clean shutdown
static void speaker_teardown(void) {
    loader_stop_and_join();
    atomic_store_explicit(&g_want_stream, false, memory_order_relaxed);
    atomic_store_explicit(&g_stream_ready, false, memory_order_relaxed);
    atomic_store_explicit(&g_focused, false, memory_order_relaxed);
    atomic_store_explicit(&g_scene_blocked, false, memory_order_relaxed);
    atomic_store_explicit(&g_rain_level, 0, memory_order_relaxed);
    g_bow_prev = DS_BOW_IDLE;
    refresh_active_state();
    dualsense_haptics_stop();
    vibration_speaker_off();
    // Audio stream is stopped and joined by dualsense_haptics_stop(); reset mixer and trigger pool synchronously.
    memset(g_slots, 0, sizeof g_slots);
    memset(g_drops, 0, sizeof g_drops);
    g_hpf = (DsBiquad){0, 0};
    g_rain_env = 0.0f;
    g_rain_hp_prev_x = g_rain_hp_prev_y = 0.0f;
    for (int i = 0; i < DS_TRIGGER_RING; i++) atomic_store_explicit(&g_trig_ring[i].state, 0, memory_order_release);
}

RT_ON_RESET(dualsense_speaker_reset) {
    dualsense_speaker_shutdown();  // (Off: nothing of it runs, and DualSense haptics keep their stream)
}

void dualsense_speaker_shutdown(void) {
    if (g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF &&
        !atomic_load_explicit(&g_speaker_active, memory_order_relaxed) &&
        !atomic_load_explicit(&g_want_stream, memory_order_relaxed))
        return;
    speaker_teardown();
}
