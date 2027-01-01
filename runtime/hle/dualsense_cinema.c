// Cutscene & pre-rendered movie 5.1 Cinema LFE haptics for DualSense VCM actuators (runtime/dualsense_cinema.h).
// Producer runs on the audio renderer thread only while cinema_wanted is true; USB (48 kHz callback) and Bluetooth
// (3 kHz worker) each consume lock-free with their own DsCinemaReader from a sequence-tagged atomic SPMC ring.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "../dualsense_cinema.h"
#include "../framepace.h"
#include "../hle.h"
#include "../settings.h"

extern volatile int g_movie_playing;    // runtime/hle/movie.c: active pre-rendered video decoders
extern bool menu_input_captured(void);  // runtime/ui/menu.mm: F1 overlay menu or text entry open

enum { DS_CINEMA_RING = 512, DS_CINEMA_MASK = DS_CINEMA_RING - 1 };

static _Atomic bool cinema_wanted;
static _Atomic uint32_t cinema_gen;
static _Atomic uint32_t cinema_gen_start;
static _Atomic uint32_t cinema_wr;
// Each ring slot packs (seq32 << 32) | ((uint16_t)r16 << 16) | (uint16_t)l16 atomically so independent USB and BT
// consumers can read lock-free without ever observing a torn sample even on overrun.
static _Atomic uint64_t cinema_ring[DS_CINEMA_RING];

static pthread_mutex_t cinema_prod_lock = PTHREAD_MUTEX_INITIALIZER;
static DsCinemaDsp cinema_dsp;
static uint32_t cinema_dsp_gen;

static void cinema_set_wanted(bool want) {
    bool prev = atomic_exchange_explicit(&cinema_wanted, want, memory_order_acq_rel);
    if (want && !prev) {
        atomic_store_explicit(&cinema_gen_start, atomic_load_explicit(&cinema_wr, memory_order_acquire),
                              memory_order_release);
        atomic_fetch_add_explicit(&cinema_gen, 1, memory_order_acq_rel);
    }
}

void dualsense_cinema_sync(bool haptics_active, bool focused) {
    if (!haptics_active || !focused || !g_settings.dualsense_haptics || !g_settings.rumble ||
        g_settings.rumble_strength <= 0) {
        cinema_set_wanted(false);
        return;
    }
    bool movie = __atomic_load_n(&g_movie_playing, __ATOMIC_RELAXED) > 0;
    bool blocked = framepace_paused() || framepace_menu_ui() || framepace_title_ui() ||
                   framepace_loading_ui() || menu_input_captured();
    bool want = !blocked && (movie || (framepace_in_event() && !framepace_dialogue_ui()));
    cinema_set_wanted(want);
}

bool dualsense_cinema_wanted(void) {
    return atomic_load_explicit(&cinema_wanted, memory_order_relaxed);
}

void dualsense_cinema_stop(void) {
    atomic_store_explicit(&cinema_wanted, false, memory_order_release);
    atomic_store_explicit(&cinema_gen_start, atomic_load_explicit(&cinema_wr, memory_order_acquire),
                          memory_order_release);
    atomic_fetch_add_explicit(&cinema_gen, 1, memory_order_acq_rel);
}

RT_ON_RESET(dualsense_cinema_reset) {
    dualsense_cinema_stop();
}

static inline int16_t cinema_q15(float x) {
    if (!isfinite(x)) return 0;
    if (x > 1.0f) x = 1.0f;
    else if (x < -1.0f) x = -1.0f;
    return (int16_t)lrintf(x * 32767.0f);
}

