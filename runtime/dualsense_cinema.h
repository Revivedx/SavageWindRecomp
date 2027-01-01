// Cutscene & pre-rendered movie 5.1 Cinema LFE haptics (runtime/hle/dualsense_cinema.c):
// Breath of the Wild's 30 pre-rendered WebM movies have no native EventControllerRumble data, leaving a DualSense
// silent through explosions and Calamity roars even though their 5.1 soundtrack carries dedicated LFE and stereo
// sub-bass (with dialogue isolated on the center channel FC). When Controls > DualSense haptics is active during a
// movie or non-dialogue cutscene, this taps FL/FR/LFE from the audio mixer into a lock-free 3 kHz sub-bass ring buffer
// and yields automatically whenever native nn::hid rumble is present.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define DS_CINEMA_RATE 3000.0
#define DS_CINEMA_TAU 6.283185307179586

typedef struct {
    double b0, b1, b2, a1, a2;
    double x1, x2, y1, y2;
} DsCinemaBiquad;

typedef struct {
    DsCinemaBiquad lp[2];   // 85 Hz 2nd-order Butterworth LPF (FL, FR)
    DsCinemaBiquad hp[2];   // 24 Hz 2nd-order Butterworth HPF (FL, FR)
    DsCinemaBiquad lfe_lp;  // 110 Hz 2nd-order Butterworth LPF (LFE)
    DsCinemaBiquad lfe_hp;  // 20 Hz 2nd-order Butterworth HPF (LFE)
    float sub_env[2], mid_env[2], lfe_env, gate[2];
    float k_sub_atk, k_sub_rel, k_mid_atk, k_mid_rel, k_gate_atk, k_gate_rel;
    double decim_phase;
    uint32_t sample_rate;
    bool active;
} DsCinemaDsp;

// Independent per-transport consumer state so USB (48 kHz callback) and Bluetooth (3 kHz worker) never share mutable
// reader state or contend on handoff.
typedef struct {
    uint32_t rd;
    uint32_t gen;
    float cur_l, cur_r, nxt_l, nxt_r;
    double frac;
    float yield;
    bool synced;
} DsCinemaReader;

static inline void ds_cinema_bq_lp(DsCinemaBiquad *q, double fc, double fs) {
    double w = DS_CINEMA_TAU * fc / fs, c = cos(w), s = sin(w), a = s / (2.0 * 0.7071067811865476);
    double b0 = (1.0 - c) * 0.5, b1 = 1.0 - c, b2 = b0;
    double a0 = 1.0 + a, a1 = -2.0 * c, a2 = 1.0 - a;
    q->b0 = b0 / a0; q->b1 = b1 / a0; q->b2 = b2 / a0;
    q->a1 = a1 / a0; q->a2 = a2 / a0;
    q->x1 = q->x2 = q->y1 = q->y2 = 0.0;
}

static inline void ds_cinema_bq_hp(DsCinemaBiquad *q, double fc, double fs) {
    double w = DS_CINEMA_TAU * fc / fs, c = cos(w), s = sin(w), a = s / (2.0 * 0.7071067811865476);
    double b0 = (1.0 + c) * 0.5, b1 = -(1.0 + c), b2 = b0;
    double a0 = 1.0 + a, a1 = -2.0 * c, a2 = 1.0 - a;
    q->b0 = b0 / a0; q->b1 = b1 / a0; q->b2 = b2 / a0;
    q->a1 = a1 / a0; q->a2 = a2 / a0;
    q->x1 = q->x2 = q->y1 = q->y2 = 0.0;
}

static inline double ds_cinema_bq_step(DsCinemaBiquad *q, double x) {
    double y = q->b0 * x + q->b1 * q->x1 + q->b2 * q->x2 - q->a1 * q->y1 - q->a2 * q->y2;
    q->x2 = q->x1; q->x1 = x;
    q->y2 = q->y1; q->y1 = y;
    return y;
}

