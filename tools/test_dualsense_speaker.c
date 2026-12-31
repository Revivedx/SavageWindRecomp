// Synthetic unit tests for Controls > DualSense speaker (runtime/hle/dualsense_speaker.c & dualsense_speaker.h),
// with no game files or physical controller. make test-dualsense-speaker
#define DS_SPEAKER_TEST 1
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/hle/dualsense_speaker.c"

// ---- test stubs ----
Settings g_settings = {
    .volume = 1.0f,
    .shrine_sensor_volume = 100,
    .rumble = true,
    .rumble_strength = 100,
    .dualsense_speaker_mode = DS_SPEAKER_OFF,
    .dualsense_speaker_volume = DS_SPEAKER_VOL_DEFAULT,
    .dualsense_speaker_main = DS_SPEAKER_MAIN_MODE,
};
GameSites g_site;
const char *g_game_version = "1.9.0";
volatile int g_rt_unwind;
volatile int g_movie_playing;
uint64_t rt_log_bytes;
void rt_log_capped(void) {}

static uint64_t fake_ticks_ms = 1000;
static uint64_t fake_now_ns = 1000000000ull;
static SDL_GamepadType fake_pad_type = SDL_GAMEPAD_TYPE_PS5;
static SDL_JoystickConnectionState fake_conn = SDL_JOYSTICK_CONNECTION_WIRED;
static const char *fake_default_device = "Speakers (Realtek Audio)";
static bool fake_window_focused = true;
static int stop_stream_calls;
static int speaker_off_calls;

Uint64 SDL_GetTicks(void) { return fake_ticks_ms; }
bool SDL_InitSubSystem(SDL_InitFlags flags) { (void)flags; return true; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *pad) { (void)pad; return fake_pad_type; }
SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad *pad) { (void)pad; return fake_conn; }
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID id) {
    (void)id;
    return fake_default_device;
}
uint64_t plat_now_ns(void) { return fake_now_ns; }
uint64_t kernel_heap_size(void) { return 0; }
static bool fake_paused, fake_in_event, fake_dialogue;
bool input_window_focused(void) { return fake_window_focused; }
bool game_place_interior(void) { return false; }
bool framepace_paused(void) { return fake_paused; }
bool framepace_menu_ui(void) { return false; }
bool framepace_title_ui(void) { return false; }
bool framepace_loading_ui(void) { return false; }
bool framepace_in_event(void) { return fake_in_event; }
bool framepace_dialogue_ui(void) { return fake_dialogue; }
float shrine_sensor_gain(int vol) { return vol <= 0 ? 0.0f : vol >= 100 ? 1.0f : powf(vol / 100.0f, 1.5f); }
bool rt_game_path(const char *rel, char *out, size_t n) { (void)rel; (void)out; (void)n; return false; }
static const uint8_t *fake_file;  // (what gf_open opens; NULL: nothing there)
static uint64_t fake_file_size;
GfFile *gf_open(const char *path) { (void)path; return (GfFile *)(uintptr_t)fake_file; }
uint64_t gf_size(const GfFile *f) { (void)f; return fake_file_size; }
int64_t gf_pread(GfFile *f, void *dst, uint64_t n, uint64_t off) {
    (void)f;
    if (!fake_file || off > fake_file_size || n > fake_file_size - off) return -1;
    memcpy(dst, fake_file + off, n);
    return (int64_t)n;
}
void gf_close(GfFile *f) { (void)f; }
uint8_t *gf_load(const char *path, size_t max, size_t *n) { (void)path; (void)max; (void)n; return NULL; }
bool gf_list(const char *dir, GfEach each, void *ctx) { (void)dir; (void)each; (void)ctx; return false; }
int16_t *ach_bars_sound(const uint8_t *b, size_t n, const char *name, int *rate, size_t *count) {
    (void)b; (void)n; (void)name; (void)rate; (void)count;
    return NULL;
}
int sarc_find(const uint8_t *d, size_t n, const char *name, uint32_t *data_off, uint32_t *start, uint32_t *end) {
    (void)d; (void)n; (void)name; (void)data_off; (void)start; (void)end;
    return -1;
}
int sarc_count(const uint8_t *d, size_t n) {
    int count = d[0x1A] | d[0x1B] << 8;
    return 0x20 + (size_t)count * 16 + 8 > n ? -1 : count;
}
void dualsense_haptics_stop(void) {
    stop_stream_calls++;
    dualsense_speaker_set_stream_ready(false);
}
void vibration_speaker_off(void) { speaker_off_calls++; }

static float rms_of(const float *buf, int n) {
    double s = 0.0;
    for (int i = 0; i < n; i++) s += (double)buf[i] * (double)buf[i];
    return (float)sqrt(s / (double)n);
}

