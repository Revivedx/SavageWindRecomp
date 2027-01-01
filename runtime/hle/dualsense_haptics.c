// Controls > DualSense haptics & speaker (settings.h dualsense_haptics, dualsense_speaker_mode, #1676): the game's HD
// rumble on a DualSense's two actuators, and (over USB) handheld and tactile cues on its built-in speaker.
//
// Over USB the controller is also a sound card with four channels: 1 and 2 are its speaker and headphones, 3 and 4 move
// the left and right actuator. Both features share this single 48 kHz four-channel stream: when only haptics is enabled
// channels 1-2 stay silent; when only the speaker is enabled channels 3-4 stay silent and dualsense_haptics() returns
// false so SDL's legacy rumble keeps working.
//
// Over Bluetooth there is no such sound card, so a dedicated background worker streams the same two-band HD rumble
// waveform as 3 kHz signed 8-bit PCM inside 142-byte CRC32-verified HID output report 0x32 packets (32 stereo frames
// per 10.67 ms tick), stopping transmissions once idle. Device discovery, probe writes, streaming and close all run off
// the window's event thread; normal SDL rumble stays active until a Bluetooth 0x32 write actually succeeds, and
// failures back off exponentially (5 s -> 60 s).
//
// Packet framing (bt_crc_step, bt_s8, bt_build_report) is adapted from Pedro-Cesar-Rocha/rx580-SavageWindRecomp (MIT),
// implementing the Sony DualSense Bluetooth HID output report 0x32 wire format documented by SAxense
// (https://apps.sdore.me/SAxense) and ds5-bt-haptics / DS5Dongle (no MPL-2.0 source code copied; see docs/third-party.md).
#include <SDL3/SDL.h>
#include <SDL3/SDL_hidapi.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "../dualsense_cinema.h"
#include "../dualsense_device.h"
#include "../dualsense_speaker.h"
#include "../platform.h"
#include "../rt.h"
#include "../settings.h"
#include "../vibration.h"

#define RATE 48000
#define BT_RATE 3000
#define BT_FRAMES 32
#define BT_REPORT 142
#define BT_PERIOD_NS 10666667ull
#define BT_QUIET_LIMIT 48
#define BT_FALLBACK_FAILS 4
#define BT_MAX_FAILS 8
#define BT_BACKOFF_MIN_MS 5000ull
#define BT_BACKOFF_MAX_MS 60000ull
#define TAU 6.283185307179586f

static SDL_AudioStream *stream;
static SDL_AudioDeviceID device;
static uint64_t next_try;
static atomic_bool hd_active;
static atomic_bool spk_active;

typedef struct { float phase, amp; } Osc;
// Separate oscillator and cinema-reader state per transport so USB and Bluetooth never contend or require blocking joins on handoff.
static Osc usb_osc[2][2];
static Osc bt_osc[2][2];
static DsCinemaReader usb_cinema;
static DsCinemaReader bt_cinema;

static float osc_step(Osc *o, float freq, float amp, float slew, float rate) {
    o->amp += (amp - o->amp) * slew;
    o->phase += freq * (TAU / rate);
    if (o->phase > TAU) o->phase -= TAU;
    return sinf(o->phase) * o->amp;
}

static float band(float f, float lo, float hi, float def) { return !isfinite(f) || f <= 0 ? def : f < lo ? lo : f > hi ? hi : f; }

static void synth_vcm(Osc osc[2][2], DsCinemaReader *cinema, float *l, float *r, int n, float rate) {
    static const uint32_t handle[2] = {3, 0x10003};  // (hid_vibration_handles: left, right)
    float k = (float)g_settings.rumble_strength / 100.0f;
    float slew = 1.0f - expf(-1.0f / (rate * 0.002f));  // ~2 ms amplitude slew at both 48 kHz and 3 kHz
    float top = rate * 0.45f;
    VibrationValue v[2] = {vibration_get(handle[0]), vibration_get(handle[1])};
    float native_amp = 0.0f;
    for (int side = 0; side < 2; side++) {
        if (v[side].low_amplitude > native_amp) native_amp = v[side].low_amplitude;
        if (v[side].high_amplitude > native_amp) native_amp = v[side].high_amplitude;
    }
    for (int i = 0; i < n; i++) {
        for (int side = 0; side < 2; side++) {
            float lo_f = band(v[side].low_frequency, 40.0f, fminf(626.0f, top), 160.0f);
            float hi_f = band(v[side].high_frequency, 81.0f, fminf(1253.0f, top), 320.0f);
            float x = osc_step(&osc[side][0], lo_f, v[side].low_amplitude * k, slew, rate) +
                      osc_step(&osc[side][1], hi_f, v[side].high_amplitude * k, slew, rate);
            (side ? r : l)[i] = x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x;
        }
    }
    dualsense_cinema_mix(cinema, l, r, n, rate, k, native_amp);
}

