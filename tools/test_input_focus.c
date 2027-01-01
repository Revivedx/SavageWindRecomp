// Focus changes with a real SDL virtual gamepad, without game files or a renderer.
// Linux: clang -O1 -ffunction-sections -fdata-sections -Iruntime $(pkg-config --cflags sdl3) \
// tools/test_input_focus.c -Wl,--gc-sections $(pkg-config --libs sdl3) -lm -o /tmp/test_input_focus
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle.h"
// PE/COFF retains `used` registration entries. This harness calls the HID reader directly.
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
// (virtual controllers have no serial number)
#include <SDL3/SDL.h>
static SDL_JoystickID serial_id[2];
static const char *serial_text[2];
static const char *test_serial(SDL_Gamepad *p) {
    for (int i = 0; i < 2; i++)
        if (serial_id[i] && SDL_GetGamepadID(p) == serial_id[i]) return serial_text[i];
    return NULL;
}
#define SDL_GetGamepadSerial test_serial
#include "../runtime/hle/input.c"
uint64_t quick_drop_action_filter_buttons(uint64_t b) { return b; }
#include "test_pointer_disabled.h"
int bind_pad_family(int type, int vendor, int product, const char *name, bool first) { (void)type, (void)vendor, (void)product, (void)name, (void)first; return 0; }

GameSites g_site;
const char *g_game_version;  // (no game: the bow is idle)
uint64_t g_heap_max;
void sheikah_cursor_use(SDL_Window *w) { (void)w; }
int game_opt_get(int id) { (void)id; return 0; }  // (the game's defaults: no jump swap)
bool game_opt_live(int id) { (void)id; return false; }
Settings g_settings;
bool bind_pad_letters_update(void) { return false; }
void bind_pad_connected(void) {}
void bind_pad_note(uint32_t id) { (void)id; }
int16_t g_bind_key[BIND_KEY_COUNT], g_bind_pad[BIND_KEY_COUNT];
int16_t g_bind_key2[BIND_KEY_COUNT], g_bind_pad2[BIND_KEY_COUNT];  // (second bindings: none, as bindings.c act_init)
int bind_host(int dev, int slot, bool alt) { (void)dev; (void)slot; (void)alt; abort(); }
__attribute__((constructor)) static void no_second_bindings(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) g_bind_pad2[i] = -1;
}
uint64_t g_watch_lo, g_watch_hi;
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
static bool captured;
static int sensor_events;
static bool vibrating;

bool menu_input_captured(void) { return captured; }
void equip_set_step(int by) { (void)by; }
static bool binding_capture;
bool bind_capture_active(int *dev, int *slot, int *ms_left) { (void)dev, (void)slot, (void)ms_left; return binding_capture; }
bool menu_cursor_free(void) { return false; }
void motion_tilt_held(bool held) { (void)held; }
void motion_mouse(float x, float y) { (void)x; (void)y; }
void motion_pads(SDL_Gamepad *in_use, SDL_Gamepad *const *p, int n) { (void)in_use; (void)p; (void)n; }
void motion_pad_removed(SDL_Gamepad *p) { (void)p; }
bool motion_pad_pressed(SDL_JoystickID id, uint64_t ns) { (void)id; (void)ns; return false; }
bool motion_pads_twins(SDL_JoystickID a, SDL_JoystickID b) { (void)a; (void)b; return false; }
bool motion_pad_sensor_only(SDL_Gamepad *p) { (void)p; return false; }
SDL_JoystickID motion_sensor_pad(void) { return pad ? SDL_GetGamepadID(pad) : 0; }  // (the controller in use's)
void motion_sensor_event(const SDL_Event *e) { (void)e; sensor_events++; }
void motion_device_sensor_event(const SDL_Event *e) { (void)e; }
void vibration_update(SDL_Gamepad *p, bool focused, int tension) { (void)p; (void)tension; vibrating = focused; }
void vibration_pad_closed(SDL_Gamepad *p) { (void)p; }
void bind_pad_restarted(void) {}
uint64_t renderer_present_count(void) { return 0; }
static uint64_t test_now_ns;
uint64_t plat_now_ns(void) { return test_now_ns; }
void plat_accessibility_shortcuts(bool allow) { (void)allow; }