static float hpf_sine_gain(float freq_hz) {
    DsBiquad f = {0, 0};
    double acc = 0.0;
    const int settle = 24000, measure = 12000;
    for (int i = 0; i < settle + measure; i++) {
        float x = sinf((float)i * freq_hz * (TAU / DS_SPEAKER_RATE));
        float y = ds_hpf_350_step(&f, x);
        if (i >= settle) acc += (double)y * (double)y;
    }
    return (float)sqrt(2.0 * acc / (double)measure);
}

static void test_hid_report_and_merging(void) {
    // Hardware volume mapping strictly stays inside 0x24..0x54 (below DualSense analog clipping knee).
    assert(dualsense_speaker_hw_volume(0) == 0x24);
    assert(dualsense_speaker_hw_volume(10) == 0x24);
    assert(dualsense_speaker_hw_volume(50) == 0x39);
    assert(dualsense_speaker_hw_volume(100) == 0x54);
    assert(dualsense_speaker_hw_volume(200) == 0x54);
    assert(dualsense_speaker_sw_gain(10) > 0.01f && dualsense_speaker_sw_gain(10) < 0.02f);
    assert(dualsense_speaker_sw_gain(50) > 0.13f && dualsense_speaker_sw_gain(50) < 0.16f);
    assert(fabsf(dualsense_speaker_sw_gain(100) - 0.42f) < 1e-4f);

    // Speaker-only ON report.
    uint8_t r[47];
    dualsense_build_effect_report(r, false, TENSION_NONE, true, true, 50);
    assert(r[0] == (0x20 | 0x80));
    assert((r[0] & 0x02) == 0);  // NEVER sets UseRumbleNotHaptics!
    assert(r[1] == 0x80);        // AudioControl2 only; NEVER touches mic LED or power-save mute (r[1] & 0x03 == 0)!
    assert((r[1] & 0x03) == 0);
    assert(r[5] == 0x39);
    assert(r[7] == 0x30);        // X_X_R: internal speaker reads USB Ch 2
    assert(r[37] == 0x00);       // 0 dB speaker preamp (clean anti-clipping headroom)

    // Speaker-only OFF report resets volume, routing, and preamp cleanly.
    dualsense_build_effect_report(r, false, TENSION_NONE, true, false, 0);
    assert(r[0] == (0x20 | 0x80));
    assert((r[0] & 0x02) == 0);
    assert(r[1] == 0x80 && (r[1] & 0x03) == 0);
    assert(r[5] == 0x00 && r[7] == 0x00 && r[37] == 0x00);

    // Merged report: concurrent trigger release (0x05) + speaker ON must preserve BOTH!
    dualsense_build_effect_report(r, true, TENSION_NONE, true, true, 100);
    assert(r[0] == (0x04 | 0x08 | 0x20 | 0x80));
    assert((r[0] & 0x02) == 0);
    assert(r[1] == 0x80 && (r[1] & 0x03) == 0);
    assert(r[10] == 0x05 && r[21] == 0x05);  // trigger release preserved
    assert(r[5] == 0x54 && r[7] == 0x30 && r[37] == 0x00);

    // Merged report: concurrent bow draw tension (0x21) + speaker OFF must preserve BOTH!
    dualsense_build_effect_report(r, true, TENSION_RIGHT, true, false, 0);
    assert(r[0] == (0x04 | 0x08 | 0x20 | 0x80));
    assert((r[0] & 0x02) == 0);
    assert(r[1] == 0x80 && (r[1] & 0x03) == 0);
    assert(r[10] == 0x21 && r[21] == 0x05);  // bow draw preserved
    assert(r[5] == 0x00 && r[7] == 0x00 && r[37] == 0x00);

    // Tension-only report matches upstream byte-for-byte (zero speaker flags).
    dualsense_build_effect_report(r, true, TENSION_RIGHT, false, false, 0);
    assert(r[0] == 0x0C && r[1] == 0x00 && r[5] == 0x00 && r[7] == 0x00 && r[37] == 0x00);
    assert(r[10] == 0x21 && r[21] == 0x05);

    // Bow release edge: fire only on a real shot (NOCK/DRAW/NOCK_AGAIN -> SHOT), never on B-cancel (-> IDLE).
    assert(dualsense_speaker_bow_shot(DS_BOW_DRAW, DS_BOW_SHOT));
    assert(dualsense_speaker_bow_shot(DS_BOW_NOCK, DS_BOW_SHOT));
    assert(dualsense_speaker_bow_shot(DS_BOW_NOCK_AGAIN, DS_BOW_SHOT));
    assert(!dualsense_speaker_bow_shot(DS_BOW_DRAW, DS_BOW_IDLE));
    assert(!dualsense_speaker_bow_shot(DS_BOW_IDLE, DS_BOW_SHOT));
    assert(!dualsense_speaker_bow_shot(DS_BOW_SHOT, DS_BOW_SHOT));
}