static void SDLCALL feed(void *user, SDL_AudioStream *s, int need, int total) {
    (void)user, (void)total;
    float buf[256 * 4], spk[256], l[256], r[256];
    bool hd = atomic_load_explicit(&hd_active, memory_order_relaxed);
    bool spk_on = atomic_load_explicit(&spk_active, memory_order_relaxed);
    while (need > 0) {
        int n = need / (int)(4 * sizeof *buf) + 1;
        if (n > 256) n = 256;
        if (spk_on) dualsense_speaker_mix(spk, n);
        if (hd) synth_vcm(usb_osc, &usb_cinema, l, r, n, (float)RATE);
        else { memset(usb_osc, 0, sizeof usb_osc); memset(&usb_cinema, 0, sizeof usb_cinema); }
        for (int i = 0; i < n; i++) {
            // DualSense HID AudioControl 0x30 reads USB Ch 2 (FR); mirror mono bus to both Ch 1 and Ch 2.
            buf[4 * i] = buf[4 * i + 1] = spk_on ? spk[i] : 0;
            buf[4 * i + 2] = hd ? l[i] : 0;
            buf[4 * i + 3] = hd ? r[i] : 0;
        }
        int bytes = n * 4 * (int)sizeof *buf;
        SDL_PutAudioStreamData(s, buf, bytes);
        need -= bytes;
    }
}

static void stop_usb(void) {
    atomic_store_explicit(&hd_active, false, memory_order_relaxed);
    atomic_store_explicit(&spk_active, false, memory_order_relaxed);
    if (!stream) return;
    SDL_DestroyAudioStream(stream);  // (and its device: SDL_OpenAudioDeviceStream's)
    stream = NULL, device = 0;
}

// ------------------------------------------------------------------ Bluetooth 0x32 3 kHz HID haptics (async worker)
static uint32_t bt_crc_table[256];

static uint32_t bt_crc_step(uint32_t c, const uint8_t *p, size_t n) {
    if (!bt_crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t x = i;
            for (int k = 0; k < 8; k++) x = (x & 1) ? (0xEDB88320u ^ (x >> 1)) : (x >> 1);
            bt_crc_table[i] = x;
        }
    for (size_t i = 0; i < n; i++) c = bt_crc_table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c;
}

static int8_t bt_s8(float v, uint32_t *rng) {
    *rng = (*rng) * 1664525u + 1013904223u;
    float a = (float)((*rng >> 16) & 0xff) / 256.0f;
    float b = (float)(*rng >> 24) / 256.0f;
    int x = v == 0.0f ? 0 : (int)lrintf(v * 127.0f + (a - b));
    return (int8_t)(x > 127 ? 127 : x < -128 ? -128 : x);
}

