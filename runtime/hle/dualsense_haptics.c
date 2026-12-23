// Controls > DualSense haptics (settings.h dualsense_haptics, #1676): the game's HD rumble on a wired DualSense's two
// actuators, with its own frequencies, in place of SDL's two emulated motors.
//
// Over USB the controller is also a sound card with four channels: 1 and 2 are its speaker and headphones, 3 and 4 move
// the left and right actuator. The game sends each side a low and a high band, a frequency and an amplitude for each
// (hle/vibration.c), and those two sines are what is played there; the first two channels stay silent. SDL's rumble has to
// be at zero meanwhile (its emulation mutes the actuators' sound), which vibration_update sees to. Over Bluetooth there is
// no such sound card: SDL's rumble as before.
#include <SDL3/SDL.h>
#include <math.h>
#include <string.h>

#include "../rt.h"
#include "../settings.h"
#include "../vibration.h"

#define RATE 48000
#define TAU 6.283185307179586f

static SDL_AudioStream *stream;
static SDL_AudioDeviceID device;
static uint64_t next_try;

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
    float buf[256 * 4], k = (float)g_settings.rumble_strength / 100.0f;
    VibrationValue v[2] = {vibration_get(handle[0]), vibration_get(handle[1])};
    while (need > 0) {
        int n = need / (int)(4 * sizeof *buf) + 1;
        if (n > 256) n = 256;
        for (int i = 0; i < n; i++) {
            buf[4 * i] = buf[4 * i + 1] = 0;
            for (int side = 0; side < 2; side++) {
                // (amplitudes follow in about 2 ms: a step would click)
                float x = osc(&o[side][0], band(v[side].low_frequency, 40, 626, 160), v[side].low_amplitude * k, 0.01f) +
                          osc(&o[side][1], band(v[side].high_frequency, 81, 1253, 320), v[side].high_amplitude * k, 0.01f);
                buf[4 * i + 2 + side] = x > 1 ? 1 : x < -1 ? -1 : x;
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
    if (!stream) return;
    SDL_DestroyAudioStream(stream);  // (and its device: SDL_OpenAudioDeviceStream's)
    stream = NULL, device = 0;
}

bool dualsense_haptics(SDL_Gamepad *pad) {
    bool want = pad && g_settings.dualsense_haptics && g_settings.rumble && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5 &&
                SDL_GetGamepadConnectionState(pad) != SDL_JOYSTICK_CONNECTION_WIRELESS;
    if (!want) {
        stop();
        next_try = 0;
        return false;
    }
    uint64_t now = SDL_GetTicks();
    if (now < next_try) return stream != NULL;
    next_try = now + 2000;  // (looked at again now and then: its sound card comes and goes with the cable)
    static bool audio;
    if (!audio) audio = SDL_InitSubSystem(SDL_INIT_AUDIO);
    SDL_AudioDeviceID id = audio ? find() : 0;
    if (stream && id == device) return true;
    stop();
    static int told;
    if (!id) {
        if (told != 1) told = 1, LOG("[input] DualSense haptics: no four-channel sound device of the controller (USB only)\n");
        return false;
    }
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 4, RATE};
    stream = SDL_OpenAudioDeviceStream(id, &spec, feed, NULL);
    if (stream && SDL_ResumeAudioStreamDevice(stream)) device = id;
    else stop();
    if (told != 2) told = 2, LOG("[input] DualSense haptics: %s\n", stream ? "on" : SDL_GetError());
    return stream != NULL;
}