static void test_hpf_350(void) {
    float g50 = hpf_sine_gain(50.0f);
    float g350 = hpf_sine_gain(350.0f);
    float g2000 = hpf_sine_gain(2000.0f);
    assert(g50 < 0.03f);                        // >30 dB bass rejection at 50 Hz
    assert(g350 > 0.68f && g350 < 0.73f);       // -3 dB Butterworth corner at 350 Hz
    assert(g2000 > 0.96f && g2000 < 1.02f);     // flat passband at 2 kHz
}

static void test_within_ns(void) {
    assert(!ds_within_ns(1000, 0, 500));
    assert(ds_within_ns(1000, 1000, 500));
    assert(ds_within_ns(1500, 1000, 500));
    assert(!ds_within_ns(1501, 1000, 500));
    // 64-bit unsigned wraparound:
    assert(ds_within_ns(50, UINT64_MAX - 50, 200));
    assert(!ds_within_ns(300, UINT64_MAX - 50, 200));
    // Cross-thread slightly future ts (must not underflow to true):
    assert(!ds_within_ns(999, 1000, 200));
}

static void test_ducking_and_headset_guard(void) {
    assert(dualsense_speaker_device_is_controller("DualSense Wireless Controller"));
    assert(dualsense_speaker_device_is_controller("Speakers (Wireless Controller)"));
    assert(!dualsense_speaker_device_is_controller("Speakers (Realtek High Definition Audio)"));
    assert(!dualsense_speaker_device_is_controller(NULL));

    // Off -> always 1.0
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_OFF, true, false, DS_DUCK_DIEGETIC) == 1.0f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_OFF, true, false, DS_DUCK_SENSOR) == 1.0f);
    // Layered -> 0.5 for diegetic & sensor, 1.0 for tactile
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_LAYERED, true, false, DS_DUCK_NONE) == 1.0f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_LAYERED, true, false, DS_DUCK_DIEGETIC) == 0.5f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_LAYERED, true, false, DS_DUCK_SENSOR) == 0.5f);
    // Focused -> 0.25 for diegetic, 0.12 for sensor, 1.0 for tactile
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_FOCUSED, true, false, DS_DUCK_NONE) == 1.0f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_FOCUSED, true, false, DS_DUCK_DIEGETIC) == 0.25f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_FOCUSED, true, false, DS_DUCK_SENSOR) == 0.12f);
    // Headset guard or inactive -> always 1.0
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_FOCUSED, true, true, DS_DUCK_DIEGETIC) == 1.0f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_FOCUSED, true, true, DS_DUCK_SENSOR) == 1.0f);
    assert(dualsense_speaker_duck_factor(DS_SPEAKER_FOCUSED, false, false, DS_DUCK_DIEGETIC) == 1.0f);
}

static void test_rain_state_and_fadeout(void) {
    assert(dualsense_speaker_rain_for_state(0, true, true, false, false, false, false) == 0);  // clear
    assert(dualsense_speaker_rain_for_state(2, true, true, false, false, false, false) == 1);  // light rain
    assert(dualsense_speaker_rain_for_state(8, true, true, false, false, false, false) == 1);  // sun shower
    assert(dualsense_speaker_rain_for_state(3, true, true, false, false, false, false) == 2);  // heavy rain
    assert(dualsense_speaker_rain_for_state(7, true, true, false, false, false, false) == 2);  // thunder rain
    assert(dualsense_speaker_rain_for_state(4, true, true, false, false, false, false) == 0);  // snow
    assert(dualsense_speaker_rain_for_state(3, true, true, true,  false, false, false) == 0);  // indoor
    assert(dualsense_speaker_rain_for_state(3, true, true, false, true,  false, false) == 0);  // paused
    assert(dualsense_speaker_rain_for_state(3, true, true, false, false, true,  false) == 0);  // cutscene/event
    assert(dualsense_speaker_rain_for_state(3, true, true, false, false, false, true)  == 0);  // cutscene weather
    assert(dualsense_speaker_rain_for_state(3, true, false, false, false, false, false) == 0); // unfocused
    assert(dualsense_speaker_rain_for_state(3, false, true, false, false, false, false) == 0); // inactive

    // Real mixer rain fade-in and ~100 ms fade-out to exact silence.
    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)1;
    g_settings.dualsense_speaker_mode = DS_SPEAKER_LAYERED;
    g_settings.dualsense_speaker_volume = 80;
    fake_default_device = "Speakers (Realtek Audio)";
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_set_stream_ready(true);

    // Rain fade-in produces delicate non-harsh signal, then fades out over ~100 ms to exact 0.0f.
    atomic_store(&g_rain_level, 2);
    float buf[1024];
    float active_rms = 0.0f;
    for (int b = 0; b < 20; b++) {
        dualsense_speaker_mix(buf, 1024);
        active_rms = rms_of(buf, 1024);
    }
    assert(active_rms > 0.0005f && active_rms < 0.05f);

    // Entering indoors / pause drops rain_level -> 0: fades out over ~100 ms (4800 samples) to exact 0.0f.
    atomic_store(&g_rain_level, 0);
    for (int b = 0; b < 6; b++) dualsense_speaker_mix(buf, 1024);  // 6144 samples > 4800 (128 ms)
    dualsense_speaker_mix(buf, 1024);
    assert(rms_of(buf, 1024) < 1e-4f);
    assert(g_rain_env == 0.0f);
}