static void bt_build_report(uint8_t rep[BT_REPORT], const float l[BT_FRAMES], const float r[BT_FRAMES],
                            unsigned seq, unsigned counter, uint32_t *rng) {
    memset(rep, 0, BT_REPORT);
    rep[0] = 0x32;
    rep[1] = (uint8_t)((seq & 15u) << 4);
    rep[2] = 0x91;
    rep[3] = 4;
    rep[4] = 0x66;
    rep[5] = 48;
    rep[6] = 48;
    rep[7] = (uint8_t)counter;
    rep[8] = 0x92;
    rep[9] = BT_FRAMES * 2;
    uint8_t *smp = rep + 10;
    for (int i = 0; i < BT_FRAMES; i++) {
        smp[2 * i] = (uint8_t)bt_s8(l[i], rng);
        smp[2 * i + 1] = (uint8_t)bt_s8(r[i], rng);
    }
    static const uint8_t header = 0xA2;
    uint32_t crc = ~bt_crc_step(bt_crc_step(0xFFFFFFFFu, &header, 1), rep, BT_REPORT - 4);
    rep[BT_REPORT - 4] = (uint8_t)crc;
    rep[BT_REPORT - 3] = (uint8_t)(crc >> 8);
    rep[BT_REPORT - 2] = (uint8_t)(crc >> 16);
    rep[BT_REPORT - 1] = (uint8_t)(crc >> 24);
}

static void bt_norm_serial_ascii(const char *src, char *dst, size_t cap) {
    if (!cap) return;
    size_t n = 0;
    for (; src && *src && n + 1 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == ':' || c == '-' || c == ' ' || c == '\t') continue;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        dst[n++] = (char)c;
    }
    dst[n] = '\0';
}

static void bt_norm_serial_wide(const wchar_t *src, char *dst, size_t cap) {
    if (!cap) return;
    size_t n = 0;
    for (; src && *src && n + 1 < cap; src++) {
        wchar_t c = *src;
        if (c == L':' || c == L'-' || c == L' ' || c == L'\t') continue;
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        if (c > 0 && c < 128) dst[n++] = (char)c;
    }
    dst[n] = '\0';
}

typedef struct {
    SDL_Gamepad *pad;  // opaque token for change detection; never dereferenced on the worker thread
    char path[512];
    char serial[128];  // normalized lowercase serial without ':'/'-'
    unsigned short vid, pid;
} BtTarget;

static bool bt_target_same(const BtTarget *a, const BtTarget *b) {
    return a->pad == b->pad && a->vid == b->vid && a->pid == b->pid &&
           !strcmp(a->path, b->path) && !strcmp(a->serial, b->serial);
}

// Worker thread only: opens this exact controller's Bluetooth HID handle without ever picking another player's pad.
static SDL_hid_device *bt_open_target(const BtTarget *t) {
    SDL_hid_init();
    if (t->path[0]) {
        SDL_hid_device *d = SDL_hid_open_path(t->path);
        if (d) return d;
    }
    // Never fall back to an arbitrary Bluetooth DualSense if serial is unavailable: a second player's pad could be picked.
    if (!t->serial[0]) return NULL;
    unsigned short vid = t->vid ? t->vid : 0x054c;
    unsigned short pids[2] = {t->pid ? t->pid : 0x0ce6, t->pid ? 0 : 0x0df2};
    SDL_hid_device *d = NULL;
    for (int k = 0; k < 2 && pids[k] && !d; k++) {
        SDL_hid_device_info *all = SDL_hid_enumerate(vid, pids[k]);
        for (SDL_hid_device_info *i = all; i && !d; i = i->next) {
            if (i->bus_type != SDL_HID_API_BUS_BLUETOOTH || !i->path || !i->serial_number) continue;
            char norm[128];
            bt_norm_serial_wide(i->serial_number, norm, sizeof norm);
            if (norm[0] && !strcmp(norm, t->serial)) d = SDL_hid_open_path(i->path);
        }
        SDL_hid_free_enumeration(all);
    }
    return d;
}

static pthread_mutex_t bt_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bt_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t bt_state_cond = PTHREAD_COND_INITIALIZER;
static bool bt_worker_started;
static bool bt_worker_idle = true;
static bool bt_try_pending;
static BtTarget bt_target;
static uint64_t bt_backoff_ms = BT_BACKOFF_MIN_MS;
static uint64_t bt_retry_at_ms;
static _Atomic bool bt_want;
static _Atomic bool bt_confirmed;
static _Atomic uint64_t bt_req_gen;
static _Atomic uint64_t bt_active_gen;

