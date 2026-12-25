// The SDK mixes its vibration nodes itself, then sends HID commands 201 / 206. SDL's two motors cannot reproduce
// HD rumble frequencies: use the strongest low / high band across the two device values instead.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <string.h>

#include "../hle.h"
#include "../vibration.h"
#include "../settings.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static VibrationValue values[2] = {{0, 160, 0, 320}, {0, 160, 0, 320}};
static bool permitted = true;

// These are the handles returned by hid_vibration_handles (input.c), for our one player or handheld mode.
static int device(uint32_t handle) {
    uint32_t id = (handle >> 8) & 0xff;
    return (handle & 0xfffe00ffu) == 3 && (id == 0 || id == 0x20) ? (int)((handle >> 16) & 1) : -1;
}

static float amplitude(float a) { return !isfinite(a) || a < 0 ? 0 : a > 1 ? 1 : a; }

void vibration_send(uint32_t handle, const VibrationValue *value) {
    int i = device(handle);
    if (i < 0) return;
    pthread_mutex_lock(&lock);
    if (permitted && g_settings.rumble) {
        VibrationValue previous = values[i];
        values[i] = *value;
        values[i].low_amplitude = amplitude(value->low_amplitude);
        values[i].high_amplitude = amplitude(value->high_amplitude);
        if ((previous.low_amplitude != values[i].low_amplitude || previous.high_amplitude != values[i].high_amplitude) &&
            getenv("SAVAGEWIND_VIBRATION"))
            LOG("[vibration] handle %#x low %.3f high %.3f\n", handle, values[i].low_amplitude, values[i].high_amplitude);
    }
    pthread_mutex_unlock(&lock);
}

VibrationValue vibration_get(uint32_t handle) {
    VibrationValue v = {0, 160, 0, 320};
    int i = device(handle);
    pthread_mutex_lock(&lock);
    if (i >= 0 && permitted && g_settings.rumble) v = values[i];
    pthread_mutex_unlock(&lock);
    return v;
}

void vibration_clear(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 2; i++) values[i] = (VibrationValue){0, 160, 0, 320};
    pthread_mutex_unlock(&lock);
}

void vibration_permit(bool allow) {
    pthread_mutex_lock(&lock);
    permitted = allow;
    if (!allow) memset(values, 0, sizeof values);
    pthread_mutex_unlock(&lock);
}

bool vibration_permitted(void) {
    pthread_mutex_lock(&lock);
    bool allow = permitted;
    pthread_mutex_unlock(&lock);
    return allow;
}

RT_ON_RESET(vibration_reset) {
    vibration_clear();
    vibration_permit(true);
}

static pthread_mutex_t rumble_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rumble_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t rumble_done_cond = PTHREAD_COND_INITIALIZER;
static SDL_Gamepad *req_pad, *inflight_pad, *failed_pad;
static uint16_t req_low, req_high;
static int req_tension;
static uint64_t req_seq, done_seq;
static bool worker_started;

// Controls > Adaptive triggers: the trigger that draws the bow gets heavier like a string, on a DualSense. SDL sends a
// DualSense whatever is in its output report (47 bytes); the two bits set in the first one say only the triggers' 11
// bytes each count, so the motors and the light stay as they are. A trigger's bytes: 0x05, no effect; 0x21, resistance
// by zones: a bit for each of the ten zones of its travel, then 3 bits each for their strength less one.
// The resistance starts at the seventh zone. The game sees the trigger down from half way, so pushed back to where the
// resistance ends it is still down: a tired finger doesn't shoot.
static bool send_tension(SDL_Gamepad *p, int which) {
    static const uint8_t strength[10] = {0, 0, 0, 0, 0, 0, 3, 4, 6, 8};
    uint8_t r[47] = {0x04 | 0x08};
    uint8_t *right = r + 10, *left = r + 21;
    right[0] = left[0] = 0x05;
    if (which != TENSION_NONE) {
        uint8_t *t = which == TENSION_LEFT ? left : right;
        uint32_t zones = 0, bits = 0;
        for (int i = 0; i < 10; i++)
            if (strength[i]) zones |= 1u << i, bits |= (uint32_t)(strength[i] - 1) << (3 * i);
        t[0] = 0x21;
        t[1] = (uint8_t)zones, t[2] = (uint8_t)(zones >> 8);
        for (int i = 0; i < 4; i++) t[3 + i] = (uint8_t)(bits >> (8 * i));
    }
    return SDL_SendGamepadEffect(p, r, sizeof r);
}

static void *rumble_worker(void *arg) {
    (void)arg;
    SDL_Gamepad *tension_pad = NULL;  // what the last tension went to
    int tension_sent = TENSION_NONE;
    pthread_mutex_lock(&rumble_lock);
    for (;;) {
        while (done_seq == req_seq || !req_pad) {
            if (!req_pad && done_seq < req_seq) {
                done_seq = req_seq;
                pthread_cond_broadcast(&rumble_done_cond);
            }
            pthread_cond_wait(&rumble_cond, &rumble_lock);
        }
        SDL_Gamepad *p = req_pad;
        uint16_t lo = req_low, hi = req_high;
        int tension = req_tension;
        uint64_t seq = req_seq;
        inflight_pad = p;
        pthread_mutex_unlock(&rumble_lock);

        if (p != tension_pad) tension_pad = p, tension_sent = TENSION_NONE;
        if (tension != tension_sent) {
            static bool told;
            tension_sent = tension;
            if (!send_tension(p, tension) && !told) {
                told = true;
                LOG("[input] adaptive triggers unavailable: %s\n", SDL_GetError());
            }
        }
        if (!SDL_RumbleGamepad(p, lo, hi, 100)) {
            pthread_mutex_lock(&rumble_lock);
            if (failed_pad != p) {
                failed_pad = p;
                LOG("[input] controller rumble unavailable: %s\n", SDL_GetError());
            }
            pthread_mutex_unlock(&rumble_lock);
        }

        pthread_mutex_lock(&rumble_lock);
        inflight_pad = NULL;
        if (seq > done_seq) done_seq = seq;
        pthread_cond_broadcast(&rumble_done_cond);
    }
    return NULL;
}