static void test_zero_work_off_and_runtime_lifecycle(void) {
    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)1;

    // Reset state cleanly before verifying Off default does zero work.
    g_settings.dualsense_speaker_mode = DS_SPEAKER_OFF;
    int off_stops = stop_stream_calls, off_reports = speaker_off_calls;
    dualsense_speaker_reset();
    dualsense_speaker_reset();  // (Off, nothing running: a restart leaves DualSense haptics and the controller alone)
    assert(stop_stream_calls <= off_stops + 1 && speaker_off_calls <= off_reports + 1);
    g_loader_started = false;
    uint32_t epoch0 = dualsense_speaker_duck_epoch();

    dualsense_speaker_sync(pad, true);
    assert(!g_loader_started);
    assert(!dualsense_speaker_want_stream());
    int vol = -1;
    assert(!dualsense_speaker_hid_state(&vol) && vol == 0);
    assert(dualsense_speaker_duck_epoch() == epoch0);
    assert(dualsense_speaker_duck_gain(0x12345679ull, 0) == 1.0f);

    float buf[512];
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) == 0.0f);

    // Register synthetic sensor & diegetic coefficients and test Focused ducking + sensor mute respect.
    int16_t sensor_coefs[16] = {101, 202, 303, 404, 505, 606, 707, 808, 11, 22, 33, 44, 55, 66, 77, 88};
    int16_t slate_coefs[16]  = {19, 29, 39, 49, 59, 69, 79, 89, 12, 23, 34, 45, 56, 67, 78, 90};
    coef_tab_insert((const uint8_t *)sensor_coefs, CUE_SHEIK_SENSOR);
    coef_tab_insert((const uint8_t *)slate_coefs, CUE_SLATE_OPEN);

    static float dummy_pcm[256];
    for (int i = 0; i < 256; i++) dummy_pcm[i] = 0.8f * sinf((float)i * 1200.0f * (TAU / DS_SPEAKER_RATE));
    g_cues[CUE_SHEIK_SENSOR].pcm = dummy_pcm;
    g_cues[CUE_SHEIK_SENSOR].pcm_len = 256;
    atomic_store(&g_cues[CUE_SHEIK_SENSOR].pcm_ready, true);

    // Prevent spawning real background loader during unit test.
    g_loader_started = true;
    g_settings.dualsense_speaker_mode = DS_SPEAKER_FOCUSED;
    fake_ticks_ms += 3000;
    fake_default_device = "Speakers (Realtek Audio)";
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_set_stream_ready(true);
    assert(dualsense_speaker_want_stream());
    assert(dualsense_speaker_hid_state(&vol) && vol == g_settings.dualsense_speaker_volume);
    assert(dualsense_speaker_duck_epoch() > epoch0);
    assert(dualsense_speaker_duck_gain(ds_coef_hash((const uint8_t *)sensor_coefs), 0) == 0.12f);
    assert(dualsense_speaker_duck_gain(ds_coef_hash((const uint8_t *)slate_coefs), 0) == 0.25f);

    // Shrine sensor muted (shrine_sensor_volume == 0) must not trigger sensor cue on speaker.
    g_settings.shrine_sensor_volume = 0;
    fake_now_ns += 500000000ull;
    dualsense_speaker_on_voice(sensor_coefs);
    dualsense_speaker_mix(buf, 256);
    assert(rms_of(buf, 256) == 0.0f);

    // Shrine sensor unmuted triggers audio cleanly through 350 Hz HPF + soft limiter (never clips even at 100%).
    g_settings.shrine_sensor_volume = 100;
    g_settings.dualsense_speaker_volume = 100;
    fake_ticks_ms += 3000;
    dualsense_speaker_sync(pad, true);
    fake_now_ns += 500000000ull;
    dualsense_speaker_on_voice(sensor_coefs);
    dualsense_speaker_mix(buf, 256);
    assert(rms_of(buf, 256) > 0.03f);
    for (int i = 0; i < 256; i++) assert(buf[i] > -0.55f && buf[i] < 0.55f);

    // Synthetic bow twang fallback renders crisp bounded signal strictly below soft-limiter ceiling.
    trigger_push(CUE_SYNTH_BOW, 0.75f);
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) > 0.01f);
    for (int i = 0; i < 512; i++) assert(buf[i] > -0.55f && buf[i] < 0.55f);

    // Headphone safety guard disables speaker routing & ducking when DualSense is default playback device.
    fake_ticks_ms += 3000;
    fake_default_device = "Headset Earphone (DualSense Wireless Controller)";
    dualsense_speaker_sync(pad, true);
    assert(!dualsense_speaker_want_stream());
    assert(!dualsense_speaker_hid_state(&vol));
    assert(dualsense_speaker_duck_gain(ds_coef_hash((const uint8_t *)sensor_coefs), 0) == 1.0f);
    assert(dualsense_speaker_duck_gain(ds_coef_hash((const uint8_t *)slate_coefs), 0) == 1.0f);

    // Re-enable on normal speakers, then test RT_ON_RESET cleanup.
    fake_ticks_ms += 3000;
    fake_default_device = "Speakers (Realtek Audio)";
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_set_stream_ready(true);
    trigger_push(CUE_SYNTH_BOW, 0.8f);
    atomic_store(&g_rain_level, 2);
    int stops_before = stop_stream_calls, offs_before = speaker_off_calls;
    uint32_t epoch_before_reset = dualsense_speaker_duck_epoch();

    dualsense_speaker_reset();
    assert(stop_stream_calls == stops_before + 1);
    assert(speaker_off_calls == offs_before + 1);
    assert(dualsense_speaker_duck_epoch() > epoch_before_reset);
    assert(atomic_load(&g_rain_level) == 0);
    assert(dualsense_speaker_duck_gain(ds_coef_hash((const uint8_t *)sensor_coefs), 0) == 1.0f);
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) == 0.0f);
}

