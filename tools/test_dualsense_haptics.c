// Unit tests for DualSense HD haptics (USB 4-ch shared with speaker + Bluetooth 0x32 3 kHz):
// Off zero-work, Bluetooth 0x32 framing + IEEE 802.3 CRC32, confirmed-write gating + exponential backoff
// (controller held by another app), two-controller strict serial matching, non-blocking window thread
// (off-thread HID open/enumerate + hung write teardown), idle cutoff, speaker coexistence, and USB<->BT handoff.
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#include "../runtime/dualsense_speaker.h"
#include "../runtime/settings.h"
#include "../runtime/vibration.h"

// ---- Mocks for SDL3 audio, gamepad, hidapi, speaker, vibration, and platform timing ----
#include <SDL3/SDL.h>
#include <SDL3/SDL_hidapi.h>

uint64_t rt_log_bytes;
void rt_log_capped(void) {}
Settings g_settings = {.rumble = true, .rumble_strength = 100};

static _Atomic uint64_t mock_ticks_ms = 10000;
static _Atomic uint64_t mock_now_ns = 10000000000ull;
static SDL_GamepadType mock_pad_type = SDL_GAMEPAD_TYPE_PS5;
static SDL_JoystickConnectionState mock_conn = SDL_JOYSTICK_CONNECTION_WIRED;
static const char *mock_pad_path = "/dev/mock-dualsense-p1";
static const char *mock_pad_serial = "d4-2f-4b-26-7f-64";
static int mock_audio_channels = 4;
static _Atomic bool mock_want_spk = false;
static _Atomic bool mock_spk_stream_ready = false;
static _Atomic int mock_audio_opens, mock_audio_closes;
static _Atomic int mock_hid_opens, mock_hid_closes, mock_hid_write_attempts, mock_hid_enums;
static _Atomic bool mock_hid_open_ok = true;
static _Atomic bool mock_hid_direct_path_ok = true;
static pthread_mutex_t mock_hid_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mock_block_cond = PTHREAD_COND_INITIALIZER;
static int mock_hid_fail_writes;  // guarded by mock_hid_lock: 0 = succeed, <0 = always fail, >0 = fail next N writes
static bool mock_block_writes;
static bool mock_hold_after_fails;
static bool mock_write_blocked_now;
static int mock_hid_writes;
static char mock_last_opened_path[256];
static pthread_t mock_last_open_tid;
static bool mock_open_tid_set;
static uint8_t mock_last_rep[142];
static size_t mock_last_len;

static pthread_mutex_t mock_vib_lock = PTHREAD_MUTEX_INITIALIZER;
static VibrationValue mock_vib[2];

static void set_vib(float lo_a, float lo_f, float hi_a, float hi_f) {
    pthread_mutex_lock(&mock_vib_lock);
    for (int s = 0; s < 2; s++) mock_vib[s] = (VibrationValue){lo_a, lo_f, hi_a, hi_f};
    pthread_mutex_unlock(&mock_vib_lock);
}

VibrationValue vibration_get(uint32_t handle) {
    pthread_mutex_lock(&mock_vib_lock);
    VibrationValue v = mock_vib[handle == 0x10003 ? 1 : 0];
    pthread_mutex_unlock(&mock_vib_lock);
    return v;
}

bool dualsense_speaker_want_stream(void) { return atomic_load(&mock_want_spk); }
void dualsense_speaker_set_stream_ready(bool ready) { atomic_store(&mock_spk_stream_ready, ready); }
void dualsense_speaker_mix(float *out_mono, int n) { memset(out_mono, 0, (size_t)n * sizeof *out_mono); }

uint64_t plat_now_ns(void) { return atomic_load(&mock_now_ns); }
void plat_wait_until_ns(uint64_t t) {
    uint64_t cur = atomic_load(&mock_now_ns);
    if (t > cur) atomic_store(&mock_now_ns, t);
    struct timespec ts = {0, 200000};  // 0.2 ms real sleep keeps test fast and deterministic
    nanosleep(&ts, NULL);
}

Uint64 SDL_GetTicks(void) { return atomic_load(&mock_ticks_ms); }
const char *SDL_GetError(void) { return "mock"; }
void *SDL_malloc(size_t n) { return malloc(n); }
void SDL_free(void *p) { free(p); }
bool SDL_InitSubSystem(SDL_InitFlags f) { (void)f; return true; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *p) { (void)p; return mock_pad_type; }
SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad *p) { (void)p; return mock_conn; }
const char *SDL_GetGamepadPath(SDL_Gamepad *p) { (void)p; return mock_pad_path; }
const char *SDL_GetGamepadSerial(SDL_Gamepad *p) { (void)p; return mock_pad_serial; }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *p) { (void)p; return 0x054c; }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad *p) { (void)p; return 0x0ce6; }

