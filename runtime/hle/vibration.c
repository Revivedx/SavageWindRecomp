// The SDK mixes its vibration nodes itself, then sends HID commands 201 / 206. SDL's two motors cannot reproduce
// HD rumble frequencies: use the strongest low / high band across the two device values instead.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <string.h>

#include "../dualsense_cinema.h"
#include "../dualsense_speaker.h"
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
static SDL_Gamepad *req_pad, *inflight_pad, *closing_pad, *failed_pad, *spk_active_pad;
static uint16_t req_low, req_high;
static int req_tension;
#define LED_NONE 0xFFFFFFFFu
static uint32_t req_led = LED_NONE;
static bool led_forget;  // (send the colour even if it is the last one: a controller was closed and its address may be the
                         //  next one's, or LED_AGAIN_MS)
static bool req_spk_on;
static int req_spk_vol;
static uint64_t req_seq, done_seq, pad_close_gen;
static bool worker_started;
static bool force_resync;

// Controls > Adaptive triggers & DualSense speaker: SDL sends a DualSense whatever is in its 47-byte output report
// (report 0x02 payload). Concurrent trigger updates/releases and speaker routing changes are merged into a single
// packet via dualsense_build_effect_report() so neither can overwrite an unsent update from the other.
static bool send_dualsense_effect(SDL_Gamepad *p, bool set_tension, int tension,
                                  bool set_speaker, bool spk_on, int spk_vol) {
    uint8_t r[47];
    dualsense_build_effect_report(r, set_tension, tension, set_speaker, spk_on, spk_vol);
    return SDL_SendGamepadEffect(p, r, sizeof r);
}