void dualsense_cinema_audio(const float *fl, const float *fr, const float *lfe, uint32_t n, uint32_t sample_rate) {
    if (!atomic_load_explicit(&cinema_wanted, memory_order_relaxed) || !fl || !fr || !n) return;
    if (sample_rate < 8000 || sample_rate > 192000) sample_rate = 48000;

    pthread_mutex_lock(&cinema_prod_lock);
    if (!atomic_load_explicit(&cinema_wanted, memory_order_acquire)) {
        pthread_mutex_unlock(&cinema_prod_lock);
        return;
    }
    uint32_t gen = atomic_load_explicit(&cinema_gen, memory_order_acquire);
    if (!cinema_dsp.active || cinema_dsp.sample_rate != sample_rate || cinema_dsp_gen != gen) {
        ds_cinema_dsp_init(&cinema_dsp, sample_rate);
        cinema_dsp_gen = gen;
    }
    double step = DS_CINEMA_RATE / (double)sample_rate;
    uint32_t wr = atomic_load_explicit(&cinema_wr, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        float ol = 0.0f, or_ = 0.0f;
        ds_cinema_dsp_step(&cinema_dsp, fl[i], fr[i], lfe ? lfe[i] : 0.0f, &ol, &or_);
        cinema_dsp.decim_phase += step;
        if (cinema_dsp.decim_phase >= 1.0) {
            cinema_dsp.decim_phase -= 1.0;
            uint16_t ul = (uint16_t)cinema_q15(ol);
            uint16_t ur = (uint16_t)cinema_q15(or_);
            uint64_t slot = ((uint64_t)wr << 32) | ((uint64_t)ur << 16) | (uint64_t)ul;
            atomic_store_explicit(&cinema_ring[wr & DS_CINEMA_MASK], slot, memory_order_release);
            wr++;
        }
    }
    atomic_store_explicit(&cinema_wr, wr, memory_order_release);
    pthread_mutex_unlock(&cinema_prod_lock);
}

void dualsense_cinema_mix(DsCinemaReader *r, float *l, float *r_out, int n, float rate, float gain, float native_amp) {
    if (!r || n <= 0 || rate <= 0.0f) return;
    bool want = atomic_load_explicit(&cinema_wanted, memory_order_acquire) && gain > 1e-4f && native_amp <= 0.02f;
    uint32_t gen = atomic_load_explicit(&cinema_gen, memory_order_acquire);
    uint32_t gen_start = atomic_load_explicit(&cinema_gen_start, memory_order_acquire);
    uint32_t wr = atomic_load_explicit(&cinema_wr, memory_order_acquire);
    if (!r->synced || r->gen != gen) {
        r->gen = gen;
        r->rd = want ? gen_start : wr;
        r->cur_l = r->cur_r = r->nxt_l = r->nxt_r = 0.0f;
        r->frac = 0.0;
        r->synced = true;
    }
    if (!want && r->yield <= 1e-4f) {
        r->rd = wr;
        r->cur_l = r->cur_r = r->nxt_l = r->nxt_r = 0.0f;
        r->yield = 0.0f;
        return;
    }
    // Cap buffered latency at ~32 ms (96 frames @ 3 kHz) so video and haptics stay tightly synchronized.
    uint32_t avail = wr - r->rd;
    if (avail > 96) {
        r->rd = wr - 45;
        avail = 45;
    }
    double step = DS_CINEMA_RATE / (double)rate;
    float k_yield = 1.0f - expf(-1.0f / (rate * 0.015f));
    float k_decay = expf(-1.0f / (rate * 0.008f));
    float target_yield = want ? 1.0f : 0.0f;
    for (int i = 0; i < n; i++) {
        r->yield += (target_yield - r->yield) * k_yield;
        r->frac += step;
        while (r->frac >= 1.0) {
            r->frac -= 1.0;
            r->cur_l = r->nxt_l;
            r->cur_r = r->nxt_r;
            if (avail > 0) {
                uint64_t slot = atomic_load_explicit(&cinema_ring[r->rd & DS_CINEMA_MASK], memory_order_acquire);
                if ((uint32_t)(slot >> 32) == r->rd) {
                    int16_t il = (int16_t)(slot & 0xffffu);
                    int16_t ir = (int16_t)((slot >> 16) & 0xffffu);
                    r->nxt_l = (float)il * (1.0f / 32767.0f);
                    r->nxt_r = (float)ir * (1.0f / 32767.0f);
                } else {
                    r->nxt_l *= 0.85f;
                    r->nxt_r *= 0.85f;
                }
                r->rd++;
                avail--;
            } else {
                r->nxt_l *= 0.85f;
                r->nxt_r *= 0.85f;
            }
        }
        float f = (float)r->frac;
        float sl = r->cur_l + (r->nxt_l - r->cur_l) * f;
        float sr = r->cur_r + (r->nxt_r - r->cur_r) * f;
        if (avail == 0 && fabsf(r->nxt_l) < 1e-4f && fabsf(r->nxt_r) < 1e-4f) {
            r->cur_l *= k_decay;
            r->cur_r *= k_decay;
        }
        float g = gain * r->yield;
        float out_l = l[i] + sl * g;
        float out_r = r_out[i] + sr * g;
        l[i] = out_l > 1.0f ? 1.0f : out_l < -1.0f ? -1.0f : out_l;
        r_out[i] = out_r > 1.0f ? 1.0f : out_r < -1.0f ? -1.0f : out_r;
    }
}