// PE linkers also keep exported helpers from input.c. These paths are outside this harness.
static _Noreturn void unexpected_helper(void) { fputs("unexpected runtime helper\n", stderr); abort(); }
Cpu *kernel_current_cpu(void) { unexpected_helper(); }
void watch_arm(void) { unexpected_helper(); }
int bind_pad_from_name(const char *name) { (void)name; unexpected_helper(); }
int bind_slot_from_name(const char *name) { (void)name; unexpected_helper(); }
bool bind_capture_event(const SDL_Event *e) { (void)e; unexpected_helper(); }
void bind_capture_begin(int dev, int slot) { (void)dev; (void)slot; unexpected_helper(); }
void bind_reset(int dev) { (void)dev; unexpected_helper(); }
// (per-action bindings: none here, the Switch layer answers)
uint64_t act_scan_keys(uint64_t b, int (*held)(int)) { (void)b; (void)held; return 0; }
uint64_t act_scan_pad(uint64_t b, uint32_t host) { (void)b; (void)host; return 0; }
uint64_t act_gameplay_buttons(uint64_t raw, int (*held)(int), uint32_t host) { (void)held; (void)host; return raw; }
uint64_t act_game_buttons(uint64_t raw, int (*held)(int), uint32_t host) { (void)held; (void)host; return raw; }
uint64_t act_scope_buttons(uint64_t raw, int (*held)(int), uint32_t host) { (void)held; (void)host; return raw; }
bool act_window_confirm(bool talk, int (*held)(int), uint32_t host) { (void)talk; (void)held; (void)host; return false; }
void act_publish(uint64_t keys, uint64_t pads) { (void)keys; (void)pads; }
void prompt_text_poll(void) {}
uint64_t act_poll(bool live, uint64_t buttons, int crouch_mode, int scope_mode) {
    (void)live; (void)crouch_mode; (void)scope_mode; return buttons;
}
bool act_cycle_live(void) { return false; }
bool act_sprint_custom(void) { return false; }
void act_jump_swap(bool on) { (void)on; }
void act_moving(bool on) { (void)on; }
void act_added(uint64_t set) { (void)set; }
bool bench_active(void) { return false; }
void motion_script(float p, float r, float ps, float ys) { (void)p; (void)r; (void)ps; (void)ys; unexpected_helper(); }
// (the control endpoint, the virtual gyro and the DSU poll: off here)
bool control_enabled(void) { return false; }
bool control_fly_toggle(void) { unexpected_helper(); }
void control_fly_wheel(float notches) { (void)notches; unexpected_helper(); }
// (the free camera, hle/freecam.c: off here)
bool freecam_active(void) { return false; }
void freecam_toggle(void) { abort(); }
void freecam_key(int scancode, bool down) { (void)scancode; (void)down; abort(); }
void freecam_pad_buttons(uint32_t buttons) { (void)buttons; }  // (camera path keys: off with the free camera)
void freecam_mouse(float dx, float dy) { (void)dx; (void)dy; abort(); }
void freecam_pad(float lx, float ly, float rx, float ry, float up, float down, bool fast, bool slow) {
    (void)lx; (void)ly; (void)rx; (void)ry; (void)up; (void)down; (void)fast; (void)slow;
}
void control_input_frame(uint64_t frame) { (void)frame; }
void photo_pad(uint32_t buttons) { (void)buttons; }
void control_input_apply(uint64_t *b, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) { (void)b; (void)lx; (void)ly; (void)rx; (void)ry; }
bool pc_gyro_keyboard_active(void) { return false; }
void pc_gyro_scene_tick(void) {}
bool motion_has_sensors(void) { return false; }
bool motion_turning(void) { return false; }
void motion_keyboard(int p, int r, int y, bool c) { (void)p; (void)r; (void)y; (void)c; }
void motion_mouse_yaw(float s) { (void)s; unexpected_helper(); }
void motion_dualstick(float lx, float ly, float rx, float ry, double dt, bool reset) { (void)lx; (void)ly; (void)rx; (void)ry; (void)dt; (void)reset; unexpected_helper(); }
void motion_poll(void) {}
bool framepace_title_ui(void) { return false; }
bool framepace_loading_ui(void) { return false; }
bool framepace_game_over_ui(void) { return false; }
bool framepace_game_over_quit_ui(void) { return false; }
bool game_over_step(GameOver *g, uint64_t now, bool on, bool menu, bool modal, bool loading, bool player) {
    (void)g, (void)now, (void)on, (void)menu, (void)modal, (void)loading, (void)player;
    return false;
}
static bool game_menu, quick_menu, game_map, game_event;
volatile int g_movie_playing;
bool framepace_menu_ui(void) { return game_menu; }
bool framepace_quick_ui(void) { return quick_menu; }
bool framepace_map_ui(void) { return game_map; }
bool framepace_in_event(void) { return game_event; }
bool ui_scope_up(void) { return false; }
bool framepace_dialogue_ui(void) { return false; }
bool game_options_hold_a(void) { return false; }  // (runtime/ui/game_options.mm: the Achievements page)