static void test_trigger_pool_and_sync_teardown(void) {
    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)1;
    g_loader_started = true;
    g_settings.dualsense_speaker_mode = DS_SPEAKER_LAYERED;
    g_settings.dualsense_speaker_volume = 80;
    fake_default_device = "Speakers (Realtek Audio)";
    fake_ticks_ms += 3000;
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_set_stream_ready(true);
    atomic_store(&g_rain_level, 0);

    // Saturate the lock-free MPSC trigger pool past DS_TRIGGER_RING (33 cues -> 1 drop, which stalled
    // the old cursor ring for 31 cues), drain, let slots finish, then verify the very next cue plays immediately.
    for (int i = 0; i < DS_TRIGGER_RING + 1; i++) trigger_push(CUE_SYNTH_BOW, 0.7f);
    for (int i = 0; i < DS_TRIGGER_RING; i++) assert(atomic_load(&g_trig_ring[i].state) == 2);

    float buf[512];
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) > 0.01f);
    for (int i = 0; i < 512; i++) assert(buf[i] > -0.55f && buf[i] < 0.55f);
    for (int i = 0; i < DS_TRIGGER_RING; i++) assert(atomic_load(&g_trig_ring[i].state) == 0);

    // Render past the 140 ms bow synth duration so all voice slots return to SLOT_FREE.
    for (int b = 0; b < 20; b++) dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) < 1e-4f);
    for (int k = 0; k < DS_SPEAKER_SLOTS; k++) assert(g_slots[k].kind == SLOT_FREE);

    // Single push right after saturation recovery must drain and play immediately (no 31-cue stall).
    trigger_push(CUE_SYNTH_BOW, 0.8f);
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) > 0.01f);
    for (int i = 0; i < DS_TRIGGER_RING; i++) assert(atomic_load(&g_trig_ring[i].state) == 0);

    // Out-of-order slot scan: a producer mid-write on slot 0 (state == 1) must not stall draining other slots.
    for (int b = 0; b < 20; b++) dualsense_speaker_mix(buf, 512);
    atomic_store(&g_trig_ring[0].state, 1);
    trigger_push(CUE_SYNTH_BOW, 0.8f);
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) > 0.01f);
    atomic_store(&g_trig_ring[0].state, 0);

    // Synchronous teardown: populate slots, rain envelope, HPF, droplets, and an undrained trigger, then
    // verify speaker_teardown() clears everything immediately (before any subsequent dualsense_speaker_mix call).
    atomic_store(&g_rain_level, 2);
    for (int b = 0; b < 20; b++) dualsense_speaker_mix(buf, 256);
    trigger_push(CUE_SYNTH_BOW, 0.8f);
    dualsense_speaker_mix(buf, 64);
    g_drops[0].active = true;
    trigger_push(CUE_SYNTH_BOW, 0.8f);

    bool had_slot = false, had_trig = false;
    for (int k = 0; k < DS_SPEAKER_SLOTS; k++)
        if (g_slots[k].kind != SLOT_FREE) had_slot = true;
    for (int i = 0; i < DS_TRIGGER_RING; i++)
        if (atomic_load(&g_trig_ring[i].state) == 2) had_trig = true;
    assert(had_slot && had_trig && g_rain_env > 0.0f && (g_hpf.z1 != 0.0f || g_hpf.z2 != 0.0f));

    dualsense_speaker_reset();
    for (int k = 0; k < DS_SPEAKER_SLOTS; k++) assert(g_slots[k].kind == SLOT_FREE);
    for (int d = 0; d < 4; d++) assert(!g_drops[d].active);
    assert(g_hpf.z1 == 0.0f && g_hpf.z2 == 0.0f);
    assert(g_rain_env == 0.0f);
    assert(g_rain_hp_prev_x == 0.0f && g_rain_hp_prev_y == 0.0f);
    for (int i = 0; i < DS_TRIGGER_RING; i++) assert(atomic_load(&g_trig_ring[i].state) == 0);

    // Re-activating immediately without mixing while off must yield silence (no stale residual audio).
    fake_ticks_ms += 3000;
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_set_stream_ready(true);
    dualsense_speaker_mix(buf, 512);
    assert(rms_of(buf, 512) == 0.0f);
}

