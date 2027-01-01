// Unit tests for DualSense cutscene & pre-rendered movie 5.1 Cinema LFE haptics (runtime/hle/dualsense_cinema.c):
// Default Off zero-work, scene gating (movie/cutscene vs gameplay/dialogue/pause/menu/title/unfocused),
// speech rejection vs 5.1 LFE/stereo sub-bass directionality, NaN safety, native nn::hid rumble yield,
// independent lock-free USB (48 kHz) + BT (3 kHz) SPMC consumers, latency capping, and RT_ON_RESET teardown.
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)

#include "../runtime/dualsense_cinema.h"
#include "../runtime/framepace.h"
#include "../runtime/settings.h"

Settings g_settings = {.rumble = true, .rumble_strength = 100, .dualsense_haptics = false};
volatile int g_movie_playing;
static bool mock_paused, mock_menu_ui, mock_title_ui, mock_loading_ui, mock_in_event, mock_dialogue, mock_menu_cap;

bool framepace_paused(void) { return mock_paused; }
bool framepace_menu_ui(void) { return mock_menu_ui; }
bool framepace_title_ui(void) { return mock_title_ui; }
bool framepace_loading_ui(void) { return mock_loading_ui; }
bool framepace_in_event(void) { return mock_in_event; }
bool framepace_dialogue_ui(void) { return mock_dialogue; }
bool menu_input_captured(void) { return mock_menu_cap; }

#include "../runtime/hle/dualsense_cinema.c"

static void reset_scene_mocks(void) {
    g_movie_playing = 0;
    mock_paused = mock_menu_ui = mock_title_ui = mock_loading_ui = false;
    mock_in_event = mock_dialogue = mock_menu_cap = false;
}

static float max_abs(const float *buf, int n) {
    float m = 0.0f;
    for (int i = 0; i < n; i++) {
        assert(isfinite(buf[i]));
        float a = fabsf(buf[i]);
        if (a > m) m = a;
    }
    return m;
}

