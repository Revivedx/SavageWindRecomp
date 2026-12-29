// Controls > DualSense haptics & speaker (settings.h dualsense_haptics, dualsense_speaker_mode, #1676): the game's HD
// rumble on a wired DualSense's two actuators, and/or handheld and tactile cues on its built-in speaker.
//
// Over USB the controller is also a sound card with four channels: 1 and 2 are its speaker and headphones, 3 and 4 move
// the left and right actuator. Both features share this single 48 kHz four-channel stream: when only haptics is enabled
// channels 1-2 stay silent; when only the speaker is enabled channels 3-4 stay silent and dualsense_haptics() returns
// false so SDL's legacy rumble keeps working. Over Bluetooth there is no such sound card: SDL's rumble as before.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>

#include "../dualsense_speaker.h"
#include "../rt.h"
#include "../settings.h"
#include "../vibration.h"

#define RATE 48000
#define TAU 6.283185307179586f

static SDL_AudioStream *stream;
static SDL_AudioDeviceID device;
static uint64_t next_try;
static atomic_bool hd_active;
static atomic_bool spk_active;

typedef struct { float phase, amp; } Osc;

static float osc(Osc *o, float freq, float amp, float slew) {
    o->amp += (amp - o->amp) * slew;
    o->phase += freq * (TAU / RATE);
    if (o->phase > TAU) o->phase -= TAU;
    return sinf(o->phase) * o->amp;
}

static float band(float f, float lo, float hi, float def) { return !isfinite(f) || f <= 0 ? def : f < lo ? lo : f > hi ? hi : f; }

static void SDLCALL feed(void *user, SDL_AudioStream *s, int need, int total) {
    (void)user, (void)total;
    static Osc o[2][2];
    static const uint32_t handle[2] = {3, 0x10003};  // (hid_vibration_handles: left, right)
    float buf[256 * 4], spk[256], k = (float)g_settings.rumble_strength / 100.0f;
    bool hd = atomic_load_explicit(&hd_active, memory_order_relaxed);
    bool spk_on = atomic_load_explicit(&spk_active, memory_order_relaxed);
    VibrationValue v[2] = {0};
    if (hd) v[0] = vibration_get(handle[0]), v[1] = vibration_get(handle[1]);
    while (need > 0) {
        int n = need / (int)(4 * sizeof *buf) + 1;
        if (n > 256) n = 256;
        if (spk_on) dualsense_speaker_mix(spk, n);
        for (int i = 0; i < n; i++) {
            // DualSense HID AudioControl 0x30 reads USB Ch 2 (FR); mirror mono bus to both Ch 1 and Ch 2.
            buf[4 * i] = buf[4 * i + 1] = spk_on ? spk[i] : 0;
            if (hd) {
                for (int side = 0; side < 2; side++) {
                    // (amplitudes follow in about 2 ms: a step would click)
                    float x = osc(&o[side][0], band(v[side].low_frequency, 40, 626, 160), v[side].low_amplitude * k, 0.01f) +
                              osc(&o[side][1], band(v[side].high_frequency, 81, 1253, 320), v[side].high_amplitude * k, 0.01f);
                    buf[4 * i + 2 + side] = x > 1 ? 1 : x < -1 ? -1 : x;
                }
            } else {
                o[0][0].amp = o[0][1].amp = o[1][0].amp = o[1][1].amp = 0;
                buf[4 * i + 2] = buf[4 * i + 3] = 0;
            }
        }
        int bytes = n * 4 * (int)sizeof *buf;
        SDL_PutAudioStreamData(s, buf, bytes);
        need -= bytes;
    }
}

static SDL_AudioDeviceID find(void) {
    int n = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n), found = 0;
    for (int i = 0; ids && i < n && !found; i++) {
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        SDL_AudioSpec spec;
        if (name && (strstr(name, "DualSense") || strstr(name, "Wireless Controller")) &&
            SDL_GetAudioDeviceFormat(ids[i], &spec, NULL) && spec.channels >= 4)
            found = ids[i];
    }
    SDL_free(ids);
    return found;
}

static void stop(void) {
    atomic_store_explicit(&hd_active, false, memory_order_relaxed);
    atomic_store_explicit(&spk_active, false, memory_order_relaxed);
    if (!stream) return;
    SDL_DestroyAudioStream(stream);  // (and its device: SDL_OpenAudioDeviceStream's)
    stream = NULL, device = 0;
}

void dualsense_haptics_stop(void) {
    stop();
    next_try = 0;
    dualsense_speaker_set_stream_ready(false);
}

bool dualsense_haptics(SDL_Gamepad *pad) {
    bool wired_ps5 = pad && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5 &&
                     SDL_GetGamepadConnectionState(pad) != SDL_JOYSTICK_CONNECTION_WIRELESS;
    bool want_hd = wired_ps5 && g_settings.dualsense_haptics && g_settings.rumble;
    bool want_spk = wired_ps5 && dualsense_speaker_want_stream();
    if (!want_hd && !want_spk) {
        stop();
        next_try = 0;
        dualsense_speaker_set_stream_ready(false);
        return false;
    }
    uint64_t now = SDL_GetTicks();
    if (now < next_try) {
        bool open = stream != NULL;
        atomic_store_explicit(&hd_active, want_hd && open, memory_order_relaxed);
        atomic_store_explicit(&spk_active, want_spk && open, memory_order_relaxed);
        dualsense_speaker_set_stream_ready(want_spk && open);
        return want_hd && open;
    }
    next_try = now + 2000;  // (looked at again now and then: its sound card comes and goes with the cable)
    static bool audio;
    if (!audio) audio = SDL_InitSubSystem(SDL_INIT_AUDIO);
    SDL_AudioDeviceID id = audio ? find() : 0;
    if (stream && id == device) {
        atomic_store_explicit(&hd_active, want_hd, memory_order_relaxed);
        atomic_store_explicit(&spk_active, want_spk, memory_order_relaxed);
        dualsense_speaker_set_stream_ready(want_spk);
        return want_hd;
    }
    stop();
    static int told;
    if (!id) {
        dualsense_speaker_set_stream_ready(false);
        if (told != 1) told = 1, LOG("[input] DualSense USB audio: no four-channel sound device of the controller (USB only)\n");
        return false;
    }
    atomic_store_explicit(&hd_active, want_hd, memory_order_relaxed);
    atomic_store_explicit(&spk_active, want_spk, memory_order_relaxed);
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 4, RATE};
    stream = SDL_OpenAudioDeviceStream(id, &spec, feed, NULL);
    if (stream && SDL_ResumeAudioStreamDevice(stream)) device = id;
    else stop();
    bool open = stream != NULL;
    dualsense_speaker_set_stream_ready(want_spk && open);
    if (told != 2) told = 2, LOG("[input] DualSense USB audio: %s\n", open ? "on" : SDL_GetError());
    return want_hd && open;
}