// "Also on main speakers": not moved, every mode is what it was; moved, a sound is lowered only while the
// controller plays that very one
static void test_main_speaker_volume(void) {
    assert(g_settings.dualsense_speaker_main == DS_SPEAKER_MAIN_MODE);
    assert(dualsense_speaker_main_shown(DS_SPEAKER_LAYERED, DS_SPEAKER_MAIN_MODE) == 50);
    assert(dualsense_speaker_main_shown(DS_SPEAKER_FOCUSED, DS_SPEAKER_MAIN_MODE) == 25);
    for (int mode = DS_SPEAKER_LAYERED; mode <= DS_SPEAKER_FOCUSED; mode++) {
        const int own = dualsense_speaker_main_own(mode);
        float last[2] = {-1.0f, -1.0f};
        for (int pct = 0; pct <= 100; pct++) {
            assert(dualsense_speaker_main_shown(mode, dualsense_speaker_main_stored(mode, pct)) == pct);
            const float cue = dualsense_speaker_main_gain(mode, pct, DS_DUCK_DIEGETIC), sensor = dualsense_speaker_main_gain(mode, pct, DS_DUCK_SENSOR);
            assert(fabsf(cue - pct / 100.0f) < 1e-6f && sensor <= cue + 1e-6f && cue > last[0] && sensor > last[1]);
            assert(dualsense_speaker_main_gain(mode, pct, DS_DUCK_NONE) == 1.0f);  // (bow, weapons, shield: never lowered)
            last[0] = cue, last[1] = sensor;
        }
        // the ends, and the mode's own place on the slider: the levels it has without it
        for (int kind = DS_DUCK_DIEGETIC; kind <= DS_DUCK_SENSOR; kind++) {
            assert(dualsense_speaker_main_gain(mode, 0, kind) == 0.0f && fabsf(dualsense_speaker_main_gain(mode, 100, kind) - 1.0f) < 1e-6f);
            assert(fabsf(dualsense_speaker_main_gain(mode, own, kind) - dualsense_speaker_duck_factor(mode, true, false, kind)) < 1e-6f);
        }
        assert(dualsense_speaker_main_stored(mode, own) == DS_SPEAKER_MAIN_MODE);
    }

    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)1;
    static float pcm[256];
    for (int i = 0; i < 256; i++) pcm[i] = 0.5f;
    int16_t slate[16] = {19, 29, 39, 49, 59, 69, 79, 89, 12, 23, 34, 45, 56, 67, 78, 90};
    int16_t shutter[16] = {7, 17, 27, 37, 47, 57, 67, 77, 87, 97, 8, 18, 28, 38, 48, 58};  // (its samples weren't found)
    coef_tab_insert((const uint8_t *)slate, CUE_SLATE_OPEN);
    coef_tab_insert((const uint8_t *)shutter, CUE_CAMERA_SHUTTER);
    const uint64_t h = ds_coef_hash((const uint8_t *)slate), hs = ds_coef_hash((const uint8_t *)shutter);
    g_cues[CUE_SLATE_OPEN].pcm = pcm, g_cues[CUE_SLATE_OPEN].pcm_len = 256;
    atomic_store(&g_cues[CUE_SLATE_OPEN].pcm_ready, true);
    g_loader_started = true;
    fake_default_device = "Speakers (Realtek Audio)";
    fake_paused = fake_in_event = fake_dialogue = false, g_movie_playing = 0;
    g_settings.dualsense_speaker_mode = DS_SPEAKER_LAYERED;
    g_settings.dualsense_speaker_main = 0;

    // The speaker isn't there yet: played by nobody else, so at full volume, also once the speaker comes
    dualsense_speaker_set_stream_ready(false);
    fake_ticks_ms += 3000, fake_now_ns += 500000000ull;
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_weather_frame();
    uint32_t before = dualsense_speaker_on_voice(slate);
    assert(!before && dualsense_speaker_duck_gain(h, before) == 1.0f);
    dualsense_speaker_set_stream_ready(true);
    assert(dualsense_speaker_duck_gain(h, before) == 1.0f);

    // It plays this one: only there. Its second channel, a moment later, goes with it
    fake_now_ns += 500000000ull;
    uint32_t on = dualsense_speaker_on_voice(slate);
    assert(on && dualsense_speaker_duck_gain(h, on) == 0.0f);
    fake_now_ns += 1000000ull;
    assert(dualsense_speaker_on_voice(slate) == on);
    assert(!dualsense_speaker_on_voice(shutter) && dualsense_speaker_duck_gain(hs, 0) == 1.0f);

    // Moving the slider reaches the sounds that are playing
    uint32_t epoch = dualsense_speaker_duck_epoch();
    g_settings.dualsense_speaker_main = 40;
    dualsense_speaker_sync(pad, true);
    assert(dualsense_speaker_duck_epoch() != epoch && fabsf(dualsense_speaker_duck_gain(h, on) - 0.4f) < 1e-6f);
    g_settings.dualsense_speaker_main = 0;
    dualsense_speaker_sync(pad, true);
    assert(dualsense_speaker_duck_gain(h, on) == 0.0f);

    // A pause empties the controller's speaker: the main ones take over, and keep that sound after it
    fake_paused = true;
    dualsense_speaker_weather_frame();
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);
    fake_paused = false;
    dualsense_speaker_weather_frame();
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);
    fake_now_ns += 500000000ull;
    on = dualsense_speaker_on_voice(slate);
    assert(on && dualsense_speaker_duck_gain(h, on) == 0.0f);

    // Unplugged, the window left, headphones in the controller, switched off: full volume
    dualsense_speaker_set_stream_ready(false);
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);
    dualsense_speaker_set_stream_ready(true);
    dualsense_speaker_sync(pad, false);
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);
    dualsense_speaker_sync(NULL, true);
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);
    fake_ticks_ms += 3000, fake_default_device = "Headset Earphone (DualSense Wireless Controller)";
    dualsense_speaker_sync(pad, true);
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);
    fake_ticks_ms += 3000, fake_default_device = "Speakers (Realtek Audio)";
    g_settings.dualsense_speaker_mode = DS_SPEAKER_OFF;
    dualsense_speaker_sync(pad, true);
    assert(dualsense_speaker_duck_gain(h, on) == 1.0f);

    // Not moved: as before the slider, whoever plays the sound
    g_settings.dualsense_speaker_main = DS_SPEAKER_MAIN_MODE;
    g_settings.dualsense_speaker_mode = DS_SPEAKER_FOCUSED;
    dualsense_speaker_sync(pad, true);
    assert(dualsense_speaker_duck_gain(h, 0) == 0.25f && dualsense_speaker_duck_gain(h, on) == 0.25f);
    dualsense_speaker_reset();
}