int main(void) {
    // 1. Default Off: stays completely disabled even during a movie
    reset_scene_mocks();
    g_settings.dualsense_haptics = false;
    g_movie_playing = 1;
    dualsense_cinema_sync(true, true);
    assert(!dualsense_cinema_wanted());

    // 2. Scene gating matrix with DualSense haptics enabled
    g_settings.dualsense_haptics = true;
    // 2a. Pre-rendered movie -> enabled
    dualsense_cinema_sync(true, true);
    assert(dualsense_cinema_wanted());
    // 2b. Title screen attract-loop movie -> blocked (never rumbles idle controller on title screen!)
    mock_title_ui = true;
    dualsense_cinema_sync(true, true);
    assert(!dualsense_cinema_wanted());
    mock_title_ui = false;
    // 2c. Pause, game menu, F1 overlay, loading, unfocused, rumble off, strength 0, or haptics inactive -> blocked
    mock_paused = true;     dualsense_cinema_sync(true, true);  assert(!dualsense_cinema_wanted()); mock_paused = false;
    mock_menu_ui = true;    dualsense_cinema_sync(true, true);  assert(!dualsense_cinema_wanted()); mock_menu_ui = false;
    mock_menu_cap = true;   dualsense_cinema_sync(true, true);  assert(!dualsense_cinema_wanted()); mock_menu_cap = false;
    mock_loading_ui = true; dualsense_cinema_sync(true, true);  assert(!dualsense_cinema_wanted()); mock_loading_ui = false;
    dualsense_cinema_sync(true, false);  assert(!dualsense_cinema_wanted());
    dualsense_cinema_sync(false, true);  assert(!dualsense_cinema_wanted());
    g_settings.rumble = false;           dualsense_cinema_sync(true, true); assert(!dualsense_cinema_wanted()); g_settings.rumble = true;
    g_settings.rumble_strength = 0;      dualsense_cinema_sync(true, true); assert(!dualsense_cinema_wanted()); g_settings.rumble_strength = 100;
    // 2d. Normal gameplay -> strictly disabled
    g_movie_playing = 0;
    dualsense_cinema_sync(true, true);
    assert(!dualsense_cinema_wanted());
    // 2e. Non-dialogue event cutscene -> enabled; NPC dialogue -> disabled
    mock_in_event = true;
    dualsense_cinema_sync(true, true);
    assert(dualsense_cinema_wanted());
    mock_dialogue = true;
    dualsense_cinema_sync(true, true);
    assert(!dualsense_cinema_wanted());
    mock_dialogue = false;
    mock_in_event = false;

    // 3. Pure DSP verification: speech rejection vs directional 5.1 explosion & NaN safety
    DsCinemaDsp dsp;
    ds_cinema_dsp_init(&dsp, 48000);
    // 3a. Loud voice-band dialogue (180 + 340 + 620 Hz on FL/FR, zero LFE) -> rejected completely!
    float voice_pk = 0.0f;
    for (int i = 0; i < 48000 / 2; i++) {
        double t = (double)i / 48000.0;
        float v = (float)(0.25 * sin(DS_CINEMA_TAU * 180.0 * t) +
                          0.20 * sin(DS_CINEMA_TAU * 340.0 * t) +
                          0.15 * sin(DS_CINEMA_TAU * 620.0 * t));
        float ol = 0.0f, or_ = 0.0f;
        ds_cinema_dsp_step(&dsp, v, v, 0.0f, &ol, &or_);
        if (fabsf(ol) > voice_pk) voice_pk = fabsf(ol);
        if (fabsf(or_) > voice_pk) voice_pk = fabsf(or_);
    }
    assert(voice_pk == 0.0f);

    // 3b. Left-panned 50 Hz stereo sub-bass + moderate 40 Hz LFE -> clear directional response (L > R) and bounded [-1, 1]
    ds_cinema_dsp_init(&dsp, 48000);
    float pk_l = 0.0f, pk_r = 0.0f;
    for (int i = 0; i < 48000 / 4; i++) {
        double t = (double)i / 48000.0;
        float fl = (float)(0.09 * sin(DS_CINEMA_TAU * 50.0 * t));
        float fr = (float)(0.01 * sin(DS_CINEMA_TAU * 50.0 * t));
        float lfe = (float)(0.012 * sin(DS_CINEMA_TAU * 40.0 * t));
        float ol = 0.0f, or_ = 0.0f;
        ds_cinema_dsp_step(&dsp, fl, fr, lfe, &ol, &or_);
        assert(isfinite(ol) && isfinite(or_) && fabsf(ol) <= 1.0f && fabsf(or_) <= 1.0f);
        if (fabsf(ol) > pk_l) pk_l = fabsf(ol);
        if (fabsf(or_) > pk_r) pk_r = fabsf(or_);
    }
    assert(pk_l > 0.35f && pk_r > 0.05f && pk_l > pk_r * 1.5f);

    // 3c. NaN / Inf resilience & NULL LFE safety
    {
        float ol = 0.0f, or_ = 0.0f;
        ds_cinema_dsp_step(&dsp, NAN, INFINITY, -INFINITY, &ol, &or_);
        assert(isfinite(ol) && isfinite(or_));
    }
    {
        reset_scene_mocks();
        g_movie_playing = 1;
        dualsense_cinema_sync(true, true);
        float z[32] = {0};
        dualsense_cinema_audio(z, z, NULL, 32, 48000);
    }

    // 4. End-to-end SPMC ring: simultaneous USB (48 kHz) and Bluetooth (3 kHz) consumers read independently!
    reset_scene_mocks();
    g_movie_playing = 1;
    dualsense_cinema_sync(true, true);
    assert(dualsense_cinema_wanted());

    float in_fl[240], in_fr[240], in_lfe[240];
    uint64_t sample_idx = 0;
    DsCinemaReader usb_rd = {0}, bt_rd = {0};
    float usb_pk_l = 0.0f, usb_pk_r = 0.0f, bt_pk_l = 0.0f, bt_pk_r = 0.0f;
    for (int blk = 0; blk < 40; blk++) {  // 200 ms @ 48 kHz (5 ms per block)
        for (int i = 0; i < 240; i++, sample_idx++) {
            double t = (double)sample_idx / 48000.0;
            in_fl[i] = (float)(0.09 * sin(DS_CINEMA_TAU * 52.0 * t));
            in_fr[i] = (float)(0.01 * sin(DS_CINEMA_TAU * 52.0 * t));
            in_lfe[i] = (float)(0.012 * sin(DS_CINEMA_TAU * 38.0 * t));
        }
        dualsense_cinema_audio(in_fl, in_fr, in_lfe, 240, 48000);

        float ul[240] = {0}, ur[240] = {0};
        dualsense_cinema_mix(&usb_rd, ul, ur, 240, 48000.0f, 1.0f, 0.0f);
        float ml = max_abs(ul, 240), mr = max_abs(ur, 240);
        if (ml > usb_pk_l) usb_pk_l = ml;
        if (mr > usb_pk_r) usb_pk_r = mr;

        // BT consumes 15 frames per 5 ms @ 3 kHz
        float bl[15] = {0}, br[15] = {0};
        dualsense_cinema_mix(&bt_rd, bl, br, 15, 3000.0f, 1.0f, 0.0f);
        float bml = max_abs(bl, 15), bmr = max_abs(br, 15);
        if (bml > bt_pk_l) bt_pk_l = bml;
        if (bmr > bt_pk_r) bt_pk_r = bmr;
    }
    assert(usb_pk_l > 0.30f && usb_pk_l > usb_pk_r * 1.15f);
    assert(bt_pk_l > 0.30f && bt_pk_l > bt_pk_r * 1.15f);

    // 5. Native nn::hid rumble yield: cinema LFE smoothly yields to 0 while native_amp > 0.02, then recovers!
    float yielded_tail = 1.0f;
    for (int blk = 0; blk < 30; blk++) {  // 150 ms of native rumble active
        for (int i = 0; i < 240; i++, sample_idx++) {
            double t = (double)sample_idx / 48000.0;
            in_fl[i] = (float)(0.09 * sin(DS_CINEMA_TAU * 52.0 * t));
            in_fr[i] = (float)(0.01 * sin(DS_CINEMA_TAU * 52.0 * t));
            in_lfe[i] = (float)(0.012 * sin(DS_CINEMA_TAU * 38.0 * t));
        }
        dualsense_cinema_audio(in_fl, in_fr, in_lfe, 240, 48000);
        float ul[240] = {0}, ur[240] = {0};
        dualsense_cinema_mix(&usb_rd, ul, ur, 240, 48000.0f, 1.0f, 0.50f);
        yielded_tail = max_abs(ul, 240);
    }
    assert(yielded_tail < 0.005f);

    // Native rumble stops -> cinema recovers smoothly
    float recovered_pk = 0.0f;
    for (int blk = 0; blk < 20; blk++) {
        for (int i = 0; i < 240; i++, sample_idx++) {
            double t = (double)sample_idx / 48000.0;
            in_fl[i] = (float)(0.09 * sin(DS_CINEMA_TAU * 52.0 * t));
            in_fr[i] = (float)(0.01 * sin(DS_CINEMA_TAU * 52.0 * t));
            in_lfe[i] = (float)(0.012 * sin(DS_CINEMA_TAU * 38.0 * t));
        }
        dualsense_cinema_audio(in_fl, in_fr, in_lfe, 240, 48000);
        float ul[240] = {0}, ur[240] = {0};
        dualsense_cinema_mix(&usb_rd, ul, ur, 240, 48000.0f, 1.0f, 0.0f);
        float ml = max_abs(ul, 240);
        if (ml > recovered_pk) recovered_pk = ml;
    }
    assert(recovered_pk > 0.25f);

    // 6. Latency cap: feeding 300 ms without reading caps reader lag to <= 45 frames (~15 ms) on next read
    for (int blk = 0; blk < 60; blk++) dualsense_cinema_audio(in_fl, in_fr, in_lfe, 240, 48000);
    uint32_t wr_now = atomic_load(&cinema_wr);
    float dummy_l[32] = {0}, dummy_r[32] = {0};
    dualsense_cinema_mix(&bt_rd, dummy_l, dummy_r, 32, 3000.0f, 1.0f, 0.0f);
    assert((uint32_t)(wr_now - bt_rd.rd) <= 45);

    // 7. RT_ON_RESET / teardown disables cinema immediately and clears future mix output
    dualsense_cinema_reset();
    assert(!dualsense_cinema_wanted());
    float after_l[240] = {0}, after_r[240] = {0};
    for (int blk = 0; blk < 20; blk++) {
        memset(after_l, 0, sizeof after_l);
        memset(after_r, 0, sizeof after_r);
        dualsense_cinema_mix(&usb_rd, after_l, after_r, 240, 48000.0f, 1.0f, 0.0f);
    }
    assert(max_abs(after_l, 240) == 0.0f && max_abs(after_r, 240) == 0.0f);

    puts("dualsense-cinema: scene gating, voice rejection, 5.1 directional LFE, USB+BT SPMC, native yield, latency cap & reset passed");
    return 0;
}