static void *rumble_worker(void *arg) {
    (void)arg;
    SDL_Gamepad *effect_pad = NULL;  // what the last DualSense effect packet went to
    int tension_sent = TENSION_NONE;
    uint32_t led_sent = LED_NONE;
    bool spk_sent_on = false;
    int spk_sent_vol = -1;
    uint64_t seen_close_gen = 0;
    pthread_mutex_lock(&rumble_lock);
    for (;;) {
        while (done_seq == req_seq || !req_pad) {
            if (!req_pad && done_seq < req_seq) {
                done_seq = req_seq;
                pthread_cond_broadcast(&rumble_done_cond);
            }
            pthread_cond_wait(&rumble_cond, &rumble_lock);
        }
        if (seen_close_gen != pad_close_gen) {
            effect_pad = NULL;
            tension_sent = TENSION_NONE;
            spk_sent_on = false;
            spk_sent_vol = -1;
            seen_close_gen = pad_close_gen;
        }
        SDL_Gamepad *p = req_pad;
        uint16_t lo = req_low, hi = req_high;
        int tension = req_tension;
        uint32_t led = req_led;
        if (led_forget) led_forget = false, led_sent = LED_NONE;
        bool spk_on = req_spk_on;
        int spk_vol = req_spk_vol;
        uint64_t seq = req_seq;
        inflight_pad = p;
        pthread_mutex_unlock(&rumble_lock);

        if (p != effect_pad) {
            effect_pad = p;
            tension_sent = TENSION_NONE;
            led_sent = LED_NONE;
            spk_sent_on = false;
            spk_sent_vol = -1;
        }
        if (led != led_sent && led != LED_NONE) SDL_SetGamepadLED(p, (Uint8)(led >> 16), (Uint8)(led >> 8), (Uint8)led);
        led_sent = led;
        bool need_tension = tension != tension_sent;
        bool need_speaker = spk_on != spk_sent_on || (spk_on && spk_vol != spk_sent_vol);
        if (need_tension || need_speaker) {
            static bool told;
            tension_sent = tension;
            spk_sent_on = spk_on;
            spk_sent_vol = spk_on ? spk_vol : -1;
            if (!send_dualsense_effect(p, need_tension, tension, need_speaker, spk_on, spk_vol) && !told) {
                told = true;
                LOG("[input] DualSense effect unavailable: %s\n", SDL_GetError());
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
        if (spk_sent_on && effect_pad == p) spk_active_pad = p;
        else if (!spk_sent_on && spk_active_pad == p) spk_active_pad = NULL;
        inflight_pad = NULL;
        if (seq > done_seq) done_seq = seq;
        pthread_cond_broadcast(&rumble_done_cond);
    }
    return NULL;
}

void vibration_pad_closed(SDL_Gamepad *gone) {
    if (!gone) return;
    pthread_mutex_lock(&rumble_lock);
    closing_pad = gone;
    if (req_pad == gone) {
        req_pad = NULL;
        if (inflight_pad != gone) done_seq = req_seq;
    }
    led_forget = true;
    while (inflight_pad == gone) pthread_cond_wait(&rumble_done_cond, &rumble_lock);
    if (!req_pad && done_seq < req_seq) done_seq = req_seq;
    if (spk_active_pad == gone) spk_active_pad = NULL;
    if (failed_pad == gone) failed_pad = NULL;
    pad_close_gen++;
    force_resync = true;
    if (closing_pad == gone) closing_pad = NULL;
    pthread_cond_broadcast(&rumble_done_cond);
    pthread_mutex_unlock(&rumble_lock);
}

void vibration_flush(void) {
    pthread_mutex_lock(&rumble_lock);
    while (done_seq < req_seq || inflight_pad != NULL) pthread_cond_wait(&rumble_done_cond, &rumble_lock);
    pthread_mutex_unlock(&rumble_lock);
}

void vibration_speaker_off(void) {
    pthread_mutex_lock(&rumble_lock);
    force_resync = true;
    while (done_seq < req_seq || inflight_pad != NULL) pthread_cond_wait(&rumble_done_cond, &rumble_lock);
    if (worker_started && spk_active_pad && spk_active_pad != closing_pad) {
        req_pad = spk_active_pad;
        req_low = 0;
        req_high = 0;
        req_tension = TENSION_NONE;
        req_spk_on = false;
        req_spk_vol = 0;
        uint64_t off_seq = ++req_seq;
        pthread_cond_signal(&rumble_cond);
        while (done_seq < off_seq) pthread_cond_wait(&rumble_done_cond, &rumble_lock);
    }
    pthread_mutex_unlock(&rumble_lock);
}

// Controls > DualSense lightbar: the colour for Link's health on a DualSense or a DualShock 4, 0xRRGGBB. LED_NONE: leave the
// light alone. Turned off while it was lit: SDL's own blue of the first player again.
static uint32_t lightbar_colour(SDL_Gamepad *pad, bool focused) {
    static SDL_Gamepad *lit;
    static uint32_t last = LED_NONE;
    if (pad != lit) lit = NULL, last = LED_NONE;
    if (!g_settings.dualsense_lightbar) return lit ? 0x000040 : LED_NONE;
    if (!focused) return last;
    SDL_GamepadType t = SDL_GetGamepadType(pad);
    if (t != SDL_GAMEPAD_TYPE_PS5 && t != SDL_GAMEPAD_TYPE_PS4) return LED_NONE;
    extern bool link_health_read(int *cur_q, int *max_q);
    int cur = 0, max = 0;
    last = 0x0078C8;  // (Sheikah cyan until the health is known)
    if (link_health_read(&cur, &max)) {
        float frac = (float)cur / (float)max;
        last = frac >= 0.6f ? 0x00B428 : frac >= 0.3f ? 0xDC9600 : 0xDC1414;
    }
    lit = pad;
    return last;
}

// Steam, open beside the game, sets its own colour about a second after a controller connects, and ours, sent only when it
// changes, stayed under it until Link's health changed (#1676). So it is sent once more, this long after a controller
// connects or becomes the one in use: past the 5 s in which SDL drops a colour it has just sent (SDL_LED_MIN_REPEAT_MS).
// Once only: a program that keeps setting its own would take turns with us.
#define LED_AGAIN_MS 6000

void vibration_update(SDL_Gamepad *pad, bool focused, int tension) {
    static SDL_Gamepad *last_pad;
    static uint16_t last_low, last_high;
    static uint64_t last_ms;
    static int last_tension;
    static uint32_t last_led = LED_NONE;
    static uint64_t led_again_at;  // (0: sent again already)
    static bool last_spk_on;
    static int last_spk_vol;
    if (!pad || !focused || !g_settings.rumble) vibration_clear();
    bool resync = false;
    pthread_mutex_lock(&rumble_lock);
    if (force_resync) resync = true, force_resync = false;
    pthread_mutex_unlock(&rumble_lock);
    bool changed = pad != last_pad || resync;
    if (changed) {
        last_pad = pad;
        last_low = last_high = 0;
        last_ms = 0;
        last_tension = TENSION_NONE;
        last_led = LED_NONE;
        last_spk_on = false;
        last_spk_vol = -1;
    }
    dualsense_speaker_sync(pad, focused);
    bool haptics = dualsense_haptics(pad);
    dualsense_cinema_sync(haptics, focused && pad != NULL);
    int spk_vol = 0;
    bool spk_on = dualsense_speaker_hid_state(&spk_vol);
    if (!pad) return;
    uint32_t led = lightbar_colour(pad, focused);
    bool is_ps5 = SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5;
    if (!focused || !g_settings.adaptive_triggers || !is_ps5) tension = TENSION_NONE;
    if (!focused || !is_ps5) spk_on = false, spk_vol = 0;
    pthread_mutex_lock(&lock);
    float scale = (float)g_settings.rumble_strength / 100.0f;
    uint16_t low = focused && permitted && g_settings.rumble ? (uint16_t)lroundf(fmaxf(values[0].low_amplitude, values[1].low_amplitude) * scale * 65535) : 0;
    uint16_t high = focused && permitted && g_settings.rumble ? (uint16_t)lroundf(fmaxf(values[0].high_amplitude, values[1].high_amplitude) * scale * 65535) : 0;
    pthread_mutex_unlock(&lock);
    if (haptics) low = high = 0;
    uint64_t now = SDL_GetTicks();
    if (changed) led_again_at = now + LED_AGAIN_MS;
    bool led_again = led_again_at && now >= led_again_at && focused;
    if (led_again) led_again_at = 0, led_again = g_settings.dualsense_lightbar && led != LED_NONE;
    bool spk_changed = spk_on != last_spk_on || (spk_on && spk_vol != last_spk_vol);
    // A short lease stops the motors if the event loop stalls; refresh unchanged effects while it is alive.
    if (!changed && !spk_changed && !led_again && tension == last_tension && led == last_led && low == last_low && high == last_high && (!(low || high) || now - last_ms < 50)) return;
    static int nlog;  // (SAVAGEWIND_MOTION_LOG: rumble going on and off, next to the sensor stream's health - a
                      // controller might change its sensor reports once it rumbles, #220)
    if (!(low || high) != !(last_low || last_high) && ENV("SAVAGEWIND_MOTION_LOG") && nlog < 200) {
        nlog++;
        LOG("[motion] rumble %s\n", low || high ? "on" : "off");
    }
    last_low = low;
    last_tension = tension;
    last_led = led;
    last_high = high;
    last_spk_on = spk_on;
    last_spk_vol = spk_on ? spk_vol : -1;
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
        req_led = led;
        if (led_again) led_forget = true;
        req_spk_on = spk_on;
        req_spk_vol = spk_vol;
        req_seq++;
        pthread_cond_signal(&rumble_cond);
    }
    pthread_mutex_unlock(&rumble_lock);
}