static void focus(bool on) {
    SDL_Event e = {0};
    e.type = on ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST;
    assert(!input_user_blocked(&e));
    input_handle_event(&e);
}

static void pump(void) {
    SDL_UpdateJoysticks();
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (!input_user_blocked(&e)) input_handle_event(&e);
}

static void sample_raw(uint64_t buttons, bool tilted, uint64_t raw) {
    uint64_t state[5] = {0};
    uint32_t id = 0;
    Cpu c = {0};
    c.x[0] = (uintptr_t)state;
    c.x[1] = (uintptr_t)&id;
    fill_state(&c);
    uint64_t directions = tilted ? (1ull << 18) | (1ull << 17) | (1ull << 20) | (1ull << 23) : 0;
    if (state[1] != (buttons | directions))
        fprintf(stderr, "buttons: expected %#llx, got %#llx\n",
                (unsigned long long)(buttons | directions), (unsigned long long)state[1]);
    assert(state[1] == (buttons | directions));
    assert(input_buttons_now() == raw);
    int32_t *sticks = (int32_t *)((uint8_t *)state + 16);
    if (tilted) assert(sticks[0] > 16000 && sticks[1] > 16000 && sticks[2] < -16000 && sticks[3] < -16000);
    else assert(!sticks[0] && !sticks[1] && !sticks[2] && !sticks[3]);
    assert(*(uint32_t *)((uint8_t *)state + 32) == 1);  // still connected while unfocused
}

static void sample(uint64_t buttons, bool tilted) { sample_raw(buttons, tilted, buttons); }
static void steering_axes(int32_t key_x, int32_t key_y, int32_t pad_y, bool riding,
                          int32_t expected_x, int32_t expected_y) {
    key_lx = key_x;
    key_ly = key_y;
    pad_lx = 0;
    pad_ly = pad_y;
    script_lx = script_ly = 0;
    g_site.horse_cam_lr = 0x1234;
    horse_cam_ns = riding ? test_now_ns : 0;

    uint64_t state[5] = {0};
    uint32_t id = 0;
    Cpu c = {0};
    c.x[0] = (uintptr_t)state;
    c.x[1] = (uintptr_t)&id;
    fill_state(&c);
    int32_t *sticks = (int32_t *)((uint8_t *)state + 16);
    assert(sticks[0] == expected_x && sticks[1] == expected_y);
}

static void controls(SDL_Joystick *joy, bool held) {
    assert(SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, held));
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, held ? 32767 : -32768));
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, held ? 32767 : -32768));
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, held ? 25000 : 0));
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, held ? -25000 : 0));
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHTX, held ? -25000 : 0));
    assert(SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHTY, held ? 25000 : 0));
    pump();
}