SDL_AudioDeviceID *SDL_GetAudioPlaybackDevices(int *count) {
    SDL_AudioDeviceID *ids = SDL_malloc(sizeof *ids);
    ids[0] = 42;
    *count = 1;
    return ids;
}
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID id) {
    return id == 42 ? "Speakers (DualSense Wireless Controller)" : NULL;
}
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID id, SDL_AudioSpec *spec, int *sf) {
    if (id != 42) return false;
    spec->format = SDL_AUDIO_F32;
    spec->channels = mock_audio_channels;
    spec->freq = 48000;
    if (sf) *sf = 240;
    return true;
}
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID id, const SDL_AudioSpec *spec,
                                           SDL_AudioStreamCallback cb, void *ud) {
    (void)id; (void)spec; (void)cb; (void)ud;
    atomic_fetch_add(&mock_audio_opens, 1);
    return (SDL_AudioStream *)(uintptr_t)0xA0D10;
}
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *st) { return st != NULL; }
bool SDL_PutAudioStreamData(SDL_AudioStream *st, const void *buf, int len) { (void)st; (void)buf; (void)len; return true; }
void SDL_DestroyAudioStream(SDL_AudioStream *st) {
    if (st) atomic_fetch_add(&mock_audio_closes, 1);
}

// Two simulated Bluetooth DualSense controllers (Player 2 listed FIRST to catch naive first-match bugs!)
static wchar_t mock_ser_p2[] = L"AA:BB:CC:DD:EE:02";
static wchar_t mock_ser_p1[] = L"D4:2F:4B:26:7F:64";
static char mock_enum_path_p2[] = "/dev/bt-dualsense-p2";
static char mock_enum_path_p1[] = "/dev/bt-dualsense-p1";
static SDL_hid_device_info mock_enum_p1 = {
    .path = mock_enum_path_p1,
    .vendor_id = 0x054c,
    .product_id = 0x0ce6,
    .serial_number = mock_ser_p1,
    .bus_type = SDL_HID_API_BUS_BLUETOOTH,
    .next = NULL,
};
static SDL_hid_device_info mock_enum_p2 = {
    .path = mock_enum_path_p2,
    .vendor_id = 0x054c,
    .product_id = 0x0ce6,
    .serial_number = mock_ser_p2,
    .bus_type = SDL_HID_API_BUS_BLUETOOTH,
    .next = &mock_enum_p1,
};

int SDL_hid_init(void) { return 0; }
SDL_hid_device *SDL_hid_open_path(const char *path) {
    pthread_mutex_lock(&mock_hid_lock);
    mock_last_open_tid = pthread_self();
    mock_open_tid_set = true;
    pthread_mutex_unlock(&mock_hid_lock);
    if (!atomic_load(&mock_hid_open_ok) || !path) return NULL;
    if (!atomic_load(&mock_hid_direct_path_ok) && !strcmp(path, mock_pad_path)) return NULL;
    pthread_mutex_lock(&mock_hid_lock);
    snprintf(mock_last_opened_path, sizeof mock_last_opened_path, "%s", path);
    pthread_mutex_unlock(&mock_hid_lock);
    atomic_fetch_add(&mock_hid_opens, 1);
    return (SDL_hid_device *)(uintptr_t)0xB7D3;
}
SDL_hid_device_info *SDL_hid_enumerate(unsigned short vid, unsigned short pid) {
    (void)vid; (void)pid;
    atomic_fetch_add(&mock_hid_enums, 1);
    return &mock_enum_p2;
}
void SDL_hid_free_enumeration(SDL_hid_device_info *devs) { (void)devs; }
int SDL_hid_close(SDL_hid_device *dev) {
    if (dev) atomic_fetch_add(&mock_hid_closes, 1);
    return 0;
}
int SDL_hid_write(SDL_hid_device *dev, const unsigned char *data, size_t length) {
    (void)dev;
    atomic_fetch_add(&mock_hid_write_attempts, 1);
    pthread_mutex_lock(&mock_hid_lock);
    if (mock_hid_fail_writes < 0) {
        pthread_mutex_unlock(&mock_hid_lock);
        return -1;
    }
    if (mock_hid_fail_writes > 0) {
        mock_hid_fail_writes--;
        pthread_mutex_unlock(&mock_hid_lock);
        return -1;
    }
    while (mock_block_writes || mock_hold_after_fails) {
        mock_write_blocked_now = true;
        pthread_cond_broadcast(&mock_block_cond);
        pthread_cond_wait(&mock_block_cond, &mock_hid_lock);
    }
    mock_write_blocked_now = false;
    mock_hid_writes++;
    mock_last_len = length;
    if (length == sizeof mock_last_rep) memcpy(mock_last_rep, data, length);
    pthread_mutex_unlock(&mock_hid_lock);
    return (int)length;
}