static void bt_note_failure_locked(uint64_t my_gen) {
    if (atomic_load_explicit(&bt_req_gen, memory_order_acquire) == my_gen &&
        atomic_load_explicit(&bt_want, memory_order_acquire)) {
        uint64_t delay = bt_backoff_ms ? bt_backoff_ms : BT_BACKOFF_MIN_MS;
        bt_retry_at_ms = SDL_GetTicks() + delay;
        bt_backoff_ms = delay < BT_BACKOFF_MAX_MS / 2 ? delay * 2 : BT_BACKOFF_MAX_MS;
    }
}

static void *bt_worker(void *arg) {
    (void)arg;
    uint8_t rep[BT_REPORT];
    float l[BT_FRAMES], r[BT_FRAMES];
    float zeros[BT_FRAMES] = {0};
    for (;;) {
        BtTarget req;
        uint64_t my_gen;
        pthread_mutex_lock(&bt_lock);
        while (!atomic_load_explicit(&bt_want, memory_order_relaxed) || !bt_try_pending) {
            bt_worker_idle = true;
            pthread_cond_broadcast(&bt_state_cond);
            pthread_cond_wait(&bt_cond, &bt_lock);
        }
        bt_try_pending = false;
        bt_worker_idle = false;
        req = bt_target;
        my_gen = atomic_load_explicit(&bt_req_gen, memory_order_acquire);
        pthread_mutex_unlock(&bt_lock);

        SDL_hid_device *dev = bt_open_target(&req);
        if (!dev) {
            static uint64_t logged_gen = UINT64_MAX;
            if (logged_gen != my_gen) {
                logged_gen = my_gen;
                LOG("[input] DualSense Bluetooth HID unavailable (using SDL rumble): %s\n", SDL_GetError());
            }
            pthread_mutex_lock(&bt_lock);
            bt_note_failure_locked(my_gen);
            pthread_mutex_unlock(&bt_lock);
            continue;
        }

        // Probe with one silent 0x32 report BEFORE marking HD haptics active: if another app holds exclusive write
        // access (SDL opened a read-only handle on Windows), normal SDL rumble stays uninterrupted.
        uint32_t rng = 0x6b43a9b5u;
        unsigned seq = 0, counter = 0;
        bt_build_report(rep, zeros, zeros, seq++, counter++, &rng);
        if (SDL_hid_write(dev, rep, sizeof rep) < 0) {
            static uint64_t logged_probe_gen = UINT64_MAX;
            if (logged_probe_gen != my_gen) {
                logged_probe_gen = my_gen;
                LOG("[input] DualSense Bluetooth haptics write denied (using SDL rumble): %s\n", SDL_GetError());
            }
            SDL_hid_close(dev);
            pthread_mutex_lock(&bt_lock);
            bt_note_failure_locked(my_gen);
            pthread_mutex_unlock(&bt_lock);
            continue;
        }

        bool still_wanted = false;
        pthread_mutex_lock(&bt_lock);
        if (atomic_load_explicit(&bt_want, memory_order_acquire) &&
            atomic_load_explicit(&bt_req_gen, memory_order_acquire) == my_gen) {
            memset(bt_osc, 0, sizeof bt_osc);
            memset(&bt_cinema, 0, sizeof bt_cinema);
            bt_backoff_ms = BT_BACKOFF_MIN_MS;
            bt_retry_at_ms = 0;
            atomic_store_explicit(&bt_active_gen, my_gen, memory_order_release);
            atomic_store_explicit(&bt_confirmed, true, memory_order_release);
            pthread_cond_broadcast(&bt_state_cond);
            still_wanted = true;
        }
        pthread_mutex_unlock(&bt_lock);
        if (!still_wanted) {
            SDL_hid_close(dev);
            continue;
        }

        LOG("[input] DualSense haptics over Bluetooth: on (report 0x32, 3 kHz)\n");
        unsigned quiet = 1, fails = 0;  // (probe packet was silent)
        bool failed_out = false;
        uint64_t next = plat_now_ns() + BT_PERIOD_NS;
        while (atomic_load_explicit(&bt_want, memory_order_acquire) &&
               atomic_load_explicit(&bt_req_gen, memory_order_acquire) == my_gen) {
            synth_vcm(bt_osc, &bt_cinema, l, r, BT_FRAMES, (float)BT_RATE);
            bool silent = true;
            for (int i = 0; i < BT_FRAMES && silent; i++)
                silent = fabsf(l[i]) < 1.0f / 256.0f && fabsf(r[i]) < 1.0f / 256.0f;
            quiet = silent ? quiet + 1 : 0;
            if (quiet < BT_QUIET_LIMIT) {
                bt_build_report(rep, l, r, seq++, counter++, &rng);
                if (SDL_hid_write(dev, rep, sizeof rep) < 0) {
                    if (!fails++) LOG("[input] DualSense Bluetooth haptics write failed: %s\n", SDL_GetError());
                    if (fails == BT_FALLBACK_FAILS) {
                        pthread_mutex_lock(&bt_lock);
                        atomic_store_explicit(&bt_confirmed, false, memory_order_release);
                        pthread_cond_broadcast(&bt_state_cond);
                        pthread_mutex_unlock(&bt_lock);
                    }
                    if (fails >= BT_MAX_FAILS) {
                        failed_out = true;
                        break;
                    }
                } else if (fails) {
                    bool was_dropped = fails >= BT_FALLBACK_FAILS;
                    fails = 0;
                    if (was_dropped) {
                        pthread_mutex_lock(&bt_lock);
                        if (atomic_load_explicit(&bt_want, memory_order_acquire) &&
                            atomic_load_explicit(&bt_req_gen, memory_order_acquire) == my_gen) {
                            atomic_store_explicit(&bt_confirmed, true, memory_order_release);
                            pthread_cond_broadcast(&bt_state_cond);
                        }
                        pthread_mutex_unlock(&bt_lock);
                    }
                }
            }
            if (!atomic_load_explicit(&bt_want, memory_order_acquire) ||
                atomic_load_explicit(&bt_req_gen, memory_order_acquire) != my_gen)
                break;
            uint64_t now = plat_now_ns();
            if (now > next + 50000000ull) next = now;
            else plat_wait_until_ns(next);
            next += BT_PERIOD_NS;
        }

        atomic_store_explicit(&bt_confirmed, false, memory_order_release);
        SDL_hid_close(dev);
        LOG("[input] DualSense haptics over Bluetooth: off\n");
        if (failed_out) {
            pthread_mutex_lock(&bt_lock);
            bt_note_failure_locked(my_gen);
            pthread_mutex_unlock(&bt_lock);
        }
    }
    return NULL;
}

