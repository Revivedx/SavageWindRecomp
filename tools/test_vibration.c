// Synthetic HID -> SDL checks, with no game files or physical controller. make test-vibration
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "../runtime/hle/vibration.c"
#include "../runtime/services/hid_set.c"

Settings g_settings = {.rumble = true, .rumble_strength = 100};

static uint64_t now;
static unsigned calls;
static uint16_t motor_low, motor_high;
static uint32_t duration;
static int rumble_delay_ms;
static pthread_mutex_t test_sync_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_sync_cond = PTHREAD_COND_INITIALIZER;
static bool block_rumble;
static bool rumble_entered;
static bool rumble_release;
static void sleep_ms(int ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}
Uint64 SDL_GetTicks(void) { return now; }
bool SDL_RumbleGamepad(SDL_Gamepad *pad, Uint16 low, Uint16 high, Uint32 ms) {
    assert(pad);
    pthread_mutex_lock(&test_sync_lock);
    if (block_rumble) {
        rumble_entered = true;
        pthread_cond_broadcast(&test_sync_cond);
        while (!rumble_release) pthread_cond_wait(&test_sync_cond, &test_sync_lock);
    }
    pthread_mutex_unlock(&test_sync_lock);
    if (rumble_delay_ms > 0) sleep_ms(rumble_delay_ms);
    motor_low = low; motor_high = high; duration = ms; calls++;
    return true;
}
static int tension;
static unsigned effects;
static uint8_t effect[47];
static SDL_GamepadType pad_type = SDL_GAMEPAD_TYPE_XBOXONE;
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *pad) { (void)pad; return pad_type; }
bool SDL_SendGamepadEffect(SDL_Gamepad *pad, const void *data, int size) {
    assert(pad && size == sizeof effect);
    memcpy(effect, data, sizeof effect);
    effects++;
    return true;
}
static bool haptics;
static bool fake_spk_on;
static int fake_spk_vol;
bool dualsense_haptics(SDL_Gamepad *pad) { return pad && haptics; }
static unsigned leds, led;
bool SDL_SetGamepadLED(SDL_Gamepad *pad, Uint8 r, Uint8 g, Uint8 b) { assert(pad); led = r << 16 | g << 8 | b; leds++; return true; }
static int life = -1;
bool link_health_read(int *cur_q, int *max_q) { if (life < 0) return false; *cur_q = life; *max_q = 20; return true; }
void dualsense_speaker_sync(SDL_Gamepad *pad, bool focused) { (void)pad; (void)focused; }
void dualsense_cinema_sync(bool haptics_active, bool focused) { (void)haptics_active; (void)focused; }
bool dualsense_speaker_hid_state(int *vol) {
    if (vol) *vol = fake_spk_on ? fake_spk_vol : 0;
    return fake_spk_on;
}
static void update_sync(SDL_Gamepad *pad, bool focused) {
    vibration_update(pad, focused, tension);
    vibration_flush();
}
const char *SDL_GetError(void) { return "test"; }

typedef struct {
    SDL_Gamepad *pad;
    atomic_bool started;
    atomic_bool done;
} PadThreadArg;

static void *pad_close_thread(void *arg) {
    PadThreadArg *a = arg;
    atomic_store(&a->started, true);
    vibration_pad_closed(a->pad);
    atomic_store(&a->done, true);
    return NULL;
}

static void *speaker_off_thread(void *arg) {
    PadThreadArg *a = arg;
    atomic_store(&a->started, true);
    vibration_speaker_off();
    atomic_store(&a->done, true);
    return NULL;
}

