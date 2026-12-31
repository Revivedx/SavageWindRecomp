// Controls > DualSense speaker (runtime/hle/dualsense_speaker.c): route handheld cues (Sheikah Slate, Sensor, Korok,
// Champion ready) and tactile layers (bow release twang, raindrops, weapon/shield/paraglider) to a wired DualSense's
// built-in speaker over its four-channel USB audio device, sharing the stream with dualsense_haptics.c.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "settings.h"
#include "vibration.h"

#define DS_SPEAKER_RATE 48000
#define DS_SPEAKER_SLOTS 8

// Main-speaker ducking classes for voices matched to a DualSense speaker cue.
enum {
    DS_DUCK_NONE = 0,      // Category A tactile layers: main speakers stay at 0 dB (1.0)
    DS_DUCK_DIEGETIC = 1,  // Category B handheld cues: -6 dB in Layered, -12 dB in Focused
    DS_DUCK_SENSOR = 2,    // Sheikah Sensor: -6 dB in Layered, -18 dB in Focused (stacks with shrine_sensor_volume)
};

// Overflow-safe cross-thread elapsed-time check: true when ts is set and (now - ts) <= max_age under modular uint64
// arithmetic. A ts slightly ahead of now (cross-thread read race) wraps to a large unsigned delta and returns false.
static inline bool ds_within_ns(uint64_t now, uint64_t ts, uint64_t max_age) {
    return ts != 0 && (uint64_t)(now - ts) <= max_age;
}

// 2nd-order Butterworth high-pass filter at 350 Hz (48 kHz sample rate), Direct Form II Transposed.
// Protects the controller's small micro-speaker from low-frequency excursion and shell rattle.
typedef struct {
    float z1, z2;
} DsBiquad;

static inline float ds_hpf_350_step(DsBiquad *f, float x) {
    static const float b0 = 0.96812298f;
    static const float b1 = -1.93624596f;
    static const float b2 = 0.96812298f;
    static const float a1 = -1.93522955f;
    static const float a2 = 0.93726236f;
    float y = b0 * x + f->z1;
    f->z1 = b1 * x - a1 * y + f->z2;
    f->z2 = b2 * x - a2 * y;
    return y;
}

// Clean hardware volume mapping (10..100 -> 0x24..0x54, strictly below DualSense's hardware clipping knee)
// combined with a smooth perceptual software trim curve so even 100% never clips or buzzes.
static inline uint8_t dualsense_speaker_hw_volume(int vol_pct) {
    if (vol_pct < DS_SPEAKER_VOL_MIN) vol_pct = DS_SPEAKER_VOL_MIN;
    if (vol_pct > DS_SPEAKER_VOL_MAX) vol_pct = DS_SPEAKER_VOL_MAX;
    enum { HW_MIN = 0x24, HW_MAX = 0x54 };
    int span = DS_SPEAKER_VOL_MAX - DS_SPEAKER_VOL_MIN;
    return (uint8_t)(HW_MIN + ((vol_pct - DS_SPEAKER_VOL_MIN) * (HW_MAX - HW_MIN) + span / 2) / span);
}

static inline float dualsense_speaker_sw_gain(int vol_pct) {
    if (vol_pct < DS_SPEAKER_VOL_MIN) vol_pct = DS_SPEAKER_VOL_MIN;
    if (vol_pct > DS_SPEAKER_VOL_MAX) vol_pct = DS_SPEAKER_VOL_MAX;
    return powf((float)vol_pct / 100.0f, 1.5f) * 0.42f;
}

// Build one merged 47-byte DualSense USB output report (report 0x02 payload for SDL_SendGamepadEffect).
// Preserves concurrent adaptive trigger updates/releases and speaker audio routing in a single packet,
// and never sets bit 0x02 (UseRumbleNotHaptics) in byte 0.
static inline void dualsense_build_effect_report(uint8_t r[47], bool set_tension, int tension,
                                                 bool set_speaker, bool speaker_on, int speaker_vol) {
    memset(r, 0, 47);
    if (set_tension) {
        static const uint8_t strength[10] = {0, 0, 0, 0, 0, 0, 3, 4, 6, 8};
        r[0] |= 0x04 | 0x08;
        uint8_t *right = r + 10, *left = r + 21;
        right[0] = left[0] = 0x05;
        if (tension != TENSION_NONE) {
            uint8_t *t = tension == TENSION_LEFT ? left : right;
            uint32_t zones = 0, bits = 0;
            for (int i = 0; i < 10; i++)
                if (strength[i]) zones |= 1u << i, bits |= (uint32_t)(strength[i] - 1) << (3 * i);
            t[0] = 0x21;
            t[1] = (uint8_t)zones, t[2] = (uint8_t)(zones >> 8);
            for (int i = 0; i < 4; i++) t[3 + i] = (uint8_t)(bits >> (8 * i));
        }
    }
    if (set_speaker) {
        r[0] |= 0x20 | 0x80;  // SpeakerVolume + AudioControl (never 0x02 UseRumbleNotHaptics)
        r[1] |= 0x80;         // AudioControl2 (speaker preamp); leave r[1] & 0x03 untouched (mic LED / mute)
        if (speaker_on) {
            r[5] = dualsense_speaker_hw_volume(speaker_vol);
            r[7] = 0x30;  // X_X_R: internal speaker reads USB Ch 2 (FR)
            r[37] = 0x00; // 0 dB speaker preamp (clean headroom; +6 dB 0x02 overdrives the micro-speaker)
        } else {
            r[5] = 0x00;
            r[7] = 0x00;
            r[37] = 0x00;
        }
    }
}