static void test_cutscene_movie_and_dialogue_gating(void) {
    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)1;
    g_loader_started = true;
    g_settings.dualsense_speaker_mode = DS_SPEAKER_FOCUSED;
    g_settings.dualsense_speaker_volume = 80;
    fake_default_device = "Speakers (Realtek Audio)";
    fake_paused = fake_in_event = fake_dialogue = false;
    g_movie_playing = 0;
    fake_ticks_ms += 3000;
    dualsense_speaker_sync(pad, true);
    dualsense_speaker_set_stream_ready(true);
    dualsense_speaker_weather_frame();

    int16_t slate_coefs[16] = {19, 29, 39, 49, 59, 69, 79, 89, 12, 23, 34, 45, 56, 67, 78, 90};
    coef_tab_insert((const uint8_t *)slate_coefs, CUE_SLATE_OPEN);
    uint64_t sh = ds_coef_hash((const uint8_t *)slate_coefs);
    assert(dualsense_speaker_duck_gain(sh, 0) == 0.25f);

    // Cutscene (in_event), pre-rendered movie (g_movie_playing), and dialogue must each silence speaker & disable ducking!
    float buf[512];
    for (int kind = 0; kind < 3; kind++) {
        uint32_t ep0 = dualsense_speaker_duck_epoch();
        fake_in_event = (kind == 0);
        g_movie_playing = (kind == 1) ? 1 : 0;
        fake_dialogue = (kind == 2);
        dualsense_speaker_weather_frame();
        assert(dualsense_speaker_duck_epoch() > ep0);
        assert(dualsense_speaker_duck_gain(sh, 0) == 1.0f);  // main cutscene/dialogue audio untouched!
        fake_now_ns += 500000000ull;
        dualsense_speaker_on_voice(slate_coefs);
        trigger_push(CUE_SYNTH_BOW, 0.8f);
        dualsense_speaker_mix(buf, 512);
        assert(rms_of(buf, 512) == 0.0f);

        // Return to gameplay -> ducking & cues resume cleanly!
        uint32_t ep1 = dualsense_speaker_duck_epoch();
        fake_in_event = fake_dialogue = false;
        g_movie_playing = 0;
        dualsense_speaker_weather_frame();
        assert(dualsense_speaker_duck_epoch() > ep1);
        assert(dualsense_speaker_duck_gain(sh, 0) == 0.25f);
    }
    dualsense_speaker_reset();
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