#include "../runtime/hle/dualsense_haptics.c"

static uint32_t ref_crc32_a2(const uint8_t *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    uint8_t hdr = 0xA2;
    for (size_t idx = 0; idx <= len; idx++) {
        uint8_t b = idx == 0 ? hdr : buf[idx - 1];
        c ^= b;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return ~c;
}

static void set_fail_writes(int mode, bool hold_after) {
    pthread_mutex_lock(&mock_hid_lock);
    mock_hid_fail_writes = mode;
    mock_hold_after_fails = hold_after;
    pthread_cond_broadcast(&mock_block_cond);
    pthread_mutex_unlock(&mock_hid_lock);
}

static int get_hid_writes(void) {
    pthread_mutex_lock(&mock_hid_lock);
    int n = mock_hid_writes;
    pthread_mutex_unlock(&mock_hid_lock);
    return n;
}

static void wait_bt_idle(void) {
    pthread_mutex_lock(&bt_lock);
    while (!bt_worker_idle || bt_try_pending) pthread_cond_wait(&bt_state_cond, &bt_lock);
    pthread_mutex_unlock(&bt_lock);
}

static void wait_bt_confirmed_eq(bool want) {
    pthread_mutex_lock(&bt_lock);
    while (atomic_load(&bt_confirmed) != want) pthread_cond_wait(&bt_state_cond, &bt_lock);
    pthread_mutex_unlock(&bt_lock);
}

static void wait_bt_confirmed(void) { wait_bt_confirmed_eq(true); }

int main(void) {
    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)0x5555;
    pthread_t main_tid = pthread_self();

    // 1. Default Off: does zero audio or HID work and never spawns the BT worker thread
    g_settings.dualsense_haptics = false;
    atomic_store(&mock_want_spk, false);
    mock_conn = SDL_JOYSTICK_CONNECTION_WIRELESS;
    assert(!dualsense_haptics(pad));
    assert(!bt_worker_started && atomic_load(&mock_audio_opens) == 0 && atomic_load(&mock_hid_opens) == 0);
    assert(!atomic_load(&mock_spk_stream_ready));

    // 1b. Wired speaker-only mode (#1924 coexistence): opens USB 4-ch stream, reports stream ready,
    //     keeps SDL legacy rumble active (returns false), and never starts BT worker on unplug
    mock_conn = SDL_JOYSTICK_CONNECTION_WIRED;
    atomic_store(&mock_want_spk, true);
    assert(!dualsense_haptics(pad));
    assert(atomic_load(&mock_audio_opens) == 1 && atomic_load(&mock_spk_stream_ready));
    assert(!bt_worker_started);
    mock_conn = SDL_JOYSTICK_CONNECTION_WIRELESS;
    assert(!dualsense_haptics(pad));
    assert(atomic_load(&mock_audio_closes) == 1 && !atomic_load(&mock_spk_stream_ready));
    assert(!bt_worker_started);
    atomic_store(&mock_want_spk, false);

    // 2. Pure 0x32 report structure, serial normalization, dither bounds & independent IEEE 802.3 CRC32
    char s1[64], s2[64];
    bt_norm_serial_ascii("D4:2F:4B:26:7F:64", s1, sizeof s1);
    bt_norm_serial_wide(L"d4-2f-4b-26-7f-64", s2, sizeof s2);
    assert(!strcmp(s1, "d42f4b267f64") && !strcmp(s1, s2));

    uint8_t rep[BT_REPORT];
    float l[BT_FRAMES], r[BT_FRAMES];
    for (int i = 0; i < BT_FRAMES; i++) {
        l[i] = sinf((float)i * 0.35f) * 0.75f;
        r[i] = -l[i];
    }
    uint32_t rng = 0x12345678u;
    bt_build_report(rep, l, r, 0x1B, 0x5A, &rng);
    assert(rep[0] == 0x32 && rep[1] == 0xB0);
    assert(rep[2] == 0x91 && rep[3] == 4 && rep[4] == 0x66 && rep[5] == 48 && rep[6] == 48 && rep[7] == 0x5A);
    assert(rep[8] == 0x92 && rep[9] == BT_FRAMES * 2);
    assert((int8_t)rep[10] == 0 && (int8_t)rep[11] == 0);
    uint32_t got_crc = (uint32_t)rep[BT_REPORT - 4] | ((uint32_t)rep[BT_REPORT - 3] << 8) |
                       ((uint32_t)rep[BT_REPORT - 2] << 16) | ((uint32_t)rep[BT_REPORT - 1] << 24);
    assert(got_crc == ref_crc32_a2(rep, BT_REPORT - 4));
    assert(bt_s8(0.0f, &rng) == 0 && bt_s8(5.0f, &rng) == 127 && bt_s8(-5.0f, &rng) == -128);

    // 3. Controller held by another program (open succeeds read-only, probe write fails):
    //    normal SDL rumble must NEVER turn off (dualsense_haptics stays false), only 1 probe write per attempt,
    //    and retries back off exponentially: 5 s -> 10 s -> 20 s -> 40 s -> 60 s!
    g_settings.dualsense_haptics = true;
    atomic_store(&mock_hid_open_ok, true);
    set_fail_writes(-1, false);
    assert(!dualsense_haptics(pad));
    wait_bt_idle();
    assert(!dualsense_haptics(pad));  // never claimed active -> normal rumble never muted!
    assert(atomic_load(&mock_hid_opens) == 1 && atomic_load(&mock_hid_closes) == 1);
    assert(atomic_load(&mock_hid_write_attempts) == 1);  // single probe, no 32-write storm
    pthread_mutex_lock(&mock_hid_lock);
    assert(mock_open_tid_set && !pthread_equal(mock_last_open_tid, main_tid));  // opened OFF the window thread!
    pthread_mutex_unlock(&mock_hid_lock);

    const uint64_t expected_delays[] = {5000, 10000, 20000, 40000, 60000};
    for (int step = 0; step < 5; step++) {
        int before = atomic_load(&mock_hid_opens);
        atomic_fetch_add(&mock_ticks_ms, expected_delays[step] - 500);
        assert(!dualsense_haptics(pad));
        assert(atomic_load(&mock_hid_opens) == before);  // too early: no retry yet
        atomic_fetch_add(&mock_ticks_ms, 500);
        assert(!dualsense_haptics(pad));
        wait_bt_idle();
        assert(atomic_load(&mock_hid_opens) == before + 1);
        assert(atomic_load(&mock_hid_closes) == before + 1);
    }
    // Unplug & reconnect resets exponential backoff immediately
    assert(!dualsense_haptics(NULL));
    wait_bt_idle();
    set_fail_writes(0, false);

    // 4. Two controllers: direct path fails -> must NEVER steal Player 2 (first in enumeration)!
    atomic_store(&mock_hid_direct_path_ok, false);
    int opens_before = atomic_load(&mock_hid_opens);
    mock_pad_serial = "";
    assert(!dualsense_haptics(pad));
    wait_bt_idle();
    assert(atomic_load(&mock_hid_opens) == opens_before);
    mock_pad_serial = "11:22:33:44:55:66";
    assert(!dualsense_haptics(pad));
    wait_bt_idle();
    assert(atomic_load(&mock_hid_opens) == opens_before);
    mock_pad_serial = "d4-2f-4b-26-7f-64";
    assert(!dualsense_haptics(pad));
    wait_bt_confirmed();
    assert(dualsense_haptics(pad));
    assert(atomic_load(&mock_hid_opens) == opens_before + 1);
    pthread_mutex_lock(&mock_hid_lock);
    assert(!strcmp(mock_last_opened_path, mock_enum_path_p1));  // strictly Player 1, not Player 2!
    pthread_mutex_unlock(&mock_hid_lock);
    atomic_store(&mock_hid_direct_path_ok, true);

    // 5. Live Bluetooth streaming: idle cutoff after ~48 quiet packets & wake on vibration with valid CRC32
    set_vib(0.0f, 160.0f, 0.0f, 320.0f);
    for (int i = 0; i < 400 && get_hid_writes() < BT_QUIET_LIMIT - 1; i++) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    struct timespec settle = {0, 20000000};
    nanosleep(&settle, NULL);
    int idle_writes = get_hid_writes();
    assert(idle_writes == BT_QUIET_LIMIT - 1);
    nanosleep(&settle, NULL);
    assert(get_hid_writes() == idle_writes);

    set_vib(0.7f, 160.0f, 0.4f, 320.0f);
    for (int i = 0; i < 200 && get_hid_writes() < idle_writes + 5; i++) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    assert(get_hid_writes() >= idle_writes + 5);
    pthread_mutex_lock(&mock_hid_lock);
    assert(mock_last_len == BT_REPORT && mock_last_rep[0] == 0x32);
    uint32_t live_crc = (uint32_t)mock_last_rep[BT_REPORT - 4] | ((uint32_t)mock_last_rep[BT_REPORT - 3] << 8) |
                        ((uint32_t)mock_last_rep[BT_REPORT - 2] << 16) | ((uint32_t)mock_last_rep[BT_REPORT - 1] << 24);
    assert(live_crc == ref_crc32_a2(mock_last_rep, BT_REPORT - 4));
    pthread_mutex_unlock(&mock_hid_lock);

    // 6. Hung SDL_hid_write on BT sender: switching to USB (with speaker on) and dualsense_haptics_stop() NEVER block!
    int closes_before_hang = atomic_load(&mock_hid_closes);
    pthread_mutex_lock(&mock_hid_lock);
    mock_block_writes = true;
    while (!mock_write_blocked_now) pthread_cond_wait(&mock_block_cond, &mock_hid_lock);
    pthread_mutex_unlock(&mock_hid_lock);

    atomic_store(&mock_want_spk, true);
    mock_conn = SDL_JOYSTICK_CONNECTION_WIRED;
    atomic_fetch_add(&mock_ticks_ms, 3000);
    assert(dualsense_haptics(pad));  // returns immediately AND starts shared 4-ch USB stream!
    assert(atomic_load(&mock_audio_opens) == 2 && atomic_load(&mock_spk_stream_ready));
    dualsense_haptics_stop();        // also returns immediately without blocking!
    assert(atomic_load(&mock_audio_closes) == 2 && !atomic_load(&mock_spk_stream_ready) && !stream);
    atomic_store(&mock_want_spk, false);

    // Unblock the hung BT write -> worker exits cleanly and closes the stale handle off the window thread
    pthread_mutex_lock(&mock_hid_lock);
    mock_block_writes = false;
    pthread_cond_broadcast(&mock_block_cond);
    pthread_mutex_unlock(&mock_hid_lock);
    wait_bt_idle();
    assert(atomic_load(&mock_hid_closes) == closes_before_hang + 1);

    // 7a. Short burst of failed writes (>= BT_FALLBACK_FAILS, < BT_MAX_FAILS) temporarily restores normal SDL rumble,
    //     and a subsequent good write MUST re-confirm Bluetooth haptics so both never play at once!
    mock_conn = SDL_JOYSTICK_CONNECTION_WIRELESS;
    atomic_fetch_add(&mock_ticks_ms, 1000);
    assert(!dualsense_haptics(pad));
    wait_bt_confirmed();
    assert(dualsense_haptics(pad));
    int closes_before_transient = atomic_load(&mock_hid_closes);
    // Hold the first write after BT_FALLBACK_FAILS failures so we deterministically observe fallback (!dualsense_haptics)
    // before letting the recovery write succeed.
    set_fail_writes(BT_FALLBACK_FAILS, true);
    wait_bt_confirmed_eq(false);
    assert(!dualsense_haptics(pad));  // normal SDL rumble restored during transient failure burst
    set_fail_writes(0, false);
    wait_bt_confirmed_eq(true);
    assert(dualsense_haptics(pad));   // good write re-confirmed BT haptics -> no simultaneous double rumble!
    assert(atomic_load(&mock_hid_closes) == closes_before_transient);

    // 7b. Sustained write failures (>= BT_MAX_FAILS) drop confirmed state, close the handle and back off
    int closes_before_fail = atomic_load(&mock_hid_closes);
    set_fail_writes(-1, false);
    wait_bt_idle();
    assert(!dualsense_haptics(pad));
    assert(atomic_load(&mock_hid_closes) == closes_before_fail + 1);
    set_fail_writes(0, false);
    dualsense_haptics_stop();
    wait_bt_idle();

    puts("dualsense-haptics: Off/speaker-only coexistence, BT 0x32 CRC32, confirmed-write + backoff, 2-pad serial match, transient-fail recovery & non-blocking hung-write teardown passed");
    return 0;
}