// Unrelated HID / settings dependencies. Keep the returned vibration object callable.
static Service returned_service;
Service *service_new(const char *name, ServiceHandler handler, void *state) {
    returned_service = (Service){.name = name, .handler = handler, .state = state};
    return &returned_service;
}
void ipc_return_object(IpcResp *resp, Service *s) { resp->objects[resp->nobjects++] = s; }
KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    (void)size; (void)on_map; (void)handle; abort();
}
uint32_t kernel_create_event(KEvent **event) { (void)event; abort(); }
const char *language_text_code(void) { return "en-US"; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

static IpcResp command(uint32_t cmd, const void *data, uint32_t size) {
    IpcReq req = {.cmd = cmd, .data = data, .data_size = size};
    IpcResp resp = {0};
    hid(NULL, &req, &resp);
    return resp;
}

int main(void) {
    const uint32_t left = 0x00000003, right = 0x00010003;
    SDL_Gamepad *pad = (SDL_Gamepad *)(uintptr_t)1;
    vibration_reset();
    IpcResp resp = command(205, NULL, 0);
    assert(resp.data_size == 1 && resp.data[0] == 1);
    resp = command(203, NULL, 0);
    assert(resp.nobjects == 1 && resp.objects[0]->handler == active_vibration_devices);
    IpcReq activate = {0}; IpcResp activated = {0};
    resp.objects[0]->handler(resp.objects[0], &activate, &activated);
    assert(activated.result == 0);
    resp = command(200, &right, sizeof right);
    assert(resp.data_size == 8 && resp.data[0] == 1 && resp.data[4] == 2);

    // Single-device command: the value starts at byte 4, not at the aligned user id at byte 24.
    uint8_t packet[32] = {0};
    VibrationValue value = {.25f, 160, .5f, 320};
    memcpy(packet, &left, 4); memcpy(packet + 4, &value, sizeof value);
    command(201, packet, sizeof packet);
    update_sync(pad, true);
    assert(motor_low == 16384 && motor_high == 32768 && duration == 100);
    unsigned before = calls;
    now = 49; update_sync(pad, true); assert(calls == before);
    now = 50; update_sync(pad, true); assert(calls == before + 1);
    resp = command(202, packet, 16);
    assert(resp.data_size == sizeof value && memcmp(resp.data, &value, sizeof value) == 0);
    command(201, packet, 4);  // truncated: leave the current effect alone
    assert(vibration_get(left).low_amplitude == .25f);

    uint32_t handles[] = {left, right};
    VibrationValue batch[] = {{.75f, 100, .1f, 200}, {.2f, 180, .9f, 400}};
    IpcReq req = {.cmd = 206, .nx = 2, .x = {
        {(uintptr_t)handles, sizeof handles}, {(uintptr_t)batch, sizeof batch}}};
    resp = (IpcResp){0}; hid(NULL, &req, &resp);
    update_sync(pad, true);
    assert(motor_low == 49151 && motor_high == 58982);
    // Bound iteration by the shorter buffer; an incomplete trailing value must not be read.
    batch[0].low_amplitude = .6f; req.x[1].size = sizeof(VibrationValue) + 1;
    hid(NULL, &req, &resp);
    assert(vibration_get(left).low_amplitude == .6f && vibration_get(right).high_amplitude == .9f);

    // The player's toggle stops active motors without changing the game's HID permission.
    g_settings.rumble = false;
    update_sync(pad, true);
    assert(motor_low == 0 && motor_high == 0 && vibration_permitted());
    command(201, packet, sizeof packet);
    assert(vibration_get(left).low_amplitude == 0);
    vibration_reset();
    assert(!g_settings.rumble);  // returning to the title screen preserves the preference
    g_settings.rumble = true;
    update_sync(pad, true);
    assert(motor_low == 0 && motor_high == 0);  // no stale effect after re-enabling
    command(201, packet, sizeof packet);
    update_sync(pad, true);
    assert(motor_low == 16384 && motor_high == 32768);

    // Rumble strength scales the motor output proportionally.
    g_settings.rumble_strength = 50;
    update_sync(pad, true);
    assert(motor_low == 8192 && motor_high == 16384);
    g_settings.rumble_strength = 100;
    update_sync(pad, true);
    assert(motor_low == 16384 && motor_high == 32768);

    uint8_t allow = 0; command(204, &allow, 1);
    update_sync(pad, true); assert(motor_low == 0 && motor_high == 0);
    command(201, packet, sizeof packet);
    assert(vibration_get(left).low_amplitude == 0);
    allow = 1; command(204, &allow, 1);
    update_sync(pad, true); assert(motor_low == 0);  // do not resume an old effect

    value = (VibrationValue){NAN, 160, INFINITY, 320};
    vibration_send(left, &value); update_sync(pad, true);
    assert(motor_low == 0 && motor_high == 0);
    value = (VibrationValue){-1, 160, 2, 320};
    vibration_send(left, &value); update_sync(pad, true);
    assert(motor_low == 0 && motor_high == 65535);
    value = (VibrationValue){1, 160, 1, 320};
    vibration_send(0x00000103, &value);  // player 2: must not drive player 1
    assert(vibration_get(left).low_amplitude == 0);
    vibration_send(0, &value); assert(vibration_get(left).low_amplitude == 0);
    update_sync(pad, false); assert(motor_high == 0);
    update_sync(pad, true); assert(motor_high == 0);
    vibration_send(0x00002003, &value);  // handheld aliases the same physical controller
    update_sync(pad, true); assert(motor_low == 65535);
    update_sync(NULL, false);
    update_sync(pad, true); assert(vibration_get(left).low_amplitude == 0);
    vibration_send(left, &value); command(210, NULL, 0);
    update_sync(pad, true); assert(motor_low == 0);
    vibration_send(left, &value); vibration_reset();
    update_sync(pad, true); assert(motor_low == 0 && vibration_permitted());

    // Slow blocking SDL_RumbleGamepad (e.g. Bluetooth DualSense on Windows) must not block vibration_update,
    // and rapid updates while in flight must coalesce to the latest request.
    rumble_delay_ms = 40;
    unsigned before_slow = calls;
    double t0 = mono_ms();
    for (int step = 1; step <= 10; step++) {
        value = (VibrationValue){step * 0.1f, 160, 0, 320};
        vibration_send(left, &value);
        vibration_update(pad, true, 0);
    }
    double elapsed = mono_ms() - t0;
    assert(elapsed < 20.0);
    vibration_flush();
    assert(motor_low == 65535 && calls - before_slow < 10);
    vibration_pad_closed(pad);
    rumble_delay_ms = 0;

    // DualSense haptics: the emulated motors stay at zero while the controller's own actuators play the rumble.
    haptics = true;
    vibration_send(3, &(VibrationValue){1, 160, 1, 320});
    update_sync(pad, true);
    assert(motor_low == 0 && motor_high == 0);
    haptics = false;
    now += 100;
    update_sync(pad, true);
    assert(motor_low == 65535 && motor_high == 65535);

    // Adaptive triggers: only on a DualSense, only with the option on, and gone with the bow or the window's focus.
    tension = TENSION_RIGHT;
    g_settings.adaptive_triggers = true;
    update_sync(pad, true); assert(effects == 0);
    pad_type = SDL_GAMEPAD_TYPE_PS5;
    g_settings.adaptive_triggers = false;
    update_sync(pad, true); assert(effects == 0);
    g_settings.adaptive_triggers = true;
    update_sync(pad, true);
    assert(effects == 1 && effect[0] == 0x0c && effect[10] == 0x21 && effect[21] == 0x05);
    assert(effect[11] == 0xc0 && effect[12] == 0x03);  // zones 6-9
    assert((effect[13] | effect[14] << 8 | effect[15] << 16 | effect[16] << 24) == (2 << 18 | 3 << 21 | 5 << 24 | 7 << 27));
    now += 100; update_sync(pad, true); assert(effects == 1);
    tension = TENSION_LEFT; update_sync(pad, true); assert(effects == 2 && effect[10] == 0x05 && effect[21] == 0x21);
    update_sync(pad, false); assert(effects == 3 && effect[10] == 0x05 && effect[21] == 0x05);
    // The lightbar: only with the option on, sent when its colour changes, SDL's blue again once off, and sent again to a
    // controller connected later at the same address.
    assert(leds == 0);
    g_settings.dualsense_lightbar = true;
    update_sync(pad, true); assert(leds == 1 && led == 0x0078C8);
    life = 20; update_sync(pad, true); assert(leds == 2 && led == 0x00B428);
    life = 19; update_sync(pad, true); assert(leds == 2);
    life = 8; update_sync(pad, true); assert(leds == 3 && led == 0xDC9600);
    life = 2; update_sync(pad, false); assert(leds == 3);
    update_sync(pad, true); assert(leds == 4 && led == 0xDC1414);
    vibration_pad_closed(pad);
    update_sync(NULL, true);
    update_sync(pad, true); assert(leds == 5 && led == 0xDC1414);
    g_settings.dualsense_lightbar = false;
    update_sync(pad, true); assert(leds == 6 && led == 0x000040);
    now += 100; update_sync(pad, true); assert(leds == 6);
    vibration_pad_closed(pad);

    // The colour once more, a few seconds after a controller connects or becomes the one in use, and only once (another
    // program, Steam, had set its own); not while the window is in the background, nor with the option off.
    SDL_Gamepad *other = (SDL_Gamepad *)(uintptr_t)2;
    g_settings.dualsense_lightbar = true;
    life = 20;
    unsigned base_leds = leds;
    now += 100; update_sync(pad, true); assert(leds == base_leds + 1);
    now += LED_AGAIN_MS - 1; update_sync(pad, true); assert(leds == base_leds + 1);
    led = 0x0000FF;
    now += 1; update_sync(pad, true); assert(leds == base_leds + 2 && led == 0x00B428);
    for (int i = 0; i < 20; i++) now += 1000, update_sync(pad, true);
    assert(leds == base_leds + 2);
    update_sync(other, true); assert(leds == base_leds + 3);  // (the second controller in use)
    now += LED_AGAIN_MS; update_sync(other, false); assert(leds == base_leds + 3);
    now += 100; update_sync(other, true); assert(leds == base_leds + 4 && led == 0x00B428);
    vibration_pad_closed(other);
    update_sync(other, true); assert(leds == base_leds + 5);  // (connected again)
    now += LED_AGAIN_MS; update_sync(other, true); assert(leds == base_leds + 6);
    g_settings.dualsense_lightbar = false;
    vibration_pad_closed(other);
    base_leds = leds;
    update_sync(pad, true);
    now += LED_AGAIN_MS; update_sync(pad, true); assert(leds == base_leds);
    vibration_pad_closed(pad);

    // DualSense speaker replug at the exact same SDL_Gamepad * address must resend HID 0x02 speaker routing.
    tension = TENSION_NONE;
    g_settings.adaptive_triggers = false;
    fake_spk_on = true;
    fake_spk_vol = 50;
    unsigned base_effects = effects;
    memset(effect, 0, sizeof effect);
    update_sync(pad, true);
    assert(effects == base_effects + 1);
    assert((effect[0] & 0x02) == 0 && (effect[1] & 0x03) == 0);
    assert(effect[5] == dualsense_speaker_hw_volume(50) && effect[7] == 0x30 && effect[37] == 0x00);
    assert(spk_active_pad == pad);

    // Disconnect and immediately replug reusing the exact same pointer (without an intervening NULL frame).
    vibration_pad_closed(pad);
    assert(spk_active_pad == NULL);
    memset(effect, 0, sizeof effect);
    update_sync(pad, true);
    assert(effects == base_effects + 2);
    assert(effect[5] == dualsense_speaker_hw_volume(50) && effect[7] == 0x30 && effect[37] == 0x00);
    assert(spk_active_pad == pad);

    // Disconnect -> NULL frame -> replug reusing the exact same pointer must also resend HID 0x02 routing.
    vibration_pad_closed(pad);
    update_sync(NULL, false);
    memset(effect, 0, sizeof effect);
    update_sync(pad, true);
    assert(effects == base_effects + 3);
    assert(effect[5] == dualsense_speaker_hw_volume(50) && effect[7] == 0x30 && effect[37] == 0x00);

    // vibration_pad_closed() while a speaker-on effect is in flight must wait and leave spk_active_pad == NULL.
    vibration_pad_closed(pad);
    assert(spk_active_pad == NULL);
    pthread_mutex_lock(&test_sync_lock);
    block_rumble = true;
    rumble_entered = false;
    rumble_release = false;
    pthread_mutex_unlock(&test_sync_lock);

    fake_spk_on = true;
    fake_spk_vol = 80;
    unsigned before_inflight_close = effects;
    vibration_update(pad, true, TENSION_NONE);
    pthread_mutex_lock(&test_sync_lock);
    while (!rumble_entered) pthread_cond_wait(&test_sync_cond, &test_sync_lock);
    pthread_mutex_unlock(&test_sync_lock);

    PadThreadArg close_arg = {.pad = pad, .started = false, .done = false};
    pthread_t close_th;
    assert(pthread_create(&close_th, NULL, pad_close_thread, &close_arg) == 0);
    while (!atomic_load(&close_arg.started)) sleep_ms(1);
    sleep_ms(15);
    assert(!atomic_load(&close_arg.done));  // still waiting for inflight_pad == pad to finish

    pthread_mutex_lock(&test_sync_lock);
    block_rumble = false;
    rumble_release = true;
    pthread_cond_broadcast(&test_sync_cond);
    pthread_mutex_unlock(&test_sync_lock);
    pthread_join(close_th, NULL);
    assert(atomic_load(&close_arg.done));
    assert(effects == before_inflight_close + 1);
    assert(spk_active_pad == NULL && inflight_pad == NULL);
    // Subsequent speaker_off must not dereference or send HID to the already-closed pad.
    vibration_speaker_off();
    assert(effects == before_inflight_close + 1);

    // vibration_speaker_off() while a speaker-on effect is in flight must wait for it to finish, then turn speaker off.
    pthread_mutex_lock(&test_sync_lock);
    block_rumble = true;
    rumble_entered = false;
    rumble_release = false;
    pthread_mutex_unlock(&test_sync_lock);

    fake_spk_on = true;
    fake_spk_vol = 90;
    unsigned before_inflight_off = effects;
    vibration_update(pad, true, TENSION_NONE);
    pthread_mutex_lock(&test_sync_lock);
    while (!rumble_entered) pthread_cond_wait(&test_sync_cond, &test_sync_lock);
    pthread_mutex_unlock(&test_sync_lock);

    PadThreadArg off_arg = {.pad = NULL, .started = false, .done = false};
    pthread_t off_th;
    assert(pthread_create(&off_th, NULL, speaker_off_thread, &off_arg) == 0);
    while (!atomic_load(&off_arg.started)) sleep_ms(1);
    sleep_ms(15);
    assert(!atomic_load(&off_arg.done));  // must wait for in-flight speaker-on before checking spk_active_pad

    pthread_mutex_lock(&test_sync_lock);
    block_rumble = false;
    rumble_release = true;
    pthread_cond_broadcast(&test_sync_cond);
    pthread_mutex_unlock(&test_sync_lock);
    pthread_join(off_th, NULL);
    assert(atomic_load(&off_arg.done));
    assert(effects == before_inflight_off + 2);
    assert(effect[5] == 0x00 && effect[7] == 0x00 && effect[37] == 0x00);
    assert(spk_active_pad == NULL && inflight_pad == NULL);
    fake_spk_on = false;
    vibration_pad_closed(pad);

    puts("vibration: HID packets, batching, motors, focus, disconnect, async rumble, speaker replug/in-flight and reboot checks passed");
    return 0;
}