static void right_stick_sample(int32_t input_x, uint64_t elapsed_ms, int32_t expected_x) {
    uint64_t state[5] = {0};
    uint32_t id = 0;
    Cpu c = {0};
    c.x[0] = (uintptr_t)state;
    c.x[1] = (uintptr_t)&id;
    pad_rx = input_x;
    pad_ry = 5000;
    test_now_ns += elapsed_ms * 1000000;
    fill_state(&c);
    assert(*(int32_t *)((uint8_t *)state + 24) == expected_x);
    assert(*(int32_t *)((uint8_t *)state + 28) == 5000);
    uint64_t directions = expected_x > 16000 ? 1ull << 22 : expected_x < -16000 ? 1ull << 20 : 0;
    assert((state[1] & ((1ull << 20) | (1ull << 22))) == directions);
}

static void menu_stick_rebound(void) {
    game_menu = true;
    right_stick_sample(28000, 0, 28000);
    right_stick_sample(-19000, 8, -19000);  // default: filter off

    g_settings.menu_stick_debounce = true;
    right_stick_sample(28000, 0, 28000);
    right_stick_sample(0, 4, 0);
    right_stick_sample(-19000, 8, 0);     // rebound after crossing center
    right_stick_sample(0, 8, 0);
    right_stick_sample(28000, 8, 28000);  // a repeated flick in the same direction
    right_stick_sample(-19000, 8, 0);     // center can fall between polls
    right_stick_sample(-19000, 39, 0);
    right_stick_sample(-19000, 1, -19000);  // a held reversal is accepted after the window
    right_stick_sample(29000, 5, 29000);  // a firm reversal is immediate

    game_menu = false;
    right_stick_sample(-19000, 5, -19000);  // camera input bypasses the filter
    quick_menu = true;
    right_stick_sample(-28000, 8, -28000);
    right_stick_sample(19000, 5, 0);
    quick_menu = false;
    game_map = game_menu = true;
    right_stick_sample(19000, 5, 19000);

    game_menu = game_map = g_settings.menu_stick_debounce = false;
    pad_rx = pad_ry = 0;
}

// A window's second confirm button (fill_state): only a press made in the window counts, and a held one never twice (#1874)
static void window_confirm_answers_once(void) {
    const uint64_t a = 1ull << BTN_A;
    // Interact talks to someone and is still down as the talk comes up: no answer until it is pressed again
    assert(!(window_confirm(0, WINDOW_NONE, true) & a));
    assert(!(window_confirm(0, WINDOW_TALK, true) & a) && !(window_confirm(0, WINDOW_TALK, true) & a));
    assert(!(window_confirm(0, WINDOW_TALK, false) & a));
    assert(window_confirm(0, WINDOW_TALK, true) & a);
    // the press that answered a question stays one press through the item's window that comes after, whichever reads it
    assert(window_confirm(a, WINDOW_ITEM, false) & a);
    assert(window_confirm(0, WINDOW_TALK, true) & a);
    assert(!(window_confirm(0, WINDOW_TALK, false) & a));
    // back in play the button is no A
    assert(window_confirm(0, WINDOW_TALK, true) & a);
    assert(!(window_confirm(0, WINDOW_NONE, true) & a));
    // the window's own button, down from before, is left as the game had it
    assert(window_confirm(a, WINDOW_NONE, true) & a);
    assert(window_confirm(a, WINDOW_TALK, true) & a);
    window_confirm(0, WINDOW_NONE, false);
}