void vibration_pad_closed(SDL_Gamepad *gone) {
    if (!gone) return;
    pthread_mutex_lock(&rumble_lock);
    if (req_pad == gone) {
        req_pad = NULL;
        done_seq = req_seq;
    }
    if (failed_pad == gone) failed_pad = NULL;
    while (inflight_pad == gone) pthread_cond_wait(&rumble_done_cond, &rumble_lock);
    pthread_mutex_unlock(&rumble_lock);
}

void vibration_flush(void) {
    pthread_mutex_lock(&rumble_lock);
    while (done_seq < req_seq) pthread_cond_wait(&rumble_done_cond, &rumble_lock);
    pthread_mutex_unlock(&rumble_lock);
}

static void lightbar_update(SDL_Gamepad *pad, bool focused) {
    static SDL_Gamepad *led_pad;
    static uint8_t led_r, led_g, led_b;
    static bool led_active;
    if (!g_settings.dualsense_lightbar) {
        if (led_active && led_pad) SDL_SetGamepadLED(led_pad, 0, 0, 0);
        led_active = false;
        led_pad = NULL;
        return;
    }
    if (!pad || !focused) return;
    SDL_GamepadType t = SDL_GetGamepadType(pad);
    if (t != SDL_GAMEPAD_TYPE_PS5 && t != SDL_GAMEPAD_TYPE_PS4) return;
    extern bool link_health_read(int *cur_q, int *max_q);
    int cur = 0, max = 0;
    uint8_t r = 0, g = 120, b = 200;  // Sheikah cyan before health is known
    if (link_health_read(&cur, &max) && max > 0) {
        float frac = (float)cur / (float)max;
        if (frac >= 0.6f) { r = 0; g = 180; b = 40; }
        else if (frac >= 0.3f) { r = 220; g = 150; b = 0; }
        else { r = 220; g = 20; b = 20; }
    }
    if (!led_active || pad != led_pad || r != led_r || g != led_g || b != led_b) {
        SDL_SetGamepadLED(pad, r, g, b);
        led_pad = pad;
        led_r = r; led_g = g; led_b = b;
        led_active = true;
    }
}

void vibration_update(SDL_Gamepad *pad, bool focused, int tension) {
    static SDL_Gamepad *last_pad;
    static uint16_t last_low, last_high;
    static uint64_t last_ms;
    static int last_tension;
    if (!pad || !focused || !g_settings.rumble) vibration_clear();
    bool changed = pad != last_pad;
    if (changed) {
        last_pad = pad;
        last_low = last_high = 0;
        last_ms = 0;
        last_tension = TENSION_NONE;
    }
    bool haptics = dualsense_haptics(pad);
    if (!pad) return;
    lightbar_update(pad, focused);
    if (!focused || !g_settings.adaptive_triggers || SDL_GetGamepadType(pad) != SDL_GAMEPAD_TYPE_PS5) tension = TENSION_NONE;
    pthread_mutex_lock(&lock);
    float scale = (float)g_settings.rumble_strength / 100.0f;
    uint16_t low = focused && permitted && g_settings.rumble ? (uint16_t)lroundf(fmaxf(values[0].low_amplitude, values[1].low_amplitude) * scale * 65535) : 0;
    uint16_t high = focused && permitted && g_settings.rumble ? (uint16_t)lroundf(fmaxf(values[0].high_amplitude, values[1].high_amplitude) * scale * 65535) : 0;
    pthread_mutex_unlock(&lock);
    if (haptics) low = high = 0;
    uint64_t now = SDL_GetTicks();
    // A short lease stops the motors if the event loop stalls; refresh unchanged effects while it is alive.
    if (!changed && tension == last_tension && low == last_low && high == last_high && (!(low || high) || now - last_ms < 50)) return;
    static int nlog;  // (SAVAGEWIND_MOTION_LOG: rumble going on and off, next to the sensor stream's health - a
                      // controller might change its sensor reports once it rumbles, #220)
    if (!(low || high) != !(last_low || last_high) && ENV("SAVAGEWIND_MOTION_LOG") && nlog < 200) {
        nlog++;
        LOG("[motion] rumble %s\n", low || high ? "on" : "off");
    }
    last_low = low;
    last_tension = tension;
    last_high = high;
    last_ms = now;
    // SDL_RumbleGamepad can block on Bluetooth HID writes (e.g. DualSense on Windows); run it off the event thread
    // and coalesce in-flight updates to the latest request.
    pthread_mutex_lock(&rumble_lock);
    if (!worker_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, rumble_worker, NULL) == 0) {
            pthread_detach(t);
            worker_started = true;
        }
    }
    if (worker_started) {
        req_pad = pad;
        req_low = low;
        req_high = high;
        req_tension = tension;
        req_seq++;
        pthread_cond_signal(&rumble_cond);
    }
    pthread_mutex_unlock(&rumble_lock);
}