// Bow release edge check (0=IDLE, 1=NOCK, 2=DRAW, 3=SHOT, 4=NOCK_AGAIN): fire only on a real shot, never on cancel.
static inline bool dualsense_speaker_bow_shot(uint32_t prev_state, uint32_t cur_state) {
    return (prev_state == 1 || prev_state == 2 || prev_state == 4) && cur_state == 3;
}

// Headphone safety guard: true when the default playback audio device name belongs to the DualSense itself,
// indicating 3.5 mm headphones or controller audio routing is active as system default.
static inline bool dualsense_speaker_device_is_controller(const char *name) {
    return name && (strstr(name, "DualSense") || strstr(name, "Wireless Controller"));
}

// Main-speaker ducking multiplier for a cue category given mode, active state, and headset guard.
static inline float dualsense_speaker_duck_factor(int mode, bool active, bool headset_blocked, int duck_kind) {
    if (!active || headset_blocked || mode == DS_SPEAKER_OFF || duck_kind == DS_DUCK_NONE) return 1.0f;
    if (mode == DS_SPEAKER_LAYERED) return 0.5f;
    if (mode == DS_SPEAKER_FOCUSED) return duck_kind == DS_DUCK_SENSOR ? 0.12f : 0.25f;
    return 1.0f;
}

// The main speakers' level of the handheld cues, in percent, as the mode has it: where the slider stands until it is moved
static inline int dualsense_speaker_main_own(int mode) {
    return mode == DS_SPEAKER_FOCUSED ? DS_SPEAKER_MAIN_FOCUSED : DS_SPEAKER_MAIN_LAYERED;
}
static inline int dualsense_speaker_main_shown(int mode, int main_pct) {
    return main_pct == DS_SPEAKER_MAIN_MODE ? dualsense_speaker_main_own(mode) : main_pct;
}
// ... and what is kept when the slider is put at pct: back at the mode's own value it follows the mode again
static inline int dualsense_speaker_main_stored(int mode, int pct) {
    return pct == dualsense_speaker_main_own(mode) ? DS_SPEAKER_MAIN_MODE : pct;
}
// The gain for a slider that was moved. In Focused the Sheikah Sensor stays below the others: at 0 % and 100 % it is as
// they are, and at the mode's own 25 % it has its own 12 %, with a straight line between those.
static inline float dualsense_speaker_main_gain(int mode, int main_pct, int duck_kind) {
    if (duck_kind == DS_DUCK_NONE) return 1.0f;
    const float g = (float)main_pct / 100.0f;
    if (mode != DS_SPEAKER_FOCUSED || duck_kind != DS_DUCK_SENSOR) return g;
    return g <= 0.25f ? g * (0.12f / 0.25f) : 0.12f + (g - 0.25f) * (0.88f / 0.75f);
}

// Weather -> rain intensity level (0 = off, 1 = light rain / sun shower, 2 = heavy / thunder rain).
static inline int dualsense_speaker_rain_for_state(uint8_t weather_type, bool active, bool focused,
                                                   bool interior, bool paused, bool in_event, bool cutscene_weather) {
    if (!active || !focused || interior || paused || in_event || cutscene_weather) return 0;
    if (weather_type == 3 || weather_type == 7) return 2;
    if (weather_type == 2 || weather_type == 8) return 1;
    return 0;
}

// ---- runtime integration ----
// Event-thread sync (called from vibration_update): updates mode/focus/headset guard, bow transition, lazy loader.
void dualsense_speaker_sync(SDL_Gamepad *pad, bool focused);
// True while the shared 4-ch USB audio stream should be open for the built-in speaker.
bool dualsense_speaker_want_stream(void);
// Called by dualsense_haptics.c whenever the 4-ch USB stream opens/closes or speaker eligibility changes.
void dualsense_speaker_set_stream_ready(bool ready);
// Current desired HID speaker routing state for vibration.c's rumble_worker.
bool dualsense_speaker_hid_state(int *vol);
// Audio-thread lock-free mixer: renders 48 kHz mono samples (350 Hz HPF + soft limiter) for Ch 1-2.
void dualsense_speaker_mix(float *out_mono, int frames);
// Called from music_volume.c when a DSP-ADPCM voice is acquired (checks coefficient hash, triggers cue). Not 0: the
// controller plays it too, for dualsense_speaker_duck_gain.
uint32_t dualsense_speaker_on_voice(const int16_t *coefs);
// Main-speaker ducking gain for an ADPCM voice hash (1.0f when Off, inactive, headset-blocked, or unmatched). played: what
// dualsense_speaker_on_voice answered for that voice.
float dualsense_speaker_duck_gain(uint64_t coef_hash, uint32_t played);
// Monotonic epoch bumped whenever ducking state changes (acquire load for music_voice_changed).
uint32_t dualsense_speaker_duck_epoch(void);
// Game/present-thread weather hook (called from weather_frame; returns immediately when speaker mode is Off).
void dualsense_speaker_weather_frame(void);
// Clean teardown on app exit (flushes speaker-off HID report and stops USB stream if active).
void dualsense_speaker_shutdown(void);