// Controls > Pause when the controller disconnects: a controller connects, a button is pressed on it, and it goes away
static SDL_JoystickID connect_pad(uint16_t vendor) {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = vendor;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    assert(id);
    pump();
    return id;
}
static void disconnect_pad(SDL_JoystickID id) {
    assert(SDL_DetachVirtualJoystick(id));
    pump();
}
static SDL_JoystickID play_pad(int device) {
    SDL_JoystickID id = connect_pad(1);
    test_now_ns += 10000000000ull;  // (in use for a while)
    for (int i = 0; i < npads; i++)  // (a real one may be connected too)
        if (SDL_GetGamepadID(pads[i]) == id) pad_use(pads[i]);
    assert(pad && SDL_GetGamepadID(pad) == id);
    last_device = device;
    return id;
}
static void lose_pad(int device) { disconnect_pad(play_pad(device)); }
static bool plus(uint64_t ms) {  // (Plus is held at the next poll, this much later)
    uint64_t state[5] = {0};
    uint32_t id = 0;
    Cpu c = {0};
    test_now_ns += ms * 1000000;
    c.x[0] = (uintptr_t)state, c.x[1] = (uintptr_t)&id;
    fill_state(&c);
    return state[1] >> BTN_PLUS & 1;
}
static bool pauses(void) {  // (a second in play, then Plus; the game's menu opens and is closed again)
    if (plus(0) || plus(900)) return false;
    const bool on = plus(150);
    game_menu = true;
    assert(!plus(10));
    game_menu = false;
    assert(!plus(0) && !plus(1050));  // closed by the player: it stays closed
    return on;
}
static void pad_loss(void) {
    focus(true);
    lose_pad(DEVICE_PAD);
    assert(!pauses());  // (off)
    g_settings.pause_on_pad_loss = true;
    lose_pad(DEVICE_KEYBOARD);
    assert(!pauses());  // (the player was on the keyboard)
    lose_pad(DEVICE_PAD);
    assert(pauses());
    focus(false);  // (in the background too)
    lose_pad(DEVICE_PAD);
    assert(pauses());
    focus(true);

    lose_pad(DEVICE_PAD);  // the game doesn't take it: once a second, up to 10 s
    int presses = 0;
    plus(0);
    for (int i = 0; i < 300; i++) {
        const bool on = plus(50);
        assert(!on || (i + 1) % 20 < 3);
        if (on && (i + 1) % 20 == 0) presses++;
    }
    assert(presses == 9 && !pad_lost);

    // gone first, then back at once on the cable: play goes on, and the next loss counts from its own start
    lose_pad(DEVICE_PAD);
    assert(!plus(0) && !plus(700));
    SDL_JoystickID id = connect_pad(1);
    assert(!plus(0) && !plus(400) && !plus(1000));
    last_device = DEVICE_KEYBOARD;
    disconnect_pad(id);
    lose_pad(DEVICE_PAD);
    assert(pauses());

    // on the cable first, then the wireless one goes: the same maker, and the serial numbers don't say otherwise
    static const struct { uint16_t vendor; const char *wireless, *cable; uint64_t ms; bool pause; } move[] = {
        {1, NULL, NULL, 2000, false}, {1, "a", "a", 2000, false}, {1, "a", NULL, 2000, false},
        {1, "a", "b", 2000, true}, {2, NULL, NULL, 2000, true}, {1, "a", "a", 6000, true}};
    for (int i = 0; i < (int)(sizeof move / sizeof *move); i++) {
        SDL_JoystickID idle = connect_pad(1), wireless = play_pad(DEVICE_PAD), cable = connect_pad(move[i].vendor);
        serial_id[0] = wireless, serial_id[1] = cable;
        serial_text[0] = move[i].wireless, serial_text[1] = move[i].cable;
        test_now_ns += move[i].ms * 1000000;
        disconnect_pad(wireless);
        if (!move[i].pause) assert(pad && SDL_GetGamepadID(pad) == cable);
        assert(pauses() == move[i].pause);
        last_device = DEVICE_KEYBOARD;
        disconnect_pad(cable);
        disconnect_pad(idle);
    }

    bool *const wait[] = {&game_event, &quick_menu, &captured};  // a cutscene or a talk, the quick menus, the F1 menu
    for (int i = 0; i < 3; i++) {
        *wait[i] = true;
        lose_pad(DEVICE_PAD);
        assert(!plus(0) && !plus(5000) && !plus(20000));
        *wait[i] = false;
        assert(pauses());
        *wait[i] = true;  // back before it ends
        lose_pad(DEVICE_PAD);
        id = connect_pad(1);
        *wait[i] = false;
        assert(!pauses());
        last_device = DEVICE_KEYBOARD;
        disconnect_pad(id);
    }
    game_menu = true;  // asleep in the pause menu: nothing, then or once it closes
    lose_pad(DEVICE_PAD);
    assert(!plus(0));
    game_menu = false;
    assert(!pauses());

    g_movie_playing = 1;
    lose_pad(DEVICE_PAD);
    assert(!plus(0) && !plus(5000));
    g_movie_playing = 0;
    assert(!plus(0) && plus(1050));
    key_buttons = 1ull << BTN_B;  // the player goes on with the keyboard
    assert(!plus(10));
    key_buttons = 0;
    assert(!plus(1000));

    lose_pad(DEVICE_PAD);
    pad_lost_reset();  // the game restarts in place
    assert(!pauses());
    g_settings.pause_on_pad_loss = false;
}