static void stop_bt_async(void) {
    pthread_mutex_lock(&bt_lock);
    bool had = atomic_load_explicit(&bt_want, memory_order_relaxed);
    atomic_store_explicit(&bt_want, false, memory_order_release);
    atomic_store_explicit(&bt_confirmed, false, memory_order_release);
    bt_try_pending = false;
    bt_backoff_ms = BT_BACKOFF_MIN_MS;
    bt_retry_at_ms = 0;
    memset(&bt_target, 0, sizeof bt_target);
    if (had) {
        atomic_fetch_add_explicit(&bt_req_gen, 1, memory_order_acq_rel);
        pthread_cond_signal(&bt_cond);
    }
    pthread_mutex_unlock(&bt_lock);
}

static bool update_usb(SDL_Gamepad *pad, bool want_hd, bool want_spk) {
    uint64_t now = SDL_GetTicks();
    static SDL_Gamepad *last_pad;  // (another controller: its own sound card at once)
    if (now < next_try && pad == last_pad) {
        bool open = stream != NULL;
        atomic_store_explicit(&hd_active, want_hd && open, memory_order_relaxed);
        atomic_store_explicit(&spk_active, want_spk && open, memory_order_relaxed);
        dualsense_speaker_set_stream_ready(want_spk && open);
        return want_hd && open;
    }
    last_pad = pad;
    next_try = now + 2000;  // (looked at again now and then: its sound card comes and goes with the cable)
    static bool audio;
    if (!audio) audio = SDL_InitSubSystem(SDL_INIT_AUDIO);
    SDL_AudioDeviceID id = audio ? dualsense_device_find(pad) : 0;
    if (stream && id == device) {
        atomic_store_explicit(&hd_active, want_hd, memory_order_relaxed);
        atomic_store_explicit(&spk_active, want_spk, memory_order_relaxed);
        dualsense_speaker_set_stream_ready(want_spk);
        return want_hd;
    }
    stop_usb();
    static int told;
    if (!id) {
        dualsense_speaker_set_stream_ready(false);
        if (told != 1) told = 1, LOG("[input] DualSense USB audio: no four-channel sound device of the controller (USB only)\n");
        return false;
    }
    memset(usb_osc, 0, sizeof usb_osc);
    memset(&usb_cinema, 0, sizeof usb_cinema);
    atomic_store_explicit(&hd_active, want_hd, memory_order_relaxed);
    atomic_store_explicit(&spk_active, want_spk, memory_order_relaxed);
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 4, RATE};
    stream = SDL_OpenAudioDeviceStream(id, &spec, feed, NULL);
    if (stream && SDL_ResumeAudioStreamDevice(stream)) device = id;
    else stop_usb();
    bool open = stream != NULL;
    dualsense_speaker_set_stream_ready(want_spk && open);
    if (told != 2) told = 2, LOG("[input] DualSense USB audio: %s\n", open ? "on" : SDL_GetError());
    return want_hd && open;
}