// Cryonis: freezing and shattering a block are cues, the sound the game repeats while aiming isn't (#1676); their bank is
// read out of its pack
static void test_cryonis_cues_and_pack_bank(void) {
    assert(match_cue_name("Sys_Item_IceMaker_Making") < 0);
    assert(match_cue_name("IceMakerBlock_TouchMaking") == CUE_ICE_FREEZE);
    assert(match_cue_name("IceMakerBlock_TouchMaking_End") < 0);
    assert(match_cue_name("IceMakerBlock_Crush") == CUE_ICE_SHATTER);

    static uint8_t pack[0x200];
    memcpy(pack, "SARC\x14\0\xFF\xFE", 8);
    put32(pack + 8, sizeof pack), put32(pack + 0xC, 0x80);  // (the files start here)
    memcpy(pack + 0x14, "SFAT\x0C\0\x02\0", 8);            // two files
    put32(pack + 0x24, 0x01000000), put32(pack + 0x28, 0), put32(pack + 0x2C, 0x10);
    put32(pack + 0x34, 0x01000002), put32(pack + 0x38, 0x20), put32(pack + 0x3C, 0xA0);
    memcpy(pack + 0x40, "SFNT\x08", 5);
    strcpy((char *)pack + 0x48, "other"), strcpy((char *)pack + 0x50, "ice.bars");
    uint8_t *bars = pack + 0xA0;
    memcpy(bars, "BARS", 4), memcpy(bars + 8, "\xFF\xFE", 2), put32(bars + 0xC, 1);
    put32(bars + 0x14, 0x20), put32(bars + 0x18, 0xFFFFFFFFu);
    memcpy(bars + 0x20, "AMTA\xFF\xFE", 6), put32(bars + 0x38, 0x1C);
    memcpy(bars + 0x3C, "STRG", 4), put32(bars + 0x40, 0x14), strcpy((char *)bars + 0x44, "IceMakerBlock_Crush");
    fake_file = pack, fake_file_size = sizeof pack;
    assert(load_pack_bars("pack", "ice.bars") == 1);
    assert(load_pack_bars("pack", "other") == 0 && load_pack_bars("pack", "none.bars") == 0);
    fake_file_size = 0x90;  // (cut short)
    assert(load_pack_bars("pack", "ice.bars") == 0);
    fake_file = NULL;
    assert(load_pack_bars("pack", "ice.bars") == 0);
}

int main(void) {
    test_cryonis_cues_and_pack_bank();
    test_hid_report_and_merging();
    test_hpf_350();
    test_within_ns();
    test_ducking_and_headset_guard();
    test_rain_state_and_fadeout();
    test_zero_work_off_and_runtime_lifecycle();
    test_trigger_pool_and_sync_teardown();
    test_main_speaker_volume();
    test_cutscene_movie_and_dialogue_gating();
    puts("dualsense-speaker: HID routing/merge, 350 Hz HPF, anti-clipping headroom, bow cancel, ducking, headset guard, rain fade-out, cutscene/movie/dialogue gating, Off zero-work, within_ns, Cryonis cues, trigger pool and sync reset checks passed");
    return 0;
}