int main(void) {
    window_confirm_answers_once();
    // Force SDL to deliver background events: the runtime must enforce its own focus policy.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    SDL_VirtualJoystickDesc desc = {0};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    desc.name = "Focus test";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    assert(id);
    SDL_Joystick *joy = SDL_OpenJoystick(id);
    assert(joy);
    pad = SDL_OpenGamepad(id);  // use the virtual pad even when a physical controller is connected
    assert(pad);
    for (int i = 0; i < BIND_PAD_COUNT; i++) g_bind_pad[i] = -1;
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_EAST;
    g_bind_pad[BIND_ZL] = PADB_LTRIGGER;
    g_bind_pad[BIND_ZR] = PADB_RTRIGGER;
    g_settings.stick_deadzone[0] = g_settings.stick_deadzone[1] = 0.1f;
    const uint64_t held = (1ull << BTN_A) | (1ull << BTN_ZL) | (1ull << BTN_ZR);
    pump();
    assert(pad);
    focus(true);
    controls(joy, true);
    sample(held, true);

    // The overlay consumes the release of the Confirm press that opened it. Returning input to the game
    // must not replay that press, and a fresh press must still work.
    captured = true;
    input_reset();
    assert(SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, false));
    SDL_UpdateJoysticks();
    assert(!SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST));
    SDL_FlushEvent(SDL_EVENT_GAMEPAD_BUTTON_UP);
    input_reset();
    captured = false;
    sample(0, false);
    controls(joy, false);
    controls(joy, true);
    sample(held, true);

    // game_menu_swap_ab: the right button is B there. It was down when the menu opened, so it says
    // nothing until it is let go, and the same when the menu closes under it.
    const uint64_t triggers = held & ~(1ull << BTN_A);
    g_settings.game_menu_swap_ab = true;
    sample(held, true);
    game_menu = true;
    for (int i = 0; i < 3; i++) sample(triggers, true);
    controls(joy, false);
    sample(0, false);
    controls(joy, true);
    sample(triggers | 1ull << BTN_B, true);
    game_menu = false;
    for (int i = 0; i < 3; i++) sample(triggers, true);
    controls(joy, false);
    sample(0, false);
    controls(joy, true);
    sample(held, true);
    g_settings.game_menu_swap_ab = false;
    game_menu = true;
    sample(held, true);  // (off: the menus read A as ever, held or not)
    game_menu = false;
    sample(held, true);

    // Controls > Confirm button chosen on the game's own page with A held: that press doesn't turn into B
    game_menu = true;
    const int16_t right = g_bind_pad[BIND_A], bottom = g_bind_pad[BIND_B];
    g_bind_pad[BIND_A] = bottom, g_bind_pad[BIND_B] = right;
    for (int i = 0; i < 3; i++) sample(triggers, true);
    controls(joy, false);
    sample(0, false);
    controls(joy, true);
    sample(triggers | 1ull << BTN_B, true);
    g_bind_pad[BIND_A] = right, g_bind_pad[BIND_B] = bottom;
    for (int i = 0; i < 3; i++) sample(triggers, true);
    controls(joy, false);
    sample(0, false);
    controls(joy, true);
    sample(held, true);
    game_menu = false;
    sample(held, true);

    // Losing focus must release cached input even if no further controller event arrives.
    focus(false);
    sample(0, false);
    assert(!vibrating);
    controls(joy, false);
    last_device = DEVICE_KEYBOARD;
    controls(joy, true);
    sample(0, false);
    assert(input_last_device() == DEVICE_KEYBOARD);
    SDL_Event sensor = {0};
    sensor.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    sensor.gsensor.which = id;
    if (!input_user_blocked(&sensor)) input_handle_event(&sensor);
    assert(sensor_events == 0);

    // Controls > Allow Controller in background: the same held pad keeps driving the game, its sensors and its
    // rumble; the switch's own edge re-samples it without a new controller event.
    input_mouse_update(NULL);  // (the window loop's turn: keeps input_mouse_update's own edge in step)
    g_settings.controller_unfocused = true;
    input_mouse_update(NULL);
    sample(held, true);
    assert(vibrating);
    input_handle_event(&sensor);
    assert(sensor_events == 1);
    sensor_events = 0;
    SDL_Event pad_press = {0};
    pad_press.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    pad_press.gbutton.which = id;
    pad_press.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
    // The overlay no longer takes the pad away here: with the switch on its events still reach menu_handle_event.
    captured = true;
    assert(!input_user_blocked(&sensor) && !input_user_blocked(&pad_press));
    captured = false;
    // Turning the switch off releases the held pad with no focus change (the window loop's own edge).
    g_settings.controller_unfocused = false;
    input_mouse_update(NULL);
    sample(0, false);
    assert(!vibrating);
    assert(input_user_blocked(&sensor) && input_user_blocked(&pad_press));

    // Regaining focus samples the current controls, without needing a new button/axis event.
    focus(true);
    sample(held, true);
    input_handle_event(&sensor);
    assert(sensor_events == 1);
    controls(joy, false);
    sample(0, false);
    captured = true;
    controls(joy, true);
    sample(0, false);
    focus(false);
    captured = false;
    sample(0, false);

    // Scripted input remains usable for unattended tests while the window is unfocused.
    script_buttons = 1ull << BTN_B;
    sample(1ull << BTN_B, false);
    // Sorting consumes X for the guest, while edge detection still sees the
    // held physical button. Other inputs and the next press remain usable.
    uint64_t x = 1ull << BTN_X, b = 1ull << BTN_B;
    script_buttons = x | b;
    input_consume_buttons(x);
    for (int i = 0; i < 5; i++) sample_raw(b, false, x | b);
    script_buttons = b;
    sample(b, false);
    script_buttons = x;
    sample(x, false);
    input_consume_buttons(x);
    input_reset();
    sample(x, false);
    input_consume_buttons(x);
    input_reboot_reset();
    sample(x, false);
    script_buttons = 0;
    host_test = true;
    test_pad = 1u << SDL_GAMEPAD_BUTTON_EAST;
    recompute_pad();
    sample(1ull << BTN_A, false);
    test_pad = 0;
    recompute_pad();
    sample(0, false);
    host_test = false;
    SDL_Event synthetic = {0};
    synthetic.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    synthetic.gbutton.which = TEST_DEVICE;
    assert(!input_user_blocked(&synthetic));

    // An initially unfocused window need not receive a FOCUS_LOST event.
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    assert(SDL_InitSubSystem(SDL_INIT_VIDEO));
    SDL_Window *hidden = SDL_CreateWindow("Focus test", 64, 64, SDL_WINDOW_HIDDEN);
    assert(hidden);
    focus(true);
    sample(held, true);
    // Controls > Input source = Keyboard/Mouse ignores real virtual gamepad buttons, sticks, sensors & rumble
    g_settings.input_source = INPUT_SOURCE_KBM;
    int sensors_before = sensor_events;
    SDL_Event se = {0};
    se.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    se.gsensor.which = id;
    input_handle_event(&se);
    recompute_pad();
    vibration_update(pad, pad_focused() && !host_test, 0);
    sample(0, false);
    assert(!vibrating && sensor_events == sensors_before && input_last_device() == DEVICE_KEYBOARD);
    // Gameplay toggles (toggle_zl) must stay active in Keyboard/Mouse mode even though pad_menu is true!
    g_settings.toggle_zl = true;
    key_buttons = 1ull << BTN_ZL;
    sample_raw(1ull << BTN_ZL, false, 1ull << BTN_ZL);
    key_buttons = 0;
    sample_raw(1ull << BTN_ZL, false, 0);  // stays toggled on -> proves in_play/in_menu isn't broken by pad_menu!
    g_settings.toggle_zl = false;
    sample(0, false);
    // Switching to Controller restores live gamepad buttons, sticks, vibration & locks prompts to controller
    g_settings.input_source = INPUT_SOURCE_CONTROLLER;
    recompute_pad();
    vibration_update(pad, pad_focused() && !host_test, 0);
    sample(held, true);
    assert(vibrating && input_last_device() == DEVICE_PAD);
    g_settings.input_source = INPUT_SOURCE_AUTO;
    recompute_pad();
    sample(held, true);

    input_focus_update(hidden);
    sample(0, false);
    SDL_DestroyWindow(hidden);

    assert(SDL_DetachVirtualJoystick(id));
    pump();
    sample(0, false);
    SDL_CloseJoystick(joy);

    // While mounted, keyboard forward is suppressed when steering; other input sources stay unchanged.
    focus(true);
    test_now_ns = 1000000000;
    g_site.horse_cam_lr = 0;
    horse_cam_ns = test_now_ns;
    cam_caller(0x1234, test_now_ns);
    assert(!horse_riding());
    g_site.horse_cam_lr = 0x1234;
    cam_caller(0x1234, test_now_ns);
    assert(horse_riding());
    steering_axes(32767, 32767, 0, true, 32767, 0);
    steering_axes(-32767, 32767, 0, true, -32767, 0);
    steering_axes(0, 32767, 0, true, 0, 32767);
    steering_axes(-32767, 0, 0, true, -32767, 0);
    steering_axes(32767, 32767, 5000, true, 32767, 5000);
    steering_axes(32767, 32767, 0, false, 32767, 32767);

    // the bow's state: a bow that broke stays at "shot", and doesn't count as drawn for ever (#1676)
    const uint64_t s = 1000000000;
    assert(bow_settled(BOW_IDLE, 10 * s) == BOW_IDLE && bow_settled(BOW_DRAW, 10 * s) == BOW_DRAW);
    assert(bow_settled(BOW_DRAW, 60 * s) == BOW_DRAW);  // (held drawn for as long as the player likes)
    assert(bow_settled(BOW_SHOT, 61 * s) == BOW_SHOT && bow_settled(BOW_SHOT, 62 * s) == BOW_SHOT);
    assert(bow_settled(BOW_SHOT, 63 * s) == BOW_IDLE && bow_settled(BOW_SHOT, 90 * s) == BOW_IDLE);
    assert(bow_settled(BOW_NOCK, 91 * s) == BOW_NOCK && bow_settled(BOW_SHOT, 92 * s) == BOW_SHOT);  // (the next bow)
    assert(bow_settled(5, 93 * s) == BOW_IDLE);

    menu_stick_rebound();
    pad_loss();
    SDL_Quit();
    puts("input focus and menu stick checks passed");
}

uint64_t quick_replace_buttons(uint64_t b) { return b; }
void tilinkbeats_input(uint64_t *b, int32_t *rx, int32_t *ry, bool p, uint64_t r, uint64_t l, uint64_t rt) { (void)b, (void)rx, (void)ry, (void)p, (void)r, (void)l, (void)rt; }
bool tilinkbeats_wheel(float notches) { (void)notches; return false; }
bool tilinkbeats_key(int key) { (void)key; return false; }

bool ui_layout_mirror_rotate(void) { return false; }