static bool update_bt_async(SDL_Gamepad *pad) {
    BtTarget cur = {0};
    cur.pad = pad;
    cur.vid = SDL_GetGamepadVendor(pad);
    cur.pid = SDL_GetGamepadProduct(pad);
    const char *p = SDL_GetGamepadPath(pad);
    if (p) snprintf(cur.path, sizeof cur.path, "%s", p);
    bt_norm_serial_ascii(SDL_GetGamepadSerial(pad), cur.serial, sizeof cur.serial);

    uint64_t now = SDL_GetTicks();
    pthread_mutex_lock(&bt_lock);
    if (!bt_worker_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, bt_worker, NULL) == 0) {
            pthread_detach(t);
            bt_worker_started = true;
        }
    }
    if (!bt_worker_started) {
        pthread_mutex_unlock(&bt_lock);
        return false;
    }
    bool was_want = atomic_load_explicit(&bt_want, memory_order_relaxed);
    if (!was_want || !bt_target_same(&bt_target, &cur)) {
        bt_target = cur;
        atomic_store_explicit(&bt_want, true, memory_order_release);
        atomic_store_explicit(&bt_confirmed, false, memory_order_release);
        atomic_fetch_add_explicit(&bt_req_gen, 1, memory_order_acq_rel);
        bt_backoff_ms = BT_BACKOFF_MIN_MS;
        bt_retry_at_ms = 0;
        bt_try_pending = true;
        pthread_cond_signal(&bt_cond);
    } else if (bt_worker_idle && !bt_try_pending && now >= bt_retry_at_ms) {
        bt_try_pending = true;
        pthread_cond_signal(&bt_cond);
    }
    uint64_t gen = atomic_load_explicit(&bt_req_gen, memory_order_acquire);
    bool active = atomic_load_explicit(&bt_confirmed, memory_order_acquire) &&
                  atomic_load_explicit(&bt_active_gen, memory_order_acquire) == gen;
    pthread_mutex_unlock(&bt_lock);
    return active;
}

void dualsense_haptics_stop(void) {
    dualsense_cinema_stop();
    stop_bt_async();
    stop_usb();
    next_try = 0;
    dualsense_speaker_set_stream_ready(false);
}

bool dualsense_haptics(SDL_Gamepad *pad) {
    bool ps5 = pad && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5;
    bool wireless = ps5 && SDL_GetGamepadConnectionState(pad) == SDL_JOYSTICK_CONNECTION_WIRELESS;
    bool want_hd = ps5 && g_settings.dualsense_haptics && g_settings.rumble;
    bool want_spk = ps5 && !wireless && dualsense_speaker_want_stream();
    if (!want_hd && !want_spk) {
        dualsense_haptics_stop();
        return false;
    }
    if (wireless) {
        stop_usb();
        next_try = 0;
        dualsense_speaker_set_stream_ready(false);
        return update_bt_async(pad);
    }
    stop_bt_async();
    return update_usb(pad, want_hd, want_spk);
}