static inline float ds_cinema_smoothstep(float e0, float e1, float x) {
    float t = (x - e0) / (e1 - e0);
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static inline void ds_cinema_dsp_init(DsCinemaDsp *d, uint32_t sample_rate) {
    memset(d, 0, sizeof *d);
    if (sample_rate < 8000 || sample_rate > 192000) sample_rate = 48000;
    d->sample_rate = sample_rate;
    double fs = (double)sample_rate;
    for (int ch = 0; ch < 2; ch++) {
        ds_cinema_bq_lp(&d->lp[ch], 85.0, fs);
        ds_cinema_bq_hp(&d->hp[ch], 24.0, fs);
    }
    ds_cinema_bq_lp(&d->lfe_lp, 110.0, fs);
    ds_cinema_bq_hp(&d->lfe_hp, 20.0, fs);
    d->k_sub_atk  = 1.0f - expf(-1.0f / (float)(0.012 * fs));
    d->k_sub_rel  = 1.0f - expf(-1.0f / (float)(0.090 * fs));
    d->k_mid_atk  = 1.0f - expf(-1.0f / (float)(0.015 * fs));
    d->k_mid_rel  = 1.0f - expf(-1.0f / (float)(0.080 * fs));
    d->k_gate_atk = 1.0f - expf(-1.0f / (float)(0.020 * fs));
    d->k_gate_rel = 1.0f - expf(-1.0f / (float)(0.140 * fs));
    d->active = true;
}

static inline void ds_cinema_dsp_step(DsCinemaDsp *d, float fl, float fr, float lfe, float *out_l, float *out_r) {
    if (!isfinite(fl)) fl = 0.0f;
    if (!isfinite(fr)) fr = 0.0f;
    if (!isfinite(lfe)) lfe = 0.0f;
    double slfe = ds_cinema_bq_step(&d->lfe_lp, (double)lfe);
    float hlfe = (float)ds_cinema_bq_step(&d->lfe_hp, slfe);
    float alfe = fabsf(hlfe);
    d->lfe_env += (alfe - d->lfe_env) * (alfe > d->lfe_env ? d->k_sub_atk : d->k_sub_rel);
    float lfe_g = ds_cinema_smoothstep(0.003f, 0.012f, d->lfe_env);

    float in[2] = {fl, fr};
    float out[2] = {0.0f, 0.0f};
    for (int ch = 0; ch < 2; ch++) {
        double y = ds_cinema_bq_step(&d->lp[ch], (double)in[ch]);
        float sub = (float)ds_cinema_bq_step(&d->hp[ch], y);
        float asub = fabsf(sub);
        float amid = fabsf(in[ch] - (float)y);
        d->sub_env[ch] += (asub - d->sub_env[ch]) * (asub > d->sub_env[ch] ? d->k_sub_atk : d->k_sub_rel);
        d->mid_env[ch] += (amid - d->mid_env[ch]) * (amid > d->mid_env[ch] ? d->k_mid_atk : d->k_mid_rel);
        // Speech rejection: human voices sit predominantly above 140 Hz (sub/total ~0.10-0.16),
        // whereas explosions, Calamity roars, and Guardian beams exceed 0.30-0.65.
        float ratio = d->sub_env[ch] / (d->sub_env[ch] + d->mid_env[ch] + 1e-5f);
        float sub_g = ds_cinema_smoothstep(0.009f, 0.022f, d->sub_env[ch]) * ds_cinema_smoothstep(0.28f, 0.45f, ratio);
        float tgt = lfe_g > sub_g ? lfe_g : sub_g;
        d->gate[ch] += (tgt - d->gate[ch]) * (tgt > d->gate[ch] ? d->k_gate_atk : d->k_gate_rel);
        out[ch] = 0.88f * tanhf((sub * 11.5f + hlfe * 20.0f) * d->gate[ch]);
    }
    *out_l = out[0];
    *out_r = out[1];
}

// ---- runtime integration ----
// Event-thread scene gate (called from vibration_update): enables cinema LFE only while DualSense haptics is active,
// focused, unpaused, and inside a pre-rendered movie or non-dialogue event cutscene.
void dualsense_cinema_sync(bool haptics_active, bool focused);
// Fast lock-free check for runtime/services/audio.c (single relaxed atomic load; false during normal gameplay).
bool dualsense_cinema_wanted(void);
// Audio-renderer producer: filters FL/FR/LFE (skipping center dialogue FC) and writes 3 kHz frames to the SPMC ring.
void dualsense_cinema_audio(const float *fl, const float *fr, const float *lfe, uint32_t n, uint32_t sample_rate);
// Wait-free consumer for dualsense_haptics.c (USB 48 kHz callback & BT 3 kHz worker each own a separate DsCinemaReader).
// Automatically yields smoothly to native nn::hid rumble when native_amp > 0.02.
void dualsense_cinema_mix(DsCinemaReader *r, float *l, float *r_out, int n, float rate, float gain, float native_amp);
// Clear cinema state on teardown or in-place reboot.
void dualsense_cinema_stop(void);
