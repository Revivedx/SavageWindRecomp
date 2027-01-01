// Controller input: SDL keyboard/gamepad -> nn::hid Npad state.
//
// Both go through the player's bindings (runtime/hle/bindings.c has the defaults: keyboard and mouse laid out for
// BOTW, controller by position, Switch A = east). Keyboard bindings can name mouse buttons; the mouse's motion turns
// the camera (the right stick) while the cursor is held in the window, or tilts the controller while the tilt key is
// held (motion controls: runtime/hle/motion.c, which also takes the controller's gyroscope and accelerometer).
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../platform.h"
#include "../control.h"
#include "../game_sites.h"
#include "../nvn/nvn.h"
#include "../nvn/renderer.h"
#include "../settings.h"
#include "../map_strip.h"
#include "../input_bind.h"
#include "pad_retry.h"
#include "../framepace.h"
#include "../benchmark.h"
#include "../game_over.h"
#include "../motion.h"
#include "../mouse_pace.h"
#include "../pc_gyro_scene.h"
#include "../vibration.h"
#include "../framepace.h"
#include "../prof.h"
#include "../pc_cursor.h"
#include "../pc_bow.h"
#include "../sheikah_cursor.h"
#include "../game_flags.h"
#include "../quick_drop_action.h"
#include "../tilinkbeats.h"

extern bool freecam_active(void);

enum {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y, BTN_LSTICK, BTN_RSTICK, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
    BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN
};

_Static_assert(BTN_DOWN == BIND_DOWN && BTN_ZL == BIND_ZL, "bindings follow the button bits");

static _Atomic uint64_t key_buttons, pad_buttons;
// A contextual action consumes a held button until release, while observers
// still read the raw snapshot to detect the next physical press.
static _Atomic uint64_t consumed_buttons;
void input_consume_buttons(uint64_t buttons) { atomic_fetch_or(&consumed_buttons, buttons); }
static uint64_t unconsumed_buttons(uint64_t buttons) {
    return buttons & ~atomic_fetch_and(&consumed_buttons, buttons);
}

static _Atomic int map_key_x,map_key_y;
void input_pc_map_axes(float out[2]) { out[0]=map_key_x;out[1]=map_key_y; }
static _Atomic uint64_t escape_buttons;
static _Atomic bool pc_menu_active;
// Quick inventory replacement's selector (runtime/quick_replace.c) takes the left click as A (replace) and the right
// click as B (Back). The selector stamps every frame it is open (input_replace_mouse); a click pressed while that stamp
// is fresh is held here instead of reaching the PC pointer (which ignores clicks over the quick selector) or the
// bindings (left click is Y there, sorting), and so is its release. A selector gone by any path stops taking clicks
// within three frames.
extern uint64_t renderer_present_count(void);
static _Atomic uint64_t replace_mouse_until;  // present count up to which the selector counts as open (0: closed)
static _Atomic unsigned replace_clicks;       // held clicks: 1 left, 2 right
void input_replace_mouse(bool open) { atomic_store(&replace_mouse_until, open ? renderer_present_count() + 3 : 0); }
uint64_t input_replace_clicks(void) { return atomic_load(&replace_clicks); }
// Controls > Mouse bow aiming (runtime/pc_bow.h): the right button held and the left button's clicks, from the main
// thread's events; the state machine runs where the game reads the controller
static _Atomic bool pc_bow_wanted;
static _Atomic unsigned pc_bow_shots;
static PcBow pc_bow;
static unsigned pc_bow_seen_shots;

static bool kbm_blocked(void);
static bool kbd_blocked(void);
static bool pad_blocked(void);

static uint64_t pc_bow_sample(void) {
    extern bool menu_cursor_free(void);
    // (turned off, or the cursor freed, while drawing: the arrow is put away rather than shot)
    if (!g_settings.pc_bow || menu_cursor_free() || kbm_blocked()) pc_bow_wanted = false;
    uint64_t now = plat_now_ns();
    bool wanted = pc_bow_wanted && !pc_menu_active;
    if (pc_bow.aiming != wanted) pc_bow_aim(&pc_bow, wanted, now);
    unsigned shots = pc_bow_shots;
    if (shots != pc_bow_seen_shots) { pc_bow_fire(&pc_bow, now); pc_bow_seen_shots = shots; }
    return pc_bow_buttons(&pc_bow, now);
}
// Main thread: Esc opens inventory in play and backs out of an existing menu.
// Keep its release independent of the current screen and of player bindings.
void input_pc_escape(bool down) {
    if (down && kbm_blocked()) {
        escape_buttons = 0;
        return;
    }
    escape_buttons = down ? 1ull << (pc_menu_active ? BTN_B : BTN_PLUS) : 0;
}
static _Atomic int32_t key_lx, key_ly, key_rx, key_ry, pad_lx, pad_ly, pad_rx, pad_ry;
static _Atomic int32_t menu_lx, menu_ly;
static _Atomic bool menu_confirm;
static uint8_t keys_down[SDL_SCANCODE_COUNT];
// The interactive map's (runtime/map_strip.h): a key, mouse button or controller button pressed for it stays its own
// until it is let go, so that no binding of it reaches the game, whatever closes meanwhile
static uint8_t strip_keys[SDL_SCANCODE_COUNT], strip_mouse[8];
static uint32_t strip_pad;
static _Atomic uint32_t host_buttons;  // pad state, including trigger pseudo-buttons
static uint8_t mouse_down[8];  // SDL_BUTTON_LEFT .. X2 (keyboard bindings BIND_MOUSE + button)
static SDL_Gamepad *pad;
static _Atomic int64_t sampling;
static _Atomic bool win_focused = true;  // main thread writes; guest input polls read

// The whole controller device stays live with the window in the background (Controls); keyboard and mouse do not.
static bool pad_focused(void) {
    return !pad_blocked() && (win_focused || g_settings.controller_unfocused);
}

// Host keys / buttons held by a test script (SAVAGEWIND_HOST_INPUT, input_frame): they go through the bindings
static uint8_t test_keys[SDL_SCANCODE_COUNT];
static _Atomic uint32_t test_pad;
static _Atomic int32_t test_lx, test_ly, test_rx, test_ry;  // ("lstick" and "rstick" in SAVAGEWIND_HOST_INPUT)
static _Atomic bool host_test;  // (then a real controller is left out: the player's own pad must not spoil the test)
// Controls > Input source (a test's own keys and buttons always count)
static bool kbm_blocked(void) { return !settings_kbm_allowed() && !host_test; }
static bool kbd_blocked(void) { return (!settings_kbm_allowed() || g_settings.input_source == INPUT_SOURCE_PAD_MOUSE) && !host_test; }
static bool pad_blocked(void) { return !settings_pad_allowed() && !host_test; }
// The quick menu with the PC pointer on: the pointer has nothing to click there and drops the left and right clicks, but
// the menu's prompts show the button bound to each (Sort is the left click by default), and that click did nothing
// (#1839). A click bound to a prompt on screen is held here as that button, until its release; the others are dropped.
static _Atomic uint64_t quick_clicks[2];  // (what the left and the right button hold)
static uint64_t quick_click_buttons(void) { return atomic_load(&quick_clicks[0]) | atomic_load(&quick_clicks[1]); }
extern bool pc_cursor_quick_menu(void);
static uint64_t quick_click_prompt(int button) {
    extern bool quick_inventory_sort_hint(void);
    extern int quick_drop_hint_state(void);
    if (!pc_cursor_quick_menu() || kbd_blocked()) return 0;
    int drop = quick_drop_hint_state(), host = BIND_MOUSE + button;
    uint64_t shown = (quick_inventory_sort_hint() ? 1ull << BIND_Y : 0) | (drop == 2 ? 1ull << BIND_X : 0) |
                     (drop >= 1 && drop <= 3 ? 1ull << BIND_B : 0);  // (quick_drop.c: 2 Drop can be used, 1-3 Back)
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if ((shown >> i & 1) && (g_bind_key[i] == host || g_bind_key2[i] == host)) return 1ull << i;
    return 0;
}
static _Atomic int last_device;  // DEVICE_*: what the player used last
static _Atomic bool user_touched_kbd;
static _Atomic uint64_t pad_used_ns;  // when a controller's button or stick was last used
#define PAD_MOTION_HOLD_NS 2000000000ull
static _Atomic bool pad_hid_cursor;  // a controller was used since the mouse last moved: the pointer is hidden (#1481)
static _Atomic bool tilt_held;  // the tilt binding: the mouse tilts the controller instead of turning the camera
bool input_tilt_active(void) { return tilt_held; }
extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up (it has the keys / pad)

static bool profiler_key_available(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key[i] == SDL_SCANCODE_F6 || g_bind_key2[i] == SDL_SCANCODE_F6) return false;
    return !menu_input_captured();
}

// The gyro keys work: in a shrine apparatus (runtime/pc_gyro_scene.c) with Controls > Shrine keyboard gyro on
static bool pc_gyro_enabled(void) { return g_settings.pc_gyro && pc_gyro_keyboard_active(); }

static int held_key(int sc) {
    if (sc > BIND_MOUSE && sc <= BIND_MOUSE_LAST) return mouse_down[sc - BIND_MOUSE] && !strip_mouse[sc - BIND_MOUSE];
    return sc > 0 && sc < SDL_SCANCODE_COUNT && ((keys_down[sc] && !strip_keys[sc]) || test_keys[sc]);
}

// A key (or mouse button) pressed with the interactive map up: whether it is the strip's, and then what it does. Closed,
// only the opening key; open, the arrows and Enter and the keys of the d-pad too, whatever else they are bound to (Up,
// Down and a D-pad Down that isn't the opening key do nothing: they don't move the map under the strip either).
static bool strip_press(int host, SDL_Keymod mod) {
    if (!host || !map_strip_up() || menu_input_captured() || kbd_blocked()) return false;
    if (host == bind_host(BIND_DEV_KEY, BIND_MAP_PLACES, false) || host == bind_host(BIND_DEV_KEY, BIND_MAP_PLACES, true)) {
        map_strip_act(STRIP_OPEN);
        return true;
    }
    if (!map_strip_open()) return false;
    const bool enter = host == SDL_SCANCODE_RETURN || host == SDL_SCANCODE_KP_ENTER;
    if (enter && (mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) return false;  // (Alt+Enter: fullscreen)
#define BOUND(slot) (host == g_bind_key[slot] || host == g_bind_key2[slot])
    if (host == SDL_SCANCODE_LEFT) map_strip_act(STRIP_PREV);
    else if (host == SDL_SCANCODE_RIGHT) map_strip_act(STRIP_NEXT);
    else if (enter) map_strip_act(STRIP_SWITCH);
    else if (BOUND(BIND_LEFT)) map_strip_act(STRIP_PREV);
    else if (BOUND(BIND_RIGHT)) map_strip_act(STRIP_NEXT);
    else if (BOUND(BIND_UP)) map_strip_act(STRIP_SWITCH);
    else return BOUND(BIND_DOWN) || host == SDL_SCANCODE_UP || host == SDL_SCANCODE_DOWN;
#undef BOUND
    return true;
}

static int menu_key(int sc) {
    for (int i = 0; i < BIND_KEY_COUNT; i++)  // a player's binding takes priority (not the interactive map's: only its own there)
        if (i != BIND_MAP_PLACES && (g_bind_key[i] == sc || g_bind_key2[i] == sc)) return 0;
    return held_key(sc);
}

// Enter / keypad Enter select in the game's menus (the A button, which E is bound to by default). A modified Enter is
// left to Alt+Enter, the fullscreen toggle (runtime/ui/menu.mm), so it does not also confirm something on the way.
static int menu_enter(void) {
    if (held_key(SDL_SCANCODE_LALT) || held_key(SDL_SCANCODE_RALT) ||
        held_key(SDL_SCANCODE_LGUI) || held_key(SDL_SCANCODE_RGUI)) return 0;
    return menu_key(SDL_SCANCODE_RETURN) || menu_key(SDL_SCANCODE_KP_ENTER);
}

// A key for the game's buttons and sticks: while the gyro keys work, the keys bound to them are theirs (they share the
// camera's I / J / K / L by default); anywhere else every binding works as it always does
static int game_key(int sc) {
    if (kbd_blocked()) return 0;
    if (pc_gyro_enabled() && sc)
        for (int i = BIND_GYRO_UP; i <= BIND_GYRO_CENTER; i++)
            if (sc == g_bind_key[i] || sc == g_bind_key2[i]) return 0;
    return held_key(sc);
}
static int game_key_slot(int slot) {
    return game_key(g_bind_key[slot]) || (g_bind_key2[slot] && game_key(g_bind_key2[slot]));
}
// ... and with the menus closed and the window focused (main thread)
static bool gyro_keys_live(void) {
    return pc_gyro_enabled() && (win_focused || pad_focused()) && !menu_input_captured() && !framepace_menu_ui() && !framepace_title_ui();
}

static bool held_pad(int slot) {
    int h = g_bind_pad[slot], h2 = g_bind_pad2[slot];
    return (h >= 0 && h < PADB_HOST_COUNT && (host_buttons >> h & 1)) ||
           (h2 >= 0 && h2 < PADB_HOST_COUNT && (host_buttons >> h2 & 1));
}

static bool held_gyro(int slot) {
    if (held_pad(slot) && pad_focused()) return true;
    if (!win_focused || kbd_blocked()) return false;
    return held_key(g_bind_key[slot]) || (g_bind_key2[slot] && held_key(g_bind_key2[slot]));
}

extern void equip_set_step(int by);  // runtime/equip_set.c
static _Atomic bool durability_down;
bool input_durability_down(void) { return durability_down; }

// The armor sets' keys act once per press. A key still held when the menu closes is not a new press.
static void armor_set_keys(void) {
    static bool was[2];
    for (int i = 0; i < 2; i++) {
        bool down = ((pad_focused() || host_test) && held_pad(BIND_ARMOR_NEXT + i)) ||
                    (((win_focused && !kbd_blocked()) || host_test) && game_key_slot(BIND_ARMOR_NEXT + i));
        if (down && !was[i] && !menu_input_captured()) equip_set_step(i ? -1 : 1);
        was[i] = down;
    }
}

// Combine both devices so releasing one does not cancel the other.
static void recompute_motion(void) {
    armor_set_keys();
    bool stick = (pad_focused() || host_test) && held_pad(BIND_DURABILITY);
    bool key = ((win_focused && !kbd_blocked()) || host_test) && game_key_slot(BIND_DURABILITY);
    durability_down = !menu_input_captured() && (stick || key);
    if (gyro_keys_live())
        motion_keyboard(held_gyro(BIND_GYRO_DOWN) - held_gyro(BIND_GYRO_UP),
                        held_gyro(BIND_GYRO_RIGHT) - held_gyro(BIND_GYRO_LEFT),
                        held_gyro(BIND_GYRO_TURN_RIGHT) - held_gyro(BIND_GYRO_TURN_LEFT),
                        held_gyro(BIND_GYRO_CENTER));
    else motion_keyboard(0, 0, 0, false);
    bool kbd_tilt = !kbd_blocked() && game_key_slot(BIND_TILT) && win_focused;
    bool tilt = (kbd_tilt || (held_pad(BIND_TILT) && pad_focused())) && !menu_input_captured();
    if (tilt != tilt_held) {
        motion_tilt_held(tilt);
        tilt_held = tilt;
    }
}

// Through the bindings (runtime/hle/bindings.c: g_bind_key), read on every key event, so a rebind applies at once.
static void recompute_keyboard(void) {
    if (kbd_blocked()) {
        map_key_x = map_key_y = 0;
        key_buttons = 0;
        act_publish(0, ~0ull);
        key_lx = key_ly = key_rx = key_ry = 0;
        menu_lx = menu_ly = 0;
        menu_confirm = false;
        recompute_motion();
        return;
    }
    map_key_x=held_key(SDL_SCANCODE_D)-held_key(SDL_SCANCODE_A);
    map_key_y=held_key(SDL_SCANCODE_W)-held_key(SDL_SCANCODE_S);
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (game_key_slot(i)) b |= 1ull << i;
    key_buttons = b;
    act_publish(act_scan_keys(b, game_key), ~0ull);  // actions read their own host keys
    int tilt = game_key_slot(BIND_WALK) ? 13107 : 32767;  // walk: 40% (BOTW walks below about half)
    key_lx = (game_key_slot(BIND_LS_RIGHT) - game_key_slot(BIND_LS_LEFT)) * tilt;
    key_ly = (game_key_slot(BIND_LS_UP) - game_key_slot(BIND_LS_DOWN)) * tilt;
    key_rx = (game_key_slot(BIND_RS_RIGHT) - game_key_slot(BIND_RS_LEFT)) * 32767;
    key_ry = (game_key_slot(BIND_RS_UP) - game_key_slot(BIND_RS_DOWN)) * 32767;
    menu_lx = (menu_key(SDL_SCANCODE_RIGHT) - menu_key(SDL_SCANCODE_LEFT)) * 32767;
    menu_ly = (menu_key(SDL_SCANCODE_UP) - menu_key(SDL_SCANCODE_DOWN)) * 32767;
    menu_confirm = menu_enter();  // publish here; guest polls must not read the keyboard arrays or bindings
    recompute_motion();
}

// A controller's stick with a radial dead zone (Controls page, a fraction of full tilt): within it the stick reads 0,
// past it the tilt is rescaled so it still starts from 0 and reaches full. The Switch's input service has one, and
// the game counts on it: its menus mute a stick when they open until the stick is back within 1% of center
// (FUN_7100fe8dc0, 1.8.2), so a stick resting a few percent off center (most do) stayed muted in the map and menus,
// and a worn one drifted in play.
static void dead_zone(_Atomic int32_t *x, _Atomic int32_t *y, int32_t rx, int32_t ry, float dz) {
    double m = sqrt((double)rx * rx + (double)ry * ry) / 32767;
    if (m <= dz || m <= 0) { *x = 0, *y = 0; return; }
    double k = (m >= 1 ? 1 : (m - dz) / (1 - dz)) / m;
    *x = (int32_t)lround(rx * k), *y = (int32_t)lround(ry * k);
}

// Controller buttons (and the triggers as buttons) -> Switch buttons through g_bind_pad; the sticks stay the sticks.
static void recompute_pad(void) {
    if (!pad_focused() && !host_test) {
        pad_buttons = 0;
        host_buttons = 0;
        recompute_motion();
        act_publish(~0ull, 0);
        pad_lx = pad_ly = pad_rx = pad_ry = 0;
        return;
    }
    uint32_t host = test_pad;
    if (pad && !host_test) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)i)) host |= 1u << i;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    }
    {   // The free camera (hle/freecam.c): both stick clicks together turn it on and off (with the Controls option off they
        // only turn it off); while it is on the controller moves it and the game sees the controller at rest
        extern void freecam_toggle(void), freecam_pad(float lx, float ly, float rx, float ry, float up, float down, bool fast,
                                                      bool slow);
        extern void photo_pad(uint32_t buttons);
        static bool combo_was;
        bool combo = pad && !host_test && (g_settings.freecam_sticks || freecam_active()) && (host >> SDL_GAMEPAD_BUTTON_LEFT_STICK & 1) && (host >> SDL_GAMEPAD_BUTTON_RIGHT_STICK & 1);
        if (combo && !combo_was) freecam_toggle();
        combo_was = combo;
        if (combo) host &= ~(1u << SDL_GAMEPAD_BUTTON_LEFT_STICK | 1u << SDL_GAMEPAD_BUTTON_RIGHT_STICK);  // (not to the game)
        if (freecam_active()) {
            _Atomic int32_t lx, ly, rx, ry;
            lx = ly = rx = ry = 0;
            if (pad && !host_test) {
                dead_zone(&lx, &ly, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY),
                          g_settings.stick_deadzone[0]);
                dead_zone(&rx, &ry, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY),
                          g_settings.stick_deadzone[1]);
                if (g_settings.rstick_rotation & 3) {
                    int32_t tx = rx, ty = ry;
                    input_rotate_stick(&tx, &ty, g_settings.rstick_rotation);
                    rx = tx; ry = ty;
                }
                freecam_pad(lx / 32767.0f, ly / 32767.0f, rx / 32767.0f, ry / 32767.0f,
                            SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) / 32767.0f,
                            SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) / 32767.0f,
                            host >> SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER & 1, host >> SDL_GAMEPAD_BUTTON_LEFT_SHOULDER & 1);
                photo_pad(host);  // (hle/photo.c: the d-pad's filter, hour and picture)
                extern void freecam_pad_buttons(uint32_t buttons);
                freecam_pad_buttons(host);
            }
            pad_buttons = 0;
            host_buttons = 0;  // (the bindings see nothing either: the free camera has the controller)
            recompute_motion();
            act_publish(~0ull, 0);
            pad_lx = pad_ly = pad_rx = pad_ry = 0;
            return;
        }
        freecam_pad(0, 0, 0, 0, 0, 0, false, false);
        photo_pad(0);
        { extern void freecam_pad_buttons(uint32_t buttons); freecam_pad_buttons(0); }
    }
    {   // The interactive map's own controller button (Controls), when it has one: D-pad Down goes on through input_buttons_now
        static uint32_t was;
        uint32_t mine = 0;
        for (int alt = 0; alt < 2; alt++) {
            int h = alt ? g_bind_pad2[BIND_MAP_PLACES] : g_bind_pad[BIND_MAP_PLACES];
            if (h >= 0 && h < PADB_HOST_COUNT) mine |= 1u << h;
        }
        if ((host & ~was & mine) && map_strip_up() && !menu_input_captured()) {
            strip_pad |= host & ~was & mine;
            map_strip_act(STRIP_OPEN);
        }
        was = host;
        strip_pad &= host;
        host &= ~strip_pad;
    }
    host_buttons = host;
    recompute_motion();
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if ((g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT && (host >> g_bind_pad[i] & 1)) ||
            (g_bind_pad2[i] >= 0 && g_bind_pad2[i] < PADB_HOST_COUNT && (host >> g_bind_pad2[i] & 1))) b |= 1ull << i;
    pad_buttons = b;
    act_publish(~0ull, act_scan_pad(b, host));  // actions read their own host buttons
    // Fly mode (test builds): the press of its controller button toggles it. Not while the menu or a rebind has the pad
    // (the held state is still tracked, so letting go of a button that was just bound does not toggle).
    static bool fly_was_down;
    int fly_host = g_bind_pad[BIND_FLY], fly_host2 = g_bind_pad2[BIND_FLY];
    bool fly_down = (fly_host >= 0 && fly_host < PADB_HOST_COUNT && (host >> fly_host & 1)) ||
                    (fly_host2 >= 0 && fly_host2 < PADB_HOST_COUNT && (host >> fly_host2 & 1));
    if (fly_down && !fly_was_down && control_enabled() && !menu_input_captured() && !bind_capture_active(NULL, NULL, NULL))
        control_fly_toggle();
    fly_was_down = fly_down;
    if (!pad || host_test) pad_lx = test_lx, pad_ly = test_ly, pad_rx = test_rx, pad_ry = test_ry;
    else {
        dead_zone(&pad_lx, &pad_ly, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX),
                  -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY), g_settings.stick_deadzone[0]);
        dead_zone(&pad_rx, &pad_ry, SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX),
                  -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY), g_settings.stick_deadzone[1]);
        if (g_settings.rstick_rotation & 3) {
            int32_t rx = pad_rx, ry = pad_ry;
            input_rotate_stick(&rx, &ry, g_settings.rstick_rotation);
            pad_rx = rx; pad_ry = ry;
        }
    }
    if (held_pad(BIND_WALK)) { pad_lx = pad_lx * 13107 / 32767; pad_ly = pad_ly * 13107 / 32767; }
}

// The overlay consumes controller events, so the game may never see the release of the press that opened it.
// Discard that cached sample. The main thread will read the gamepad again on the next event.
void input_reset(void) {
    pad_buttons = 0;
    host_buttons = 0;
    pad_lx = pad_ly = pad_rx = pad_ry = 0;
    act_publish(~0ull, 0);
    consumed_buttons = 0;
    escape_buttons = 0;
    pc_bow_wanted = false;
    memset(keys_down, 0, sizeof keys_down);
    memset(mouse_down, 0, sizeof mouse_down);
    memset(strip_keys, 0, sizeof strip_keys);
    memset(strip_mouse, 0, sizeof strip_mouse);
    map_strip_drop();
    recompute_keyboard();
}

// ---- mouse camera
// While the game has the window (focused, no overlay menu, no scripted run) the cursor is held in it (SDL relative
// mode). Its motion turns the camera through the game's own camera input (below) when the game code has the patches
// for it (tools/patches.py _cam_stick, _cam_pitch), else, and wherever no camera reads it (the map), it becomes the
// right stick: speed in pixels per second, scaled so that about 1200 px/s is a full tilt at sensitivity 1, plus a
// small offset past the game's own stick dead zone so slow motion still turns it. SAVAGEWIND_MOUSE_SCALE (px/s for
// a full tilt) and SAVAGEWIND_MOUSE_DEADZONE (0..1) tune that.
static _Atomic int64_t mouse_dx_milli, mouse_dy_milli;  // motion since the last stick sample, 1/1000 pixel
static _Atomic int64_t cam_dx_milli, cam_dy_milli;      // a test script's motion since the last camera frame (input_cam_frame)
static MousePace cam_pace;                              // the mouse's, handed out evenly over the frames (mouse_pace.h)
static pthread_mutex_t cam_pace_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool mouse_held;                         // relative mode on (main thread decides, game thread reads)

// The camera's own input. Every camera action reads the right stick through one function, which the runtime answers
// while the mouse has the camera (rt_cam_stick), and turns by what it gives x its speeds x the frame's length (the
// VFR ratio: 1 per 30th of a second). The mouse gives its motion in the frame (input_cam_frame, at the frame's VFR
// update) in degrees - 0.022 per count x the sensitivity, as Quake and Source count it - over the turn a full tilt
// makes in that frame: CAM_DEG_PER_TILT per 30th of a second (CameraChase's yaw at the game's default camera speed:
// 1.6 x 1.78 x its lngStickScale, 1). Neither clamped to the stick's circle (no top speed) nor curved (no dead zone,
// no square), so a frame's turn is the mouse's motion in it, at any frame rate (laid evenly over it: mouse_pace.h).
// Both axes alike: the cameras turn the horizontal part CAM_YAW_PER_PITCH times as fast as the vertical one (the
// game's 1.78 for the horizontal stick speed), so the vertical part gets that much more of the mouse's motion. The
// chase-like cameras square the vertical part once more: rt_cam_pitch leaves that out for the mouse, scaled to turn
// as far as the horizontal part (CAM_PITCH_LINEAR: unsquared, CameraChase's vertical part turns 2.089 degrees a 30th
// of a second for 1, measured; the yaw 2.848). The bow's camera (CameraAiming) and a held item's (CameraAiming2)
// scale the two apart again (lngStickScale 0.7 and latStickScale 1; 0.8 and 1.5): rt_cam_pitch_scale gives their
// vertical part the horizontal part's scale. Each camera's own speed stays (the bow's 0.7, its zoom's 0.42, the
// scope's 0.5...), and so do the game's camera speed setting and its Camera X-axis / Y-axis options (Inverted: the
// cameras' controller turns the stick around for them, the runtime the mouse's motion, rt_cam_reverse).
// SAVAGEWIND_MOUSE_NATIVE=0 moves the right stick instead; SAVAGEWIND_MOUSE_LOG=<n> logs n camera input reads (the
// caller, the input and, from CameraChase's main update, the angles it starts from).
#define CAM_DEG_PER_COUNT 0.022
#define CAM_YAW_PER_PITCH 1.78
#define CAM_DEG_PER_TILT (1.6 * CAM_YAW_PER_PITCH)
#define CAM_PITCH_LINEAR (float)(CAM_DEG_PER_TILT / (2.0892 * CAM_YAW_PER_PITCH))
static bool test_pad_used;            // SAVAGEWIND_HOST_INPUT pressed a controller's button ("pad:"): the prompts follow it
static bool test_mouse;               // SAVAGEWIND_HOST_INPUT moves the mouse ("mouse:"): taken as held
static _Atomic uint64_t cam_read_ns;  // the last camera input read (rt_cam_stick): a camera runs, through the patch
static _Atomic bool cam_mouse;        // the mouse gives this frame's camera input ...
static float cam_vx, cam_vy;          // ... this one (game thread, input_cam_frame)
static _Atomic int cam_reverse;       // the game's Camera X-axis / Y-axis options: Inverted (bits 0 / 1, rt_cam_reverse)

// A mouse event (main thread), at the time SDL says it came: the clock plat_now_ns counts, from another start
static void cam_mouse_add(const SDL_Event *e) {
    static int64_t start;
    if (!start) start = (int64_t)plat_now_ns() - (int64_t)SDL_GetTicksNS();
    pthread_mutex_lock(&cam_pace_lock);
    mouse_pace_add(&cam_pace, (uint64_t)((int64_t)e->motion.timestamp + start), e->motion.xrel, e->motion.yrel);
    pthread_mutex_unlock(&cam_pace_lock);
}
static void cam_mouse_forget(void) {
    cam_dx_milli = cam_dy_milli = 0;
    pthread_mutex_lock(&cam_pace_lock);
    mouse_pace_reset(&cam_pace);
    pthread_mutex_unlock(&cam_pace_lock);
}

static int cam_log_left(void) {
    static int n = -1;
    if (n < 0) n = getenv("SAVAGEWIND_MOUSE_LOG") ? atoi(getenv("SAVAGEWIND_MOUSE_LOG")) : 0;
    return n > 0 ? n-- : 0;
}

static bool cam_native_on(void) {
    static int on = -1;
    if (on < 0) on = !getenv("SAVAGEWIND_MOUSE_NATIVE") || atoi(getenv("SAVAGEWIND_MOUSE_NATIVE")) != 0;
    return on;
}

// A camera read its input through the patch in the last quarter second: the mouse is the camera's, not the stick's
static bool cam_reading(void) {
    uint64_t t = cam_read_ns;
    return cam_native_on() && t && plat_now_ns() - t < 250000000;
}
// (runtime/pc_cursor.c: a message box while the camera still takes input is speech over play, not a conversation)
bool input_cam_live(void) { return cam_reading(); }

// At a shrine apparatus (or with the tilt key held, without a gyroscope): the sticks turn the virtual controller
// (runtime/hle/motion.c motion_dualstick; with a gyroscope only while it lies still), and R3 / L3 recenter it
static bool dualstick_on(void) {
    return pad && !host_test && (pc_gyro_keyboard_active() || (tilt_held && !motion_has_sensors())) &&
           !menu_input_captured() && !framepace_menu_ui() && !framepace_title_ui();
}

// runtime/hle/framepace.c rt_vfr_update, once a frame: the mouse's motion since the last frame, over the frame's
// length (ratio: its VFR ratio, which the cameras multiply their turn by)
void input_cam_frame(float ratio) {
    pc_cursor_frame();
    pc_menu_active = framepace_menu_ui() || framepace_title_ui() || pc_cursor_active();
    if (pc_menu_active) pc_bow_wanted = false;
    pc_gyro_scene_tick();
    if (dualstick_on()) {  // (ratio: this frame's length in 30 fps frames)
        uint64_t held = pad_buttons;
        bool reset = (held >> BTN_RSTICK & 1) || (pc_gyro_keyboard_active() && (held >> BTN_LSTICK & 1));
        motion_dualstick(pad_lx / 32767.0f, pad_ly / 32767.0f, pad_rx / 32767.0f, pad_ry / 32767.0f,
                         ratio > 0.05f && ratio < 10.0f ? ratio / 30.0 : 1.0 / 60.0, reset);
    }
    double dx, dy;
    pthread_mutex_lock(&cam_pace_lock);
    mouse_pace_take(&cam_pace, plat_now_ns(), &dx, &dy);
    pthread_mutex_unlock(&cam_pace_lock);
    dx += (double)atomic_exchange(&cam_dx_milli, 0) / 1000.0, dy += (double)atomic_exchange(&cam_dy_milli, 0) / 1000.0;
    if ((dx != 0 || dy != 0) && cam_log_left())
        LOG("[mouse] frame: %.1f %.1f counts, ratio %.3f, held %d/%d\n", dx, dy, ratio, (int)mouse_held, (int)test_mouse);
    extern bool bench_active(void);  // (a benchmark's camera is its own, #1330)
    if (!cam_native_on() || kbm_blocked() || !(mouse_held || test_mouse) || !g_settings.mouse_camera || tilt_held || (dx == 0 && dy == 0) || bench_active()) {
        cam_mouse = false;
        return;
    }
    if (g_settings.mirrored_world && !pc_menu_active) dx = -dx;
    double k = CAM_DEG_PER_COUNT * g_settings.mouse_sens / (CAM_DEG_PER_TILT * (ratio > 0.05f ? ratio : 0.05f));
    cam_vx = (float)(dx * k);
    cam_vy = (float)(-dy * k * CAM_YAW_PER_PITCH * g_settings.mouse_sens_y * (g_settings.mouse_invert_y ? -1 : 1));  // (Controls > Mouse vertical sensitivity)
    cam_mouse = true;
}

// Riding is detected through the camera: CameraHorse reads the right stick through rt_cam_stick, from a call site
// (its lr) that no other camera uses. While it was read in the last quarter second Link is riding.
#define CAM_CALLER_NS 250000000ull
static _Atomic uint64_t horse_cam_ns;  // CameraHorse's last read (game thread)

static uint64_t horse_cam_lr(void) {
    return g_site.horse_cam_lr;
}

static void cam_caller(uint64_t lr, uint64_t now) {
    uint64_t site = horse_cam_lr();
    if (site && lr == site) horse_cam_ns = now;
}

static bool horse_riding(void) {
    if (!horse_cam_lr()) return false;
    uint64_t t = horse_cam_ns;
    return t && plat_now_ns() - t < CAM_CALLER_NS;
}

static void horse_keyboard_stick(int32_t *klx, int32_t *kly) {
    if (!horse_riding() || !*klx) return;
    if (*kly > 0) *kly = 0;                     // (#290) W + A/D: pure lateral steering
    else if (*kly < 0) *klx = *klx * 40 / 100;  // (#1154) S + A/D: keep inside rear braking cone (~22 deg) while steering
}

// Link is on a horse or the Master Cycle Zero (vulkan/exec.c: frame generation moves his box with him, and what he rides
// is in it then). The cycle: the game asks its accelerate action every frame while Link rides it (bindings.c).
bool rt_link_mounted(void) {
    extern bool act_cycle_live(void);
    return horse_riding() || act_cycle_live();
}

// What Link hangs from or stands on that is outside the box frame generation moves with him on foot (vulkan/exec.c): 1,
// the paraglider; 2, the shield he surfs on; 0, neither. In 1.9.0 the player's state flags are at +0xcec: bit 15 is on
// from the paraglider opening until it closes or he lands, and bit 23 of the next word while he surfs. Guest memory
// read as it is, checked to lie in the heap.
int rt_link_gear(void) {
    if (!g_site.player_info || !g_game_version || strcmp(g_game_version, "1.9.0")) return 0;
    uint64_t pinfo = *(const volatile uint64_t *)(uintptr_t)g_site.player_info;
    if (pinfo < HEAP_BASE || pinfo + 0x68 > HEAP_BASE + HEAP_MAX) return 0;
    uint64_t player = *(const volatile uint64_t *)(uintptr_t)(pinfo + 0x60);
    if (player < HEAP_BASE || player + 0xcf4 > HEAP_BASE + HEAP_MAX) return 0;
    const volatile uint32_t *flags = (const volatile uint32_t *)(uintptr_t)(player + 0xcec);
    return flags[0] >> 15 & 1 ? 1 : flags[1] >> 23 & 1 ? 2 : 0;
}

#define AIM_MIN_INPUT 0.08f  // (CameraAiming's smallest input it turns by, with a margin: rt_cam_stick)

// CameraAiming's return address after its camera stick input, in 1.9.0 (the function of tools/game_sites.py
// cam_pitch_aim; not a site of its own, which would make every player build the game library again for it): taken
// only when the code there is the one expected (ldr s0, [sp, #0x50]; fcmp s0, #0.0), else the mouse's motion is left
// as it is
static uint64_t aim_cam_lr(void) {
    static uint64_t lr = 1;
    if (lr == 1) {
        uint64_t at = g_game_version && !strcmp(g_game_version, "1.9.0") ? 0x7000bf0a44ull : 0;
        const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)at;
        lr = at && w[0] == 0xbd4053e0u && w[1] == 0x1e202008u ? at : 0;
        LOG("[mouse] aiming camera's input %s\n", lr ? "found: small motion held back until it turns by it" : "not found");
    }
    return lr;
}

// The cameras that aim (the bow, its zoom and the scope; an item or a rune; the one at 0x7000c12824) turn by the
// gyroscope only while the stick reads exactly 0, as it does at rest on the console. A controller's stick never does with
// a small dead zone (Controls > Stick dead zone 0): motion aiming was dead then (#1712). Their return addresses after the
// stick input, in 1.9.0, taken only when the code there compares the stick's two values with 0.
static uint64_t g_stick_lr;  // (the camera whose stick input is being worked out: game thread)
static bool gyro_cam(uint64_t lr) {
    static uint64_t known[3];
    static bool checked;
    if (!checked) {
        checked = true;
        static const struct { uint64_t at; uint32_t first; } k[3] = {
            {0x7000bf0a44ull, 0xbd4053e0u}, {0x7000bf2af8ull, 0xbd405be0u}, {0x7000c12824ull, 0xbc5f83a0u}};
        int n = 0;
        for (int i = 0; i < 3 && g_game_version && !strcmp(g_game_version, "1.9.0"); i++) {
            const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)k[i].at;
            if (w[0] == k[i].first && w[1] == 0x1e202008u) known[i] = k[i].at, n++;
        }
        LOG("[motion] aiming cameras found: %d of 3 (a resting stick's noise leaves them to the gyroscope)\n", n);
    }
    return lr && (lr == known[0] || lr == known[1] || lr == known[2]);
}

// Whether the stick's value for a camera (the game's, at v) is only a resting stick's noise: a tilt within GYRO_REST_TILT,
// less what Controls > Stick dead zone takes (it rescales the tilt past it from 0; the default 10 % takes it all), as the
// game makes it a value (1.9.0 0x7000d57fe0: its own 0.5 % dead zone, the rest over 0.99, squared). Not AIM_MIN_INPUT,
// the aiming cameras' smallest turn: its 0.08 is a 28 % tilt, so small tilts stopped turning them, in all of play with a
// camera mod that makes one of them the camera of play (#1772).
#define GYRO_REST_TILT 0.08f
static bool gyro_rest(const float *v) {
    float dz = g_settings.stick_deadzone[1];
    float t = dz < GYRO_REST_TILT ? (GYRO_REST_TILT - dz) / (1 - dz) : 0;  // (the noise left past the dead zone)
    float k = t > 0.005f ? (t - 0.005f) / 0.99f : 0;
    return v[0] * v[0] + v[1] * v[1] < k * k * k * k;
}

// tools/patches.py _cam_stick: the camera's stick input (two floats at out) when the mouse gives it; 0: the stick's
int rt_cam_stick(uint64_t out, uint64_t lr) {
    cam_read_ns = plat_now_ns();
    cam_caller(lr, cam_read_ns);
    g_stick_lr = lr;
    bool mouse = cam_mouse && cam_native_on();
    if (cam_log_left()) {
        const float *p = (const float *)(uintptr_t)out;  // (CameraChase's main update: radius, pitch, yaw after it)
        LOG("[mouse] camera input from %llx: %s %.3f %.3f inverted %d (chase: pitch %.3f yaw %.3f)\n",
            (unsigned long long)lr, mouse ? "mouse" : "stick", mouse ? cam_vx : 0.0f, mouse ? cam_vy : 0.0f,
            (int)cam_reverse, p[3], p[4]);
        const char *o = getenv("SAVAGEWIND_MOUSE_LOG_X19");  // (debug) <caller lr>:<off>,...: floats of its x19
        if (o && strtoull(o, (char **)&o, 16) == lr) {
            const uint8_t *obj = (const uint8_t *)(uintptr_t)kernel_current_cpu()->x[19];
            char line[256];
            int n = 0;
            while (*o == ':' || *o == ',') {
                unsigned long off = strtoul(o + 1, (char **)&o, 16);
                n += snprintf(line + n, sizeof line - n, " +%lx %.3f", off, *(const float *)(obj + off));
                if (n >= (int)sizeof line) break;
            }
            LOG("[mouse]   x19%s\n", line);
        }
    }
    static float aim_x, aim_y;  // (CameraAiming: the motion held back, below)
    if (!mouse) { aim_x = aim_y = 0; return 0; }
    float *v = (float *)(uintptr_t)out;
    int rev = cam_reverse;
    float vx = cam_vx, vy = cam_vy;
    // CameraAiming (the bow, its zoom, the scope, the camera rune) turns by the angle between its view and the view
    // turned by the input, which loses a turn under about 0.07 degrees: a frame's input under ~0.065 (a stick's
    // slightest tilt at 30 fps is more) turned it not at all, so slow, fine aiming with the mouse stood still (#1256).
    // Such motion is added up here until the camera can turn by it.
    if (lr == aim_cam_lr() && lr) {
        aim_x += vx, aim_y += vy;
        if (aim_x * aim_x + aim_y * aim_y < AIM_MIN_INPUT * AIM_MIN_INPUT) vx = vy = 0;
        else vx = aim_x, vy = aim_y, aim_x = aim_y = 0;
    }
    v[0] = rev & 1 ? -vx : vx, v[1] = rev & 2 ? -vy : vy;
    return 1;
}

// tools/patches.py _cam_reverse: the game's Camera X-axis (0) / Y-axis (1) option, Inverted or not, read every frame
// by the cameras' controller, which turns its right stick around for it; the mouse's motion turns around alike
void rt_cam_reverse(int axis, int on) {
    if (on) cam_reverse |= 1 << axis;
    else cam_reverse &= ~(1 << axis);
}

// tools/patches.py _cam_stick_end: the stick's value for the camera, as the game worked it out (the mouse's doesn't come
// here). Controls > Controller camera speed: faster than the game's top speed, as it scales the value past full tilt.
void rt_cam_stick_end(uint64_t out) {
    float *v = (float *)(uintptr_t)out;
    // (a resting stick's noise while the controller is turned: the aiming cameras are the gyroscope's then, #1712. Not
    // otherwise: with a small dead zone and the controller held still, the stick's smallest tilts aim, #1772)
    if (gyro_rest(v) && gyro_cam(g_stick_lr) && motion_turning()) v[0] = v[1] = 0;
    if (!g_settings.stick_cam_on) return;
    v[0] *= g_settings.stick_cam_x / 100.0f, v[1] *= g_settings.stick_cam_y / 100.0f;
}

// tools/patches.py _cam_pitch: the chase-like cameras' vertical part, to be squared (0) or, from the mouse, scaled (1)
int rt_cam_pitch(float *y) {
    if (!cam_mouse || !cam_native_on()) {
        // (squared next: so that Controller camera speed multiplies the turn once, as it does the horizontal part)
        if (g_settings.stick_cam_on) *y /= sqrtf(g_settings.stick_cam_y / 100.0f);
        return 0;
    }
    *y *= CAM_PITCH_LINEAR;
    return 1;
}

// tools/patches.py _cam_pitch_aim: CameraAiming's scale for the vertical part (float bits): its latStickScale, or,
// from the mouse, its lngStickScale (the horizontal part's)
static _Atomic uint64_t aim_camera_ns;  // (when an aiming camera last ran: rt_cam_pitch_scale)
uint32_t rt_cam_pitch_scale(uint32_t lat, uint32_t lng) {
    aim_camera_ns = plat_now_ns();
    return cam_mouse && cam_native_on() ? lng : lat;
}

// Link's bow: in 1.9.0 its state machine is at the player + 0x1f8c. The game runs it only while Link aims a bow: one that
// breaks does so as it shoots, and leaves the state at 3 until the next bow is drawn (#1676). bow_settled: a shot older
// than a second and a half is that, idle.
enum { BOW_IDLE, BOW_NOCK, BOW_DRAW /* or held drawn */, BOW_SHOT, BOW_NOCK_AGAIN };
static uint32_t bow_settled(uint32_t state, uint64_t now) {
    static _Atomic uint64_t shot_ns;  // when the state was first seen at BOW_SHOT (0: it isn't)
    if (state != BOW_SHOT) {
        shot_ns = 0;
        return state <= BOW_NOCK_AGAIN ? state : BOW_IDLE;
    }
    uint64_t since = shot_ns;
    if (!since) shot_ns = since = now;
    return now > since && now - since > 1500000000ull ? BOW_IDLE : BOW_SHOT;
}

// (guest memory read as it is, checked to lie in the heap)
static uint32_t bow_state(void) {
    if (!g_site.player_info || !g_game_version || strcmp(g_game_version, "1.9.0")) return BOW_IDLE;
    uint64_t pinfo = *(const volatile uint64_t *)(uintptr_t)g_site.player_info;
    if (pinfo < HEAP_BASE || pinfo + 0x68 > HEAP_BASE + HEAP_MAX) return BOW_IDLE;
    uint64_t player = *(const volatile uint64_t *)(uintptr_t)(pinfo + 0x60);
    if (player < HEAP_BASE || player + 0x1f90 > HEAP_BASE + HEAP_MAX) return BOW_IDLE;
    return bow_settled(*(const volatile uint32_t *)(uintptr_t)(player + 0x1f8c), plat_now_ns());
}

// The trigger that holds the string (vibration.h TENSION_*): the one ZR is on, while the bow is drawn. Not once the
// arrow is off: nothing holds the string then
static int bow_tension(void) {
    if (!g_settings.adaptive_triggers || !pad) return TENSION_NONE;
    int host = g_bind_pad[BIND_ZR];
    int t = host == PADB_RTRIGGER ? TENSION_RIGHT : host == PADB_LTRIGGER ? TENSION_LEFT : TENSION_NONE;
    if (!t) return TENSION_NONE;
    uint32_t bow = bow_state();
    return bow != BOW_IDLE && bow != BOW_SHOT ? t : TENSION_NONE;
}

// Magnesis holds an object: in 1.9.0 the Magnesis manager (its pointer at 0x7001e15f18 in main's data) keeps the held
// object at +0x318 (set by the object's Magnesis component when it is caught, cleared on release and when the rune
// goes away); guest memory read as it is, checked to lie in the heap
bool magnesis_holding(void) {
    if (!g_game_version || strcmp(g_game_version, "1.9.0")) return false;
    uint64_t mgr = *(const volatile uint64_t *)(uintptr_t)0x7001e15f18ull;
    if (mgr < HEAP_BASE || mgr + 0x340 > HEAP_BASE + HEAP_MAX) return false;
    return *(const volatile uint64_t *)(uintptr_t)(mgr + 0x318) != 0;
}

// Link aims: the bow drawn, or an aiming camera (the scope, a held item to throw) turned in the last quarter second.
// Gameplay > Dynamic HUD shows the HUD then, the aiming reticle being HUD (runtime/nvn/vulkan/exec.c hud_scale_now).
bool input_aiming(void) {
    uint64_t t = aim_camera_ns;
    return bow_state() != BOW_IDLE || (t && plat_now_ns() - t < 250000000ull);
}

// A left-button drag in the inventory's Rotate mode, with the PC pointer on (runtime/pc_cursor.c): the drag turns Link
// through the right stick, as the mouse camera does with the pointer off (#346).
void input_pc_rotate_motion(float dx, float dy) {
    mouse_dx_milli += llround(dx * 1000);
    mouse_dy_milli += llround(dy * 1000);
}

static void mouse_stick(int32_t *x, int32_t *y) {
    static uint64_t last_ns;
    static int32_t hx, hy;
    *x = *y = 0;
    bool drag = pc_cursor_rotate_drag();
    if (kbm_blocked() || (!drag && (!(mouse_held || test_mouse) || !g_settings.mouse_camera)) || cam_reading()) {
        mouse_dx_milli = mouse_dy_milli = 0;
        hx = hy = 0;
        return;
    }
    uint64_t now = plat_now_ns();
    if (last_ns && now - last_ns < 4000000) { *x = hx; *y = hy; return; }  // (several polls in one frame: one sample)
    double dt = last_ns ? (double)(now - last_ns) / 1e9 : 1 / 60.0;
    last_ns = now;
    if (dt > 0.1) dt = 0.1;
    static double full = -1, dz = -1;
    if (full < 0) full = getenv("SAVAGEWIND_MOUSE_SCALE") ? atof(getenv("SAVAGEWIND_MOUSE_SCALE")) : 1200.0;
    if (dz < 0) dz = getenv("SAVAGEWIND_MOUSE_DEADZONE") ? atof(getenv("SAVAGEWIND_MOUSE_DEADZONE")) : 0.12;
    double dx = (double)atomic_exchange(&mouse_dx_milli, 0) / 1000.0, dy = (double)atomic_exchange(&mouse_dy_milli, 0) / 1000.0;
    double scale = full / g_settings.mouse_sens;
    double vx = dx / dt / scale, vy = -dy / dt / scale * g_settings.mouse_sens_y;
    if (g_settings.mouse_invert_y) vy = -vy;
    double m = sqrt(vx * vx + vy * vy);
    if (m > 1e-3) {
        double out = dz + m * (1 - dz);  // past the dead zone, then linear
        if (out > 1) out = 1;
        vx *= out / m, vy *= out / m;
    }
    hx = *x = (int32_t)lround(vx * 32767);
    hy = *y = (int32_t)lround(vy * 32767);
}

// Main thread, every window loop turn (runtime/nvn/vulkan/device.c ui_run): hold or free the cursor.
extern bool menu_cursor_free(void);     // runtime/ui/menu.mm: F2 (Esc without PC pointer) freed the cursor
static void window_focus(bool focused) {
    if (focused == win_focused) return;
    win_focused = focused;
    if (!focused) {  // (a release outside the window never comes)
        atomic_store(&replace_clicks, 0);
        atomic_store(&quick_clicks[0], 0), atomic_store(&quick_clicks[1], 0);
    }
    plat_accessibility_shortcuts(!focused);  // (Shift five times: Windows' Sticky Keys prompt, while the game has the focus)
    input_reset();
    mouse_dx_milli = mouse_dy_milli = 0;
    cam_mouse_forget();
    recompute_pad();  // release cached controls on loss; sample current controls on return
}
void input_focus_update(SDL_Window *w) {
    window_focus(w && (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS));
}
bool input_window_focused(void) {
    return win_focused;
}
bool input_pad_focused(void) {  // runtime/hle/motion.c: the controller's own focus rule
    return pad_focused();
}
static void pads_motion_refresh(void);
static void pads_retry(void);
static bool mouse_capture_wanted(bool has_window) {
    return has_window && win_focused && !kbm_blocked() && g_settings.mouse_camera && !pc_cursor_active() &&
           !menu_input_captured() && !menu_cursor_free() &&
           !getenv("SAVAGEWIND_INPUT") && !getenv("SAVAGEWIND_HOST_INPUT");
}
static void note_family(void);
void input_mouse_update(SDL_Window *w) {
    static int input_source = INPUT_SOURCE_AUTO;  // (Controls > Input source changed: release stale inputs and refresh sensors)
    if (g_settings.input_source != input_source) {
        input_source = g_settings.input_source;
        if (kbm_blocked()) {
            memset(keys_down, 0, sizeof keys_down);
            memset(mouse_down, 0, sizeof mouse_down);
            pc_bow_wanted = false;
            atomic_store(&replace_clicks, 0);
            atomic_store(&quick_clicks[0], 0);
            atomic_store(&quick_clicks[1], 0);
            mouse_dx_milli = mouse_dy_milli = 0;
            cam_mouse_forget();
            escape_buttons = 0;
            pad_hid_cursor = false;
        }
        recompute_keyboard();
        recompute_pad();
        pads_motion_refresh();
    }
    static int motion_source = -1;  // (Controls > Motion source changed: which controller's sensors again)
    if (g_settings.motion_source != motion_source) motion_source = g_settings.motion_source, pads_motion_refresh();
    static bool pad_live = true;  // (pad_focused() edge: a held stick must not stay released, or stay held)
    bool pad_now = pad_focused();
    if (pad_now != pad_live) {
        pad_live = pad_now;
        if (g_settings.controller_unfocused) recompute_pad();  // (off: the focus path already re-samples)
    }
    pads_retry();
    if (bind_pad_letters_update()) recompute_pad(), note_family();
    motion_poll();
    input_focus_update(w);
    static bool gyro_keys;  // (the gyro keys start or stop working without a key event: entering an apparatus)
    if (gyro_keys_live() != gyro_keys) {
        gyro_keys = !gyro_keys;
        recompute_keyboard();
    }
    vibration_update(pad, pad_focused() && !host_test, bow_tension());
    static bool cur;
    pc_cursor_window(w);
    if (w) sheikah_cursor_use(w);  // (the pointer the F1 menu and a free mouse show: Savage Wind's, not the system's)
    bool want = mouse_capture_wanted(w != NULL);
    // Absolute map input needs its coordinates but already draws the game's own pointer.
    // Visibility changes independently of relative mode: opening the map keeps relative mode off.
    bool hide = want || (w && win_focused && !menu_input_captured() && !menu_cursor_free() && pc_cursor_hide_system());
    // A controller in use hides the pointer everywhere (menus too) until the mouse moves again (#1481)
    if (w && win_focused && pad_hid_cursor && !getenv("SAVAGEWIND_HOST_INPUT")) hide = true;
    if (w && SDL_CursorVisible() == hide) {
        if (hide) SDL_HideCursor();
        else SDL_ShowCursor();
    }
    // The quick menus read the mouse's movement too (runtime/pc_cursor.c quick_motion), which would end at the screen's edge
    static bool relative;
    bool rel = want || (w && win_focused && pc_cursor_quick_menu() && !menu_input_captured() && !menu_cursor_free() &&
                        !getenv("SAVAGEWIND_INPUT") && !getenv("SAVAGEWIND_HOST_INPUT"));
    if (rel != relative) relative = rel, SDL_SetWindowRelativeMouseMode(w, rel);
    if (want == cur) return;
    cur = want;
    mouse_held = want;
    if (!want) {
        memset(mouse_down, 0, sizeof mouse_down);
        // A held side button can be what opened the quick selector. Keep it held until its real release.
        if (pc_cursor_active()) {
            SDL_MouseButtonFlags buttons = SDL_GetMouseState(NULL, NULL);
            mouse_down[SDL_BUTTON_X1] = (buttons & SDL_BUTTON_X1MASK) != 0;
            mouse_down[SDL_BUTTON_X2] = (buttons & SDL_BUTTON_X2MASK) != 0;
        }
        recompute_keyboard();
    }
    LOG("[input] mouse %s\n", want ? "held in the window (camera)" : "free");
}

volatile int g_debug_frame_request;  // F9, developer mode only: dump the next frame's passes (build/pass_*.png) + draw log
volatile int g_record_frames;        // Ctrl+F12: (debugging) save every other game image to build/frames/ until again
volatile int g_skip_fs_off;          // F8: (debugging) draw the shaders SAVAGEWIND_SKIP_FSHASH names, until F8 again

// Events a test pushes (SAVAGEWIND_HOST_INPUT type: / sdlkey: / sdlpad: / mclick:) carry this device id: they go the whole way, menu first.
#define TEST_DEVICE 0x7E57u
static float test_mx, test_my;  // ("mpos:" in SAVAGEWIND_HOST_INPUT: where the pointer is)
static bool test_mpos;
void input_mouse_position(float *x, float *y) {  // the pointer in the window
    if (test_mpos) *x = test_mx, *y = test_my;
    else SDL_GetMouseState(x, y);
}
static bool test_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: return e->key.which == TEST_DEVICE;
    case SDL_EVENT_TEXT_INPUT: return e->text.windowID == TEST_DEVICE;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: return e->gbutton.which == TEST_DEVICE;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: return e->button.which == TEST_DEVICE;
    case SDL_EVENT_MOUSE_MOTION: return e->motion.which == TEST_DEVICE;
    default: return false;
    }
}

// Scripted test runs ignore the user's own input (a key or stick touched while a test drives the player spoils it):
// SAVAGEWIND_NO_USER_INPUT=1, on by default whenever SAVAGEWIND_INPUT is set (or SAVAGEWIND_HOST_INPUT /
// SAVAGEWIND_BIND_TEST; SAVAGEWIND_NO_USER_INPUT=0 lets it through again).
bool input_user_blocked(const SDL_Event *e) {
    if (test_event(e)) return false;  // synthetic events are also usable in unattended tests
    if (!win_focused) switch (e->type) {
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: case SDL_EVENT_SENSOR_UPDATE:
        if (pad_focused()) break;
        return true;  // before menu shortcuts, name entry and binding capture get the event
    default: break;
    }
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("SAVAGEWIND_NO_USER_INPUT");
        on = v ? atoi(v) != 0 : (getenv("SAVAGEWIND_INPUT") || getenv("SAVAGEWIND_HOST_INPUT") || getenv("SAVAGEWIND_BIND_TEST"));
        if (on) LOG("[input] scripted run: keyboard, mouse and controllers ignored\n");
    }
    if (!on) return false;
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_SENSOR_UPDATE: case SDL_EVENT_SENSOR_UPDATE: case SDL_EVENT_JOYSTICK_ADDED:
    case SDL_EVENT_JOYSTICK_AXIS_MOTION: case SDL_EVENT_JOYSTICK_BUTTON_DOWN: case SDL_EVENT_JOYSTICK_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

// The device the player used last (button icons, runtime/nvn/glyphs.c): a key, a mouse button or a mouse turn, or a
// controller's button or stick
int input_last_device(void) {
    static int test = -1;  // (SAVAGEWIND_TEST_PAD_ICONS=1: as if a controller were in use, for checking its icons in tests)
    if (test < 0) test = getenv("SAVAGEWIND_TEST_PAD_ICONS") && atoi(getenv("SAVAGEWIND_TEST_PAD_ICONS"));
    if (test) return DEVICE_PAD;
    if (pad_blocked()) return DEVICE_KEYBOARD;
    if (kbm_blocked()) return DEVICE_PAD;
    return pad || test_pad_used ? last_device : DEVICE_KEYBOARD;
}

// Controller family for the Controls tab labels (runtime/hle/bindings.c): 0 Nintendo / other / none, 1 Xbox, 2 PlayStation,
// 3 Steam Deck (a Valve pad - the Deck's own controls, or Steam Input's virtual one - in Steam Deck mode).
// SAVAGEWIND_PAD_TYPE=xbox|playstation|nintendo|steamdeck pretends one is attached (tests).
static _Atomic int pad_family;
static SDL_JoystickID first_valve;  // the first Valve pad opened: in Gaming Mode, Steam Input's one for the Deck's controls
static void note_family(void) {
    int f = pad ? bind_pad_family(SDL_GetGamepadType(pad), SDL_GetGamepadVendor(pad), SDL_GetGamepadProduct(pad),
                                  SDL_GetGamepadName(pad), SDL_GetGamepadID(pad) == first_valve) : 0;
    if (f != pad_family) LOG("[input] button prompts: %s controller (%s, %04x:%04x, type %d)\n", f == 1 ? "Xbox" :
                             f == 2 ? "PlayStation" : f == 3 ? "Steam Deck" : "Nintendo / other",
                             pad ? SDL_GetGamepadName(pad) : "none", pad ? SDL_GetGamepadVendor(pad) : 0,
                             pad ? SDL_GetGamepadProduct(pad) : 0, pad ? (int)SDL_GetGamepadType(pad) : 0);
    pad_family = f;
}
int input_pad_family(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("SAVAGEWIND_PAD_TYPE");
        env = !e ? -1 : !strcmp(e, "xbox") ? 1 : !strcmp(e, "playstation") || !strcmp(e, "ps") ? 2 : !strcmp(e, "steamdeck") ? 3 : 0;
    }
    return env >= 0 ? env : pad_family;
}

// Every controller connected is open; the game reads the one pressed last (pad): on a Steam Deck, the Deck's own
// controls until an Xbox or PlayStation controller connected later is used, and back. (One only, opened at startup,
// left a controller connected later unread.)
static SDL_Gamepad *pads[8];
static int npads;
// A controller Steam Input shows the game through its virtual gamepad while SDL sees it directly as well (SteamOS's
// Gaming Mode with an 8BitDo, #1406: Steam's virtual pad carries the controller's vendor and product, and the
// controller itself came through too). Its buttons went around Steam: Home opened the overlay along with Steam's
// menu, and the game kept moving while Steam's menus were up. Like the ones Steam hides, it gives its sensors only.
static bool pad_behind_steam(SDL_Gamepad *p) {
    if (!p || SDL_GetGamepadSteamHandle(p)) return false;
    uint16_t vendor = SDL_GetGamepadVendor(p), product = SDL_GetGamepadProduct(p);
    for (int i = 0; i < npads; i++)
        if (pads[i] != p && SDL_GetGamepadSteamHandle(pads[i]) && SDL_GetGamepadVendor(pads[i]) == vendor &&
            SDL_GetGamepadProduct(pads[i]) == product)
            return true;
    return false;
}
// (a controller Steam Input hides, or shows through its own: open for its motion sensors only. runtime/hle/motion.c)
bool input_pad_sensor_only(SDL_Gamepad *p) { return p && (motion_pad_sensor_only(p) || pad_behind_steam(p)); }
bool input_pad_id_sensor_only(SDL_JoystickID id) {
    for (int i = 0; i < npads; i++)
        if (SDL_GetGamepadID(pads[i]) == id) return input_pad_sensor_only(pads[i]);
    return false;
}
static _Atomic bool pad_lost;  // the controller in use is gone: pad_lost_buttons opens the pause menu
static SDL_JoystickID pad_opened;  // the last controller for playing that connected
static uint64_t pad_opened_ns;     // ... and when
#define PAD_MOVED_NS 5000000000ull
// Whether the controller that is going is the one that connected last, now on its cable: the same maker, and the same
// serial number where both have one. (Not the product number: an Xbox controller's is another one over the cable.)
static bool pad_moved(SDL_Gamepad *gone, SDL_Gamepad *to) {
    if (SDL_GetGamepadID(to) != pad_opened || plat_now_ns() - pad_opened_ns >= PAD_MOVED_NS) return false;
    const char *a = SDL_GetGamepadSerial(gone), *b = SDL_GetGamepadSerial(to);
    return SDL_GetGamepadVendor(gone) == SDL_GetGamepadVendor(to) && (!a || !*a || !b || !*b || !strcmp(a, b));
}
static void pad_use(SDL_Gamepad *p) {
    if (p == pad || input_pad_sensor_only(p)) return;
    if (pad) vibration_update(pad, false, 0);
    pad = p;
    bind_pad_note(pad ? SDL_GetGamepadID(pad) : 0);
    if (pad) {
        LOG("[input] gamepad in use: %s\n", SDL_GetGamepadName(pad));
        if (!user_touched_kbd && !pad_blocked()) last_device = DEVICE_PAD;
    }
    motion_pads(pad, pads, npads);
    note_family();
    recompute_pad();
}
static void pads_motion_refresh(void) { motion_pads(pad, pads, npads); }
static PadRetry pad_retry;
static void pad_open(SDL_JoystickID id) {
    for (int i = 0; i < npads; i++)
        if (SDL_GetGamepadID(pads[i]) == id) return;
    if (npads == (int)(sizeof pads / sizeof *pads)) return;
    SDL_Gamepad *p = SDL_OpenGamepad(id);
    if (!p) {
        const char *name = SDL_GetGamepadNameForID(id);
        LOG("[input] gamepad: %s doesn't open: %s\n", name ? name : "(gone again)", SDL_GetError());
        pad_retry_failed(&pad_retry, plat_now_ns());
        return;
    }
    pads[npads++] = p;
    pad_retry_opened(&pad_retry);
    bind_pad_connected();
    if (!first_valve && SDL_GetGamepadVendor(p) == BIND_VALVE_VENDOR) first_valve = id;
    bool sensors_only = input_pad_sensor_only(p);
    LOG("[input] gamepad: %s (%04x:%04x)%s%s\n", SDL_GetGamepadName(p), SDL_GetGamepadVendor(p), SDL_GetGamepadProduct(p),
        SDL_GetGamepadSteamHandle(p) ? ", Steam Input's" : "", sensors_only ? ", behind Steam Input: its motion sensors only" : "");
    for (int i = 0; i < npads - 1; i++)  // (Steam's pad for one already open: that one gives its sensors only from now on)
        if (SDL_GetGamepadSteamHandle(p) && pad_behind_steam(pads[i]))
            LOG("[input] gamepad: %s is behind Steam Input: its motion sensors only\n", SDL_GetGamepadName(pads[i]));
    if (pad && input_pad_sensor_only(pad)) {
        vibration_update(pad, false, 0);
        pad = NULL;
    }
    if (!sensors_only) {  // (back before the pause menu opened: play goes on)
        pad_lost = false;
        pad_opened = id, pad_opened_ns = plat_now_ns();
    }
    if (!pad && !sensors_only) pad_use(p);
    else motion_pads(pad, pads, npads);
}
static void pads_scan(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) pad_open(ids[i]);
    SDL_free(ids);
}
// The window loop: SDL's controllers started again for one that didn't open (pad_retry.h)
static void pads_retry(void) {
    if (!pad_retry_due(&pad_retry, plat_now_ns(), npads)) return;
    const uint64_t t0 = plat_now_ns();
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    const bool ok = SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    bind_pad_restarted();
    LOG("[input] a controller didn't open: SDL's controllers started again (try %d, %.0f ms)%s%s\n", pad_retry.tries,
        (plat_now_ns() - t0) / 1e6, ok ? "" : ", failed: ", ok ? "" : SDL_GetError());
    pads_scan();
}

// Moving the mouse or pressing its buttons brings the pointer back (the controller hid it, #1481). Every event of the
// window comes here before the F1 menu gets it: the menu keeps F1 and, open, the mouse, so from input_handle_event the
// pointer stayed hidden in it (#1614, the F1 case found by jfpaardoo, PR #1619).
void input_pointer_event(const SDL_Event *e) {
    // (The motion is added up over a quarter of a second: a 1000 Hz mouse sends a pixel at a time, never more than 2 in
    // one event, and the pointer stayed hidden. A key brings it back too, as it means keyboard and mouse are in use, but
    // not F1: after a controller it opens the menu without a pointer, until the mouse is used: #1614)
    static float moved;
    static uint64_t moved_at;
    if (e->type == SDL_EVENT_MOUSE_MOTION) {
        if (e->motion.timestamp - moved_at > 250000000ull) moved = 0, moved_at = e->motion.timestamp;
        moved += fabsf(e->motion.xrel) + fabsf(e->motion.yrel);
    }
    if ((e->type == SDL_EVENT_MOUSE_MOTION && moved > 2) || e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
        e->type == SDL_EVENT_MOUSE_WHEEL || (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode != SDL_SCANCODE_F1))
        pad_hid_cursor = false;
    // (and the controller hides it again here: the open menu keeps its buttons and sticks too)
    if (pad_focused() && pad && !host_test &&
        ((e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && !input_pad_id_sensor_only(e->gbutton.which)) ||
         (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && abs(e->gaxis.value) > 16000 &&
          !input_pad_id_sensor_only(e->gaxis.which))))
        pad_hid_cursor = true;
}
void input_handle_event(const SDL_Event *e) {
    if ((e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        (e->button.button == SDL_BUTTON_LEFT || e->button.button == SDL_BUTTON_RIGHT)) {
        unsigned bit = e->button.button == SDL_BUTTON_LEFT ? 1u : 2u;
        if (e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
            if (atomic_fetch_and(&replace_clicks, ~bit) & bit) return;  // (its press was the selector's)
        } else if (!kbm_blocked() && (win_focused || host_test) && !menu_input_captured() &&
                   renderer_present_count() < atomic_load(&replace_mouse_until)) {
            atomic_fetch_or(&replace_clicks, bit);
            last_device = DEVICE_KEYBOARD;
            return;
        }
        _Atomic uint64_t *click = &quick_clicks[bit - 1];
        if (e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
            if (atomic_exchange(click, 0)) return;
        } else if (!kbm_blocked() && (win_focused || host_test) && !menu_input_captured()) {
            uint64_t button = quick_click_prompt(e->button.button);
            if (button) {
                atomic_store(click, button);
                last_device = DEVICE_KEYBOARD;
                user_touched_kbd = true;
                return;
            }
        }
    }
    if (pc_cursor_event(e)) {
        // (the pointer keeps these events, and the interactive map's prompts show what is in use: a click at once, a move
        // as below, not while the controller is in use as well)
        if (map_strip_up() && (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                               (e->type == SDL_EVENT_MOUSE_MOTION && fabsf(e->motion.xrel) + fabsf(e->motion.yrel) > 4 &&
                                !(last_device == DEVICE_PAD && plat_now_ns() - pad_used_ns < PAD_MOTION_HOLD_NS)))) {
            last_device = DEVICE_KEYBOARD;
            user_touched_kbd = true;
        }
        return;
    }
    // Mouse bow aiming, in play only: the right button aims (instead of its binding, the shield by default) and the
    // left one fires while it is held (otherwise the left button keeps its binding)
    extern bool menu_cursor_free(void);
    if (g_settings.pc_bow && !kbm_blocked() && !pc_menu_active && !menu_input_captured() && !menu_cursor_free() &&
        (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP)) {
        bool down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (e->button.button == SDL_BUTTON_RIGHT) {
            pc_bow_wanted = down;
            last_device = DEVICE_KEYBOARD;
            return;
        }
        if (e->button.button == SDL_BUTTON_LEFT && pc_bow_wanted) {
            if (down) pc_bow_shots++;
            last_device = DEVICE_KEYBOARD;
            return;
        }
    }
    static bool scanned;  // pads present at startup: their ADDED event may have gone to the start screen's loop
    if (!scanned) {
        scanned = true;
        pads_scan();
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        {   // Home: the free camera (hle/freecam.c; F7 is fly mode's default); while it is on, keys move it, not Link
            extern void freecam_toggle(void), freecam_key(int scancode, bool down);
            // the radio's keys while a station sounds (runtime/tilinkbeats.c): numpad + and -, 5 and 6
            if (e->type == SDL_EVENT_KEY_DOWN && !menu_input_captured() && !kbd_blocked()) {
                int sc = e->key.scancode;
                int rk = sc == SDL_SCANCODE_KP_PLUS ? ST_KEY_VOL_UP : sc == SDL_SCANCODE_KP_MINUS ? ST_KEY_VOL_DOWN
                       : e->key.repeat ? -1 : sc == SDL_SCANCODE_5 ? ST_KEY_PREV : sc == SDL_SCANCODE_6 ? ST_KEY_NEXT : -1;
                if (rk >= 0 && tilinkbeats_key(rk)) break;
            }
            if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_HOME && !e->key.repeat) {
                freecam_toggle();
                memset(keys_down, 0, sizeof keys_down);  // (Link stops; held keys don't carry over either way)
                recompute_keyboard();
                break;
            }
            if (freecam_active()) {
                extern bool photo_key(int scancode);  // (hle/photo.c: filter, hour, picture)
                extern bool freecam_path_key(int scancode);
                if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&
                    (photo_key(e->key.scancode) || freecam_path_key(e->key.scancode)))
                    break;
                freecam_key(e->key.scancode, e->type == SDL_EVENT_KEY_DOWN);
                break;
            }
        }
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_PRINTSCREEN && !e->key.repeat) {
            extern void photo_take(void);
            photo_take();
        }
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F9 && !e->key.repeat && control_enabled())
            g_debug_frame_request = 1;
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F6 && !e->key.repeat && profiler_key_available())
            prof_toggle();  // start, stop, or acknowledge a full buffer (runtime/prof.h; report: tools/swprof.py)
        // (Ctrl+F12, not F12: F12 is Steam's screenshot key, and a player with the developer console on recorded at
        // 5 fps until the next screenshot, #1468)
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F12 && !e->key.repeat &&
            (e->key.mod & SDL_KMOD_CTRL) && control_enabled())
            g_record_frames = !g_record_frames;
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F8 && !e->key.repeat) {
            g_skip_fs_off = !g_skip_fs_off;
            LOG("[input] F8: SAVAGEWIND_SKIP_FSHASH shaders %s\n", g_skip_fs_off ? "drawn" : "skipped");
        }
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&
            ((g_bind_key[BIND_FLY] && e->key.scancode == g_bind_key[BIND_FLY]) ||
             (g_bind_key2[BIND_FLY] && e->key.scancode == g_bind_key2[BIND_FLY])) &&
            control_enabled() && !menu_input_captured()) control_fly_toggle();  // (fly mode, test builds)
        if (e->key.scancode < SDL_SCANCODE_COUNT && !e->key.repeat)
            strip_keys[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN && strip_press(e->key.scancode, e->key.mod);
        if (e->key.scancode < SDL_SCANCODE_COUNT) keys_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        // (not the OS's own shortcuts: Print Screen, or a key with the Windows / Command key held, e.g. Win+Shift+S for a
        // screenshot, must not turn a controller's button prompts into keycaps)
        if (e->type == SDL_EVENT_KEY_DOWN && !kbd_blocked() &&
            e->key.scancode != SDL_SCANCODE_PRINTSCREEN &&
            e->key.scancode != SDL_SCANCODE_LGUI && e->key.scancode != SDL_SCANCODE_RGUI &&
            !(e->key.mod & SDL_KMOD_GUI)) {
            last_device = DEVICE_KEYBOARD;
            user_touched_kbd = true;
        }
        recompute_keyboard();
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (kbm_blocked()) break;
        if (!menu_input_captured() &&
            tilinkbeats_wheel(e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y)) break;
        if (control_enabled() && !menu_input_captured()) control_fly_wheel(e->wheel.y);  // (fly mode speed, test builds)
        if (win_focused && tilt_held && !menu_input_captured() && !framepace_menu_ui() && !framepace_title_ui())
            motion_mouse_yaw(e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        {
            extern void freecam_mouse(float dx, float dy);
            if (freecam_active()) { freecam_mouse(e->motion.xrel, e->motion.yrel); break; }
        }
        if (kbm_blocked()) break;
        // (not while the controller is in use as well: Steam Input sends a trackpad's or the gyroscope's camera as a
        // mouse, and the prompts went from its buttons to keys and back all the time on a Steam Deck, #1744. A key or a
        // click still changes them at once.)
        if ((tilt_held || mouse_held) && fabsf(e->motion.xrel) + fabsf(e->motion.yrel) > 4 &&
            !(last_device == DEVICE_PAD && plat_now_ns() - pad_used_ns < PAD_MOTION_HOLD_NS)) {
            last_device = DEVICE_KEYBOARD;
            user_touched_kbd = true;
        }
        if (win_focused && tilt_held) {
            motion_mouse(e->motion.xrel, e->motion.yrel);
        } else if (mouse_held) {
            mouse_dx_milli += (int64_t)lround(e->motion.xrel * 1000);
            mouse_dy_milli += (int64_t)lround(e->motion.yrel * 1000);
            cam_mouse_add(e);
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (kbm_blocked()) {
            if (e->type == SDL_EVENT_MOUSE_BUTTON_UP && e->button.button < sizeof mouse_down && mouse_down[e->button.button]) {
                mouse_down[e->button.button] = 0;
                strip_mouse[e->button.button] = 0;
                recompute_keyboard();
            }
            break;
        }
        // The PC pointer keeps left (click) and right (back) for itself. Middle and the side buttons stay bound, as with
        // the pointer off: middle click is the right stick press, Rotate in the inventory (#346). A held button's release
        // always counts, even after its menu closed, so it never stays pressed in play.
        if (e->button.button < sizeof mouse_down && (mouse_held || (test_mouse && test_event(e)) ||
            (e->type == SDL_EVENT_MOUSE_BUTTON_UP && mouse_down[e->button.button]) ||
            (pc_cursor_active() && e->button.button != SDL_BUTTON_LEFT && e->button.button != SDL_BUTTON_RIGHT))) {
            if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) { last_device = DEVICE_KEYBOARD; user_touched_kbd = true; }
            strip_mouse[e->button.button] = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && strip_press(BIND_MOUSE + e->button.button, SDL_KMOD_NONE);
            mouse_down[e->button.button] = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            recompute_keyboard();
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST: case SDL_EVENT_WINDOW_FOCUS_GAINED:
        window_focus(e->type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        pad_open(e->gdevice.which);
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        for (int i = 0; i < npads; i++) {
            if (SDL_GetGamepadID(pads[i]) != e->gdevice.which) continue;
            SDL_Gamepad *gone = pads[i];
            pads[i] = pads[--npads];
            motion_pad_removed(gone);
            LOG("[input] gamepad gone: %s\n", SDL_GetGamepadName(gone));
            if (gone == pad) {  // (the one in use: another connected one, if any)
                const bool pause = g_settings.pause_on_pad_loss && input_last_device() == DEVICE_PAD;
                SDL_Gamepad *next = NULL;
                bool moved = false;
                for (int k = 0; k < npads && !moved; k++)
                    if (!input_pad_sensor_only(pads[k]) && ((moved = pause && pad_moved(gone, pads[k])) || !next))
                        next = pads[k];
                pad_lost = pause && !moved;
                pad_use(next);
            }
            motion_pads(pad, pads, npads);
            vibration_pad_closed(gone);
            SDL_CloseGamepad(gone);
            break;
        }
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:  // (the controller whose sensors the motion takes: not always the one in use)
        if (pad_focused() && !host_test && e->gsensor.which == motion_sensor_pad()) motion_sensor_event(e);
        break;
    case SDL_EVENT_SENSOR_UPDATE:  // (a PC handheld's own sensors)
        if (win_focused && !host_test) motion_device_sensor_event(e);
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (pad_focused() && pad && !host_test && (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
                                  (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && abs(e->gaxis.value) > 16000))) {
            last_device = DEVICE_PAD;
            pad_used_ns = plat_now_ns();
            // (a button pressed on another controller: it becomes the one read. Not its sticks: a pad seen twice, by
            // Steam or DS4Windows, or a drifting one would take over by itself. Nor a press on the same controller
            // seen twice - its twin - or on one Steam Input hides: only their sensors are taken)
            if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && motion_pad_pressed(e->gbutton.which, e->gbutton.timestamp))
                motion_pads(pad, pads, npads);
            if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && SDL_GetGamepadID(pad) != e->gdevice.which &&
                !motion_pads_twins(SDL_GetGamepadID(pad), e->gdevice.which))
                for (int i = 0; i < npads; i++)
                    if (SDL_GetGamepadID(pads[i]) == e->gdevice.which) pad_use(pads[i]);
        }
        recompute_pad();
        break;
    }
    // Sensor / axis events may arrive faster than the window loop's 16 ms idle timeout.
    vibration_update(pad, pad_focused() && !host_test, bow_tension());
}

// Scripted input for testing: SAVAGEWIND_INPUT="frame:BUTTON:frames,..." (BUTTON = A,B,X,Y,L,R,ZL,ZR,PLUS,
// MINUS,LEFT,UP,RIGHT,DOWN, or STICK_UP/DOWN/LEFT/RIGHT, RSTICK_UP/DOWN/LEFT/RIGHT, STICK_<degrees>: full tilt at
// that angle, 0 = right, 90 = up; motion: TILT_UP/DOWN/LEFT/RIGHT hold the controller tilted 30 degrees that way,
// TURN_LEFT/RIGHT turn it 90 degrees per second, TURN_UP/DOWN 60).
static _Atomic uint64_t script_buttons;
static _Atomic int32_t script_lx, script_ly, script_rx, script_ry;

// Tests of the bindings, through them like a real player:
// SAVAGEWIND_HOST_INPUT="frame:key:<SDL key name>:frames,frame:pad:<button>:frames,..." holds a host key / controller
//   button (names as in savagewind.ini's bind_* lines: "Z", "Keypad 0", "south", "ltrigger"...);
//   "frame:lstick:<x>/<y>:frames" or "frame:rstick:<x>/<y>:frames" holds a stick there (SDL units, y up).
//   "frame:mouse:<dx>/<dy>:frames" moves the mouse by that many counts each frame (the mouse is then taken as held
//   in the window throughout: the mouse camera).
// "frame:type:<text>" types <text> as real key events (down, text, up per character), through the overlay menu / name
//   entry first like a player's typing; "{Escape}" (any SDL key name) presses that key. No ',' or ':' in <text>.
// "frame:sdlpad:<button>:frames" / "frame:sdlkey:<key>:frames" hold a controller button / key as real events (down
//   at frame, up `frames` later): they reach menus and the on-screen keyboard first, as a player's would.
//   "frame:mclick:left|middle|right|x1|x2:frames" does the same with a mouse button (with "mouse:" the mouse counts
//   as held in the window, as the camera's), and "frame:mpos:<x>/<y>" moves the pointer there (window coordinates).
// "frame:shot:<name>" saves the window (game + menus) to build/<name>.png.
// SAVAGEWIND_BIND_TEST="frame:pad|key:<input>:<host>,..." starts a rebind capture of <input> (bind_* name: a, zl,
//   ls_up...) at that frame (the Controls tab shows it waiting) and presses <host> 90 frames later ("esc" cancels,
//   "wait" lets it time out); "frame:reset:pad|key" resets to the defaults.
static void push_key(SDL_Scancode sc, SDL_Keymod mod, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.which = TEST_DEVICE, e.key.scancode = sc, e.key.mod = mod, e.key.down = down;
    e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
    SDL_PushEvent(&e);
}
char g_window_shot_request[256];  // the presenter saves the next frame (game + menus) here, then clears it
static void test_push(uint64_t frame, unsigned long start, unsigned long len, const char *dev, const char *arg) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    if (!strcmp(dev, "shot")) {
        if (frame == start) snprintf(g_window_shot_request, sizeof g_window_shot_request, "build/%s.png", arg);
        return;
    }
    if (!strcmp(dev, "sdlkey")) {
        if (frame == start || frame == start + len) push_key(SDL_GetScancodeFromName(arg), SDL_KMOD_NONE, frame == start);
        return;
    }
    if (!strcmp(dev, "mpos")) {
        float x = 0, y = 0;
        if (frame != start || sscanf(arg, "%f/%f", &x, &y) != 2) return;
        e.type = SDL_EVENT_MOUSE_MOTION, e.motion.which = TEST_DEVICE;
        e.motion.xrel = x - test_mx, e.motion.yrel = y - test_my;
        e.motion.x = test_mx = x, e.motion.y = test_my = y;
        test_mpos = true;
        SDL_PushEvent(&e);
        return;
    }
    if (!strcmp(dev, "mclick")) {  // left / middle / right / x1 / x2
        static const char *const mb[] = {"left", "middle", "right", "x1", "x2"};
        int b = 0;
        for (int i = 0; i < 5 && !b; i++) if (!strcmp(arg, mb[i])) b = i + 1;
        if (!b || (frame != start && frame != start + len)) return;
        e.type = frame == start ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.which = TEST_DEVICE, e.button.button = (Uint8)b, e.button.down = frame == start, e.button.clicks = 1;
        e.button.x = test_mx, e.button.y = test_my;
        SDL_PushEvent(&e);
        return;
    }
    if (!strcmp(dev, "sdlpad")) {
        int b = bind_pad_from_name(arg);
        if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || (frame != start && frame != start + len)) return;
        e.type = frame == start ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
        e.gbutton.which = TEST_DEVICE, e.gbutton.button = (Uint8)b, e.gbutton.down = frame == start;
        SDL_PushEvent(&e);
        return;
    }
    if (frame != start) return;
    LOG("[input] test: typing \"%s\"\n", arg);
    static char ascii[128][2];  // (a text event keeps a pointer to its text: these live on)
    for (const char *p = arg; *p; p++) {
        if (*p == '{' && strchr(p, '}')) {  // a named key
            char nm[32];
            size_t n = (size_t)(strchr(p, '}') - p - 1);
            snprintf(nm, sizeof nm, "%.*s", (int)(n < sizeof nm ? n : sizeof nm - 1), p + 1);
            SDL_Scancode sc = SDL_GetScancodeFromName(nm);
            push_key(sc, SDL_KMOD_NONE, true), push_key(sc, SDL_KMOD_NONE, false);
            p += n + 1;
            continue;
        }
        SDL_Keymod mod = SDL_KMOD_NONE;
        SDL_Scancode sc = SDL_GetScancodeFromKey((SDL_Keycode)tolower((unsigned char)*p), &mod);
        if (isupper((unsigned char)*p)) mod |= SDL_KMOD_LSHIFT;
        push_key(sc, mod, true);
        int c = *p & 0x7f;
        ascii[c][0] = (char)c;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_TEXT_INPUT, e.text.windowID = TEST_DEVICE, e.text.text = ascii[c];
        SDL_PushEvent(&e);
        push_key(sc, mod, false);
    }
}

static void host_test_frame(uint64_t frame) {
    static const char *hspec, *bspec;
    static int init;
    if (!init) {
        init = 1;
        hspec = getenv("SAVAGEWIND_HOST_INPUT");
        bspec = getenv("SAVAGEWIND_BIND_TEST");
        host_test = hspec;
        test_mouse = hspec && strstr(hspec, ":mouse:");
    }
    char buf[2048];
    static uint64_t mouse_done;  // ("mouse:" moved it for the frames up to this one)
    if (hspec) {
        uint8_t keys[SDL_SCANCODE_COUNT] = {0};
        uint32_t padm = 0;
        int32_t sx = 0, sy = 0, rx = 0, ry = 0;
        snprintf(buf, sizeof buf, "%s", hspec);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0, len = 10;
            char dev[8] = "", name[400] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%399[^:]:%lu", &start, dev, name, &len) < 3) continue;
            if (!strcmp(dev, "type") || !strcmp(dev, "sdlpad") || !strcmp(dev, "sdlkey") || !strcmp(dev, "mclick") ||
                !strcmp(dev, "mpos") || !strcmp(dev, "shot")) {
                test_push(frame, start, len, dev, name);
                continue;
            }
            if (!strcmp(dev, "mouse")) {  // once per frame of the script's clock (SAVAGEWIND_SCRIPT_CLOCK: one may
                double mx = 0, my = 0;    // last two presents, or be skipped)
                sscanf(name, "%lf/%lf", &mx, &my);
                uint64_t lo = mouse_done + 1 > start ? mouse_done + 1 : start, hi = frame + 1 < start + len ? frame + 1 : start + len;
                double n = hi > lo ? (double)(hi - lo) : 0;
                mouse_dx_milli += llround(n * mx * 1000), mouse_dy_milli += llround(n * my * 1000);
                cam_dx_milli += llround(n * mx * 1000), cam_dy_milli += llround(n * my * 1000);
                continue;
            }
            if (frame < start || frame >= start + len) continue;
            if (!strcmp(dev, "key")) { SDL_Scancode sc = SDL_GetScancodeFromName(name); if (sc) keys[sc] = 1; }
            else if (!strcmp(dev, "lstick")) sscanf(name, "%d/%d", &sx, &sy);
            else if (!strcmp(dev, "rstick")) sscanf(name, "%d/%d", &rx, &ry);
            else { int h = bind_pad_from_name(name); if (h >= 0) padm |= 1u << h; }
        }
        rx = SDL_clamp(rx, -32767, 32767);
        ry = SDL_clamp(ry, -32767, 32767);
        bool kch = memcmp(keys, test_keys, sizeof keys) != 0;
        bool pch = padm != test_pad || sx != test_lx || sy != test_ly || rx != test_rx || ry != test_ry;
        if (padm & ~test_pad) last_device = DEVICE_PAD, pad_used_ns = plat_now_ns(), test_pad_used = true;  // (as a real one)
        memcpy(test_keys, keys, sizeof keys);
        test_pad = padm;
        test_lx = sx, test_ly = sy, test_rx = rx, test_ry = ry;
        if (kch) recompute_keyboard();
        if (pch) recompute_pad();
        if (frame > mouse_done) mouse_done = frame;
    }
    if (bspec) {
        snprintf(buf, sizeof buf, "%s", bspec);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0;
            char dev[8] = "", in[16] = "", host[40] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%15[a-z_]:%39[^:]", &start, dev, in, host) < 3) continue;
            if (!strcmp(dev, "reset")) { if (frame == start) bind_reset(!strcmp(in, "key") ? BIND_DEV_KEY : BIND_DEV_PAD); continue; }
            int d = !strcmp(dev, "key") ? BIND_DEV_KEY : BIND_DEV_PAD;
            if (frame == start) {
                LOG("[input] test: capture %s %s\n", dev, in);
                bind_capture_begin(d, bind_slot_from_name(in));
            }
            if (frame == start + 90 && strcmp(host, "wait")) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                if (!strcmp(host, "esc") || d == BIND_DEV_KEY) {
                    e.type = SDL_EVENT_KEY_DOWN;
                    e.key.scancode = !strcmp(host, "esc") ? SDL_SCANCODE_ESCAPE : SDL_GetScancodeFromName(host);
                } else {
                    int h = bind_pad_from_name(host);
                    if (h >= PADB_LTRIGGER) {
                        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
                        e.gaxis.axis = h == PADB_LTRIGGER ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                        e.gaxis.value = 32767;
                    } else {
                        e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                        e.gbutton.button = (Uint8)h;
                    }
                }
                bind_capture_event(&e);
            }
        }
    }
}

static uint64_t g_pad_obj;
volatile int g_inject_plus;  // frames to hold Plus for the game (movie.c: A/B skip a skippable movie)
RT_ON_RESET(input_reboot_reset) {
    consumed_buttons = 0;
    g_pad_obj = 0; g_inject_plus = 0;
}  // (reboot: the controller object was guest memory)

// Gameplay > Start at Continue: past the start screen by itself, into the latest save. A is pressed now and then while
// the start screen or its menus are up (Press A, then Continue, which the game selects first; B for the downloadable
// content notice, which only B closes), once per game start, until the game has left the start screen. Any button of
// the player's stops it at once. The setting is read at each game start.
static bool auto_armed, auto_read, auto_title_seen;
RT_ON_RESET(auto_continue_reset) { auto_read = auto_armed = auto_title_seen = false; }
static uint64_t auto_continue_buttons(uint64_t player) {
    if (!auto_read) auto_read = true, auto_armed = g_settings.auto_continue;
    if (!auto_armed) return 0;
    if (player) {
        auto_armed = false;
        LOG("[input] start at continue: stopped by a button\n");
        return 0;
    }
    if (!framepace_title_ui()) {
        if (auto_title_seen) auto_armed = false;  // (in the game, or loading it: done)
        return 0;
    }
    auto_title_seen = true;
    uint64_t now = plat_now_ns();
    if (framepace_dlc_ui()) return now % 1500000000ull < 125000000ull ? 1ull << BTN_B : 0;
    return now % 1200000000ull < 125000000ull ? 1ull << BTN_A : 0;
}
// Gameplay > Continue after Game Over (runtime/game_over.c)
static GameOver game_over;
RT_ON_RESET(game_over_reset) { game_over = (GameOver){0}; }
static uint64_t game_over_buttons(uint64_t player) {
    const int64_t kx = key_lx + menu_lx, ky = key_ly + menu_ly, px = pad_lx, py = pad_ly, r = 16000ll * 16000;
    const bool stick = kx * kx + ky * ky > r || px * px + py * py > r;
    const bool on = g_settings.game_over_continue && !bench_active(), was = game_over.up;
    const bool press = game_over_step(&game_over, plat_now_ns(), on, framepace_game_over_ui(), framepace_game_over_quit_ui(),
                                      framepace_loading_ui(), player || stick);
    if (on && game_over.up && !was)
        LOG("[input] Game Over: %s\n", game_over.leave ? "the menu stays (again within a minute, or a button)" : "taking Continue");
    return press ? 1ull << BTN_A : 0;
}
// Controls > Pause when the controller disconnects: Plus is pressed for the player, once a second until the pause menu
// is up, in case the game doesn't take the first one, and not for ever. The first press waits a second too: going from
// wireless to its cable, a PlayStation or Switch Pro controller is gone first and back right after. Not in a cutscene, a
// talk or a movie, where Plus could skip something and nothing happens to Link, nor behind the F1 menu: it waits for play
// to come back. A controller that connects meanwhile, or a button on another device, calls it off.
#define PAD_LOST_PRESS_NS 1000000000ull
#define PAD_LOST_STOP_NS 10000000000ull
static uint64_t pad_lost_ns;  // since when it has been in play without the controller; 0: it isn't
RT_ON_RESET(pad_lost_reset) { pad_lost = false; pad_lost_ns = 0; }
static uint64_t pad_lost_buttons(uint64_t player) {
    extern volatile int g_movie_playing;  // runtime/hle/movie.c
    if (!pad_lost) {
        pad_lost_ns = 0;
        return 0;
    }
    const uint64_t now = plat_now_ns(), t = pad_lost_ns ? now - pad_lost_ns : 0;
    if (player || framepace_menu_ui() || framepace_title_ui() || bench_active() || t >= PAD_LOST_STOP_NS) {
        LOG("[input] controller disconnected: %s\n", framepace_menu_ui() ? "the game is paused" : "not paused");
        pad_lost_reset();
        return 0;
    }
    if (framepace_quick_ui() || framepace_in_event() || framepace_dialogue_ui() || framepace_loading_ui() ||
        framepace_game_over_ui() || freecam_active() || menu_input_captured() || g_movie_playing > 0) {
        pad_lost_ns = 0;
        return 0;
    }
    if (!pad_lost_ns) pad_lost_ns = now;
    return t >= PAD_LOST_PRESS_NS && t % PAD_LOST_PRESS_NS < 125000000ull ? 1ull << BTN_PLUS : 0;
}
void input_frame(uint64_t frame) {
    extern uint64_t renderer_present_count(void);
    control_input_frame(renderer_present_count());
    if (g_pad_obj && getenv("SAVAGEWIND_DUMP_PAD") && frame % 600 == 0) {
        const uint8_t *m = (const uint8_t *)(uintptr_t)(g_pad_obj - 0x98);
        LOG("[pad] mgr %llx 4e0=%u 4e4=%u 4e8=%u 548=%#x 54c..=%02x %02x %02x 56c=%02x\n", (unsigned long long)(g_pad_obj - 0x98),
            *(uint32_t *)(m + 0x4e0), *(uint32_t *)(m + 0x4e4), *(uint32_t *)(m + 0x4e8), *(uint32_t *)(m + 0x548),
            m[0x54c], m[0x54d], m[0x54e], m[0x56c]);
        for (int i = 0; i < 9; i++) {
            const uint8_t *o = m + 0x98 + 0x48 * i;
            uint64_t player = *(uint64_t *)(m + 0x10 * i);
            LOG("[pad]  ctl%d id %#x style %#x btn %#x conn %d %d | player %llx [8]=%u\n", i, *(uint32_t *)(o + 8),
                *(uint32_t *)(o + 0xc), *(uint32_t *)(o + 0x14), o[0x44], o[0x45], (unsigned long long)player,
                player ? *(uint32_t *)(uintptr_t)(player + 8) : 0);
        }
    }
    extern void watch_arm(void);
    watch_arm();
    host_test_frame(frame);
    const char *spec = getenv("SAVAGEWIND_INPUT");
    if (!spec) return;
    static const char *const names[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS",
                                        "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    uint64_t b = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    float tilt_p = 0, tilt_r = 0, turn_p = 0, turn_y = 0;
    static char buf[16384];  // (long scripted sessions: the perf walk is ~4 KB)
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        unsigned long start = 0, len = 10;
        char name[32] = "";
        if (sscanf(tok, "%lu:%31[A-Z_0-9]:%lu", &start, name, &len) < 2) continue;
        if (frame < start || frame >= start + len) continue;
        if (!strcmp(name, "STICK_UP")) ly = 32767;
        else if (!strcmp(name, "STICK_DOWN")) ly = -32767;
        else if (!strcmp(name, "STICK_LEFT")) lx = -32767;
        else if (!strcmp(name, "STICK_RIGHT")) lx = 32767;
        else if (!strcmp(name, "RSTICK_UP")) ry = 32767;
        else if (!strcmp(name, "RSTICK_DOWN")) ry = -32767;
        else if (!strcmp(name, "RSTICK_LEFT")) rx = -32767;
        else if (!strcmp(name, "RSTICK_RIGHT")) rx = 32767;
        else if (!strcmp(name, "TILT_UP")) tilt_p = 30;
        else if (!strcmp(name, "TILT_DOWN")) tilt_p = -30;
        else if (!strcmp(name, "TILT_LEFT")) tilt_r = -30;
        else if (!strcmp(name, "TILT_RIGHT")) tilt_r = 30;
        else if (!strcmp(name, "TURN_UP")) turn_p = 60;
        else if (!strcmp(name, "TURN_DOWN")) turn_p = -60;
        else if (!strcmp(name, "TURN_LEFT")) turn_y = 90;
        else if (!strcmp(name, "TURN_RIGHT")) turn_y = -90;
        else if (!strncmp(name, "STICK_", 6) && name[6] >= '0' && name[6] <= '9') {
            double r = atoi(name + 6) * 3.14159265358979 / 180;
            lx = (int32_t)lround(cos(r) * 32767), ly = (int32_t)lround(sin(r) * 32767);
        }
        for (int i = 0; i < 16; i++) if (!strcmp(name, names[i])) b |= 1ull << i;
    }
    script_buttons = b;
    script_lx = lx;
    script_ly = ly;
    script_rx = rx;
    script_ry = ry;
    motion_script(tilt_p, tilt_r, turn_p, turn_y);
}

static bool ui_menu_active(void) {
    return framepace_title_ui() || framepace_menu_ui() || (framepace_in_event() && framepace_dialogue_ui());
}

// game_menu_swap_ab (a settings file from before Controls > Confirm button): the controller's A and B change places in the
// pause menu, the map and the title screen, and runtime/nvn/glyphs.c's prompts with them.
bool input_menu_ab_swapped(void) {
    return g_settings.game_menu_swap_ab && (framepace_menu_ui() || framepace_title_ui());
}

// A button still down when that swap comes or goes would turn into the other one, a press nobody made (closing the map
// with A also talked to whoever stood there): A and B say nothing from then until both are up. The same when the bindings
// move them: Confirm button changed on the game's own page would make the press that chose it go back. fill_state looks at the
// swap at each of the game's polls; the runtime's own readers (input_buttons_now) get the same answer.
static bool menu_ab_on, menu_ab_waiting;
static int menu_ab_at[2] = {-100, -100};  // (where the bindings had A and B at the last poll; -100: no poll yet)
static void menu_ab_update(uint64_t pad) {
    const bool on = input_menu_ab_swapped();
    if (on != menu_ab_on) menu_ab_on = on, menu_ab_waiting = true;
    const int a = g_bind_pad[BIND_A], b = g_bind_pad[BIND_B];
    if (a != menu_ab_at[0] || b != menu_ab_at[1]) {
        if (menu_ab_at[0] != -100) menu_ab_waiting = true;
        menu_ab_at[0] = a, menu_ab_at[1] = b;
    }
    if (!(pad & (1ull << BTN_A | 1ull << BTN_B))) menu_ab_waiting = false;
}
static uint64_t menu_ab_swap(uint64_t pad) {  // (the pad's buttons, menu_ab_update's answer applied)
    const uint64_t ab = 1ull << BTN_A | 1ull << BTN_B;
    if (menu_ab_waiting) return pad & ~ab;
    return menu_ab_on ? (pad & ~ab) | (pad >> BTN_A & 1) << BTN_B | (pad >> BTN_B & 1) << BTN_A : pad;
}
// (the same buttons, which the bindings of play read from the pad on their own; a key's stay)
static uint64_t menu_ab_muted(uint64_t keys) {
    return menu_ab_waiting ? (1ull << BTN_A | 1ull << BTN_B) & ~keys : 0;
}

// With Prompts follow action bindings on, a talk, a shop, a question and an item's window each take A from the button the
// picture shows and from Menu: confirm (act_window_confirm). The second one counts only from a press made in the window:
// Interact's own press, still down as the talk it started came up, would answer the first line. Down from before, it
// waits until it is up; if A was already down the bit just stays, which is no new press either.
enum { WINDOW_NONE, WINDOW_ITEM, WINDOW_TALK };
static int window_was;
static bool window_a_was, window_a_waiting;
RT_ON_RESET(window_confirm_reset) { window_was = WINDOW_NONE; window_a_was = window_a_waiting = false; }
static uint64_t window_confirm(uint64_t raw, int window, bool other) {
    const uint64_t a = 1ull << BTN_A;
    if (window != window_was) window_was = window, window_a_waiting = other && !window_a_was;
    if (!other) window_a_waiting = false;
    if (window != WINDOW_NONE && other && !window_a_waiting) raw |= a;
    window_a_was = (raw & a) != 0;
    return raw;
}

// The ones a keyboard or mouse holds (the interactive map takes its keys as they are pressed: strip_press)
uint64_t input_buttons_keyboard(void) { return key_buttons; }

// Buttons held right now (keyboard, gamepad, test script), independent of whether the game polls (movies).
uint64_t input_buttons_now(void) {
    bool muted = (!win_focused && !host_test) || menu_input_captured();
    bool pad_muted = (!pad_focused() && !host_test) || menu_input_captured();
    const uint64_t kb = muted ? 0 : key_buttons | quick_click_buttons();
    uint64_t raw = kb | (pad_muted ? 0 : menu_ab_swap(pad_buttons));
    if (!(muted && pad_muted) && !ui_menu_active() && !pc_cursor_active())
        raw = act_gameplay_buttons(raw, game_key, pad_muted ? 0 : host_buttons) & ~menu_ab_muted(kb);
    uint64_t b = raw | (muted ? 0 : escape_buttons) | script_buttons;
    control_input_apply(&b, NULL, NULL, NULL, NULL);
    return b;
}

// Accessibility > Hold-to-toggle for ZL (shield / focus) and ZR (bow aim) in gameplay.
static bool zl_latched, zr_latched, prev_phys_zl, prev_phys_zr;
RT_ON_RESET(toggle_buttons_reset) { zl_latched = zr_latched = prev_phys_zl = prev_phys_zr = false; }
static uint64_t toggle_buttons(uint64_t b, bool in_play) {
    bool phys_zl = (b & (1ull << BTN_ZL)) != 0;
    bool phys_zr = (b & (1ull << BTN_ZR)) != 0;
    if (!in_play) {
        zl_latched = zr_latched = false;
        prev_phys_zl = phys_zl;
        prev_phys_zr = phys_zr;
        return b;
    }
    if (!g_settings.toggle_zl) {
        zl_latched = false;
    } else {
        if (phys_zl && !prev_phys_zl) zl_latched = !zl_latched;
        if (zl_latched) b |= (1ull << BTN_ZL);
        else b &= ~(1ull << BTN_ZL);
    }
    if (!g_settings.toggle_zr) {
        zr_latched = false;
    } else {
        if (phys_zr && !prev_phys_zr) zr_latched = !zr_latched;
        if (zr_latched) b |= (1ull << BTN_ZR);
        else b &= ~(1ull << BTN_ZR);
    }
    prev_phys_zl = phys_zl;
    prev_phys_zr = phys_zr;
    return b;
}

// Accessibility > Toggle sprint (#1102): a press of the sprint button (B; X when the game's own option swaps jump and
// cancel) while Link moves keeps it held until he stops (the left stick back at rest), it is pressed again, or a menu,
// a cutscene or a talk takes over. Not on horseback, where B slows the horse.
static bool sprint_latched, prev_phys_sprint;
RT_ON_RESET(toggle_sprint_reset) { sprint_latched = prev_phys_sprint = false; }
static bool horse_riding(void);
static bool sprint_can_latch;  // (this poll: the setting on, in play, not on a horse, the stick moving)
// The game's Swap jump and cancel (JumpButtonChange), for the sprint button here and the action answers
// (act_jump_swap). Every poll from the game's memory once the flag is there (a lookup and a byte): read twice a second,
// the runtime's copy lagged the game's after a load or a change, and meanwhile Cancel's own button jumped. Before the
// game has the flag, from option.sav twice a second (a file read).
static int jump_swap(void) {
    static int swap;
    static uint64_t file_checked;
    const int was = swap;
    if (game_opt_live(GOPT_JUMP_SWAP)) swap = game_opt_get(GOPT_JUMP_SWAP);
    else {
        uint64_t now = plat_now_ns();
        if (now - file_checked > 500000000ull) file_checked = now, swap = game_opt_get(GOPT_JUMP_SWAP);
    }
    if (swap != was) {
        act_jump_swap(swap);
        if (act_log_enabled()) LOG("[act] Swap jump and cancel is %s\n", swap ? "on" : "off");
    }
    return swap;
}

static uint64_t toggle_sprint(uint64_t b, int32_t lx, int32_t ly, bool in_play) {
    const int swap = jump_swap();
    int btn = swap ? BTN_X : BTN_B;
    bool moving = (int64_t)lx * lx + (int64_t)ly * ly >= 8000ll * 8000;
    sprint_can_latch = g_settings.toggle_sprint && in_play && !horse_riding() && moving;
    // (Sprint bound elsewhere, #1251: B is another action then, and the latch is the action's, below)
    bool phys = !act_sprint_custom() && ((b >> btn) & 1);
    if (!sprint_can_latch) sprint_latched = false;
    else if (phys && !prev_phys_sprint) sprint_latched = !sprint_latched;
    prev_phys_sprint = phys;
    if (sprint_latched && !act_sprint_custom()) b |= 1ull << btn;
    return b;
}

// The same latch for the Sprint action when it has a binding of its own (runtime/hle/bindings.c act_poll, right after
// toggle_sprint in the same poll): held, whether its binding is down; returns whether the game sees it held
bool input_toggle_sprint_action(bool held) {
    static bool prev;
    if (!sprint_can_latch) sprint_latched = false;
    else if (held && !prev) sprint_latched = !sprint_latched;
    prev = held;
    return sprint_latched || held;
}

static int32_t clamp_axis(int32_t v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : v; }

// A springing stick can cross center and briefly flick the selection in the opposite direction.
// Allow a firm reversal immediately, and a weaker reversal once the rebound window has passed.
#define MENU_STICK_RELEASE 8000
#define MENU_STICK_ENGAGE 12000
#define MENU_STICK_FIRM_REVERSE 26000
#define MENU_STICK_REBOUND_NS 40000000ull

static struct {
    int direction;
    bool releasing;
    uint64_t release_ns;
} menu_stick;

RT_ON_RESET(menu_stick_reset) {
    menu_stick.direction = 0;
    menu_stick.releasing = false;
}

static int32_t menu_stick_x(int32_t x, bool active) {
    if (!active) {
        menu_stick_reset();
        return x;
    }

    int direction = (x > 0) - (x < 0);
    int magnitude = abs(x);
    if (menu_stick.direction && (direction != menu_stick.direction || magnitude < MENU_STICK_RELEASE)) {
        uint64_t now = plat_now_ns();
        if (!menu_stick.releasing) {
            menu_stick.releasing = true;
            menu_stick.release_ns = now;
        }
        if (now - menu_stick.release_ns >= MENU_STICK_REBOUND_NS) menu_stick_reset();
        else if (direction != menu_stick.direction && magnitude < MENU_STICK_FIRM_REVERSE) return 0;
    }
    if (magnitude >= MENU_STICK_ENGAGE) {
        menu_stick.direction = direction;
        menu_stick.releasing = false;
    }
    return x;
}

// NpadFullKeyState / NpadHandheldState / NpadJoy*State share this layout (0x28 bytes):
// {int64 sampling, u64 buttons, AnalogStick L {x,y}, AnalogStick R {x,y}, u32 attributes}
static void fill_state(Cpu *c) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[1];
    memset(s, 0, 0x28);
    *(int64_t *)s = ++sampling;
    static int nlog;
    if (nlog < 6 && (sampling % 600) == 1) { nlog++; LOG("[input] GetNpadState id %#x lr %llx\n", id, (unsigned long long)c->x[30]); }
    if (id != 0) return;  // docked: only player 1 (FullKey); Handheld stays disconnected
    extern uint64_t g_watch_lo, g_watch_hi;
    if (id == 0 && !g_pad_obj) g_pad_obj = c->x[1] - 8;
    if (id == 0 && !g_watch_lo && getenv("SAVAGEWIND_WATCH_PAD")) {
        unsigned lo = 0x98 + 0x10, hi = 0x98 + 0x48;  // offsets from the controller manager
        sscanf(getenv("SAVAGEWIND_WATCH_PAD"), "%x,%x", &lo, &hi);
        g_watch_lo = c->x[1] - 8 - 0x98 + lo;
        g_watch_hi = c->x[1] - 8 - 0x98 + hi;
        LOG("[input] watching controller object %llx\n", (unsigned long long)(c->x[1] - 8));
    }
    bool menu = (!win_focused && !host_test) || menu_input_captured();  // host controls belong to the focused game window
    // the controller may be live on its own (Controls), or muted on its own (Input source = Keyboard/Mouse); overlay owns all
    bool pad_menu = (!pad_focused() && !host_test) || menu_input_captured();
    bool any_live = !menu || !pad_menu;

    // Customized actions use host bindings during play. Factory-default actions and all queries in menus, with
    // the window unfocused or the overlay up, use the Switch layer, so no binding can lock the player out.
    // A cutscene or a fanfare reads the buttons themselves (Skip on X), so they go to the button its prompt shows: its
    // action's, or the Switch layer's with Prompts follow action bindings off (runtime/nvn/glyphs.c resolve_face). So
    // does the scope (Place pin on A, #1829) with that setting on; with it off it is as the rest of play.
    extern bool ui_scope_up(void);  // runtime/ui_layout.c
    bool ui_menu = ui_menu_active();
    // Mouse bow aiming's ZR and B. The game's Swap jump and cancel reads Cancel on X. With Bow or Cancel on a binding of
    // its own the game asks for the action and not for the button, so the two are held as actions too (#1947).
    uint64_t bow = pc_bow_sample();
    if (menu) bow = 0;
    act_added((bow >> BTN_ZR & 1) << ACT_BOW | (bow >> BTN_B & 1) << ACT_CANCEL);
    if ((bow >> BTN_B & 1) && jump_swap()) bow ^= 1ull << BTN_B | 1ull << BTN_X;
    bool in_menu = !any_live || ui_menu, event = !in_menu && framepace_in_event();
    bool scope = !in_menu && !event && g_settings.prompts_follow && ui_scope_up();
    uint64_t kbtn = menu ? 0 : key_buttons;
    uint64_t pbtn = pad_menu ? 0 : pad_buttons;
    menu_ab_update(pbtn);
    pbtn = menu_ab_swap(pbtn);
    uint64_t raw = kbtn | pbtn;
    if (!in_menu && !(event && !g_settings.prompts_follow))
        raw = (event ? act_gameplay_buttons : scope ? act_scope_buttons : act_game_buttons)(raw, game_key, pad_menu ? 0 : host_buttons) &
              ~menu_ab_muted(kbtn);
    const bool talk = ui_menu && any_live && !framepace_title_ui() && !framepace_menu_ui();
    const int window = !g_settings.prompts_follow ? WINDOW_NONE : talk ? WINDOW_TALK : event ? WINDOW_ITEM : WINDOW_NONE;
    // (asked in play too, as the talk Interact is about to start: a press from before the window is told from one in it)
    raw = window_confirm(raw, window, any_live && act_window_confirm(window != WINDOW_ITEM, game_key, (pad_menu || menu_ab_waiting) ? 0 : host_buttons));
    uint64_t b = raw | (menu ? 0 : escape_buttons | quick_click_buttons()) | script_buttons;
    const uint64_t lost = pad_lost_buttons(b);  // (with the window in the background too)
    if (!menu) b |= auto_continue_buttons(b), b |= game_over_buttons(b);  // (not while the overlay has the controls)
    b=pc_cursor_buttons(b);
    // (Accessibility toggles: a menu, a cutscene or a talk lets go, so the shield or the bow isn't still up after it)
    bool in_play = !in_menu && !pc_cursor_active() && !framepace_in_event() && !framepace_dialogue_ui();
    b = toggle_buttons(b, in_play);
    b |= bow;  // (not through Toggle bow aim: each of the mouse's shots would let the bow go instead of drawing it again)
    extern bool game_options_hold_a(void);  // runtime/ui/game_options.mm: the Achievements page is up
    if (game_options_hold_a()) b &= ~(1ull << BTN_A);
    {   // injected Plus: held for ~10 presented frames (the game polls several times per frame)
        extern uint64_t renderer_present_count(void);
        static uint64_t until;
        if (g_inject_plus > 0) { until = renderer_present_count() + 10; g_inject_plus = 0; }
        if (renderer_present_count() < until) b |= 1ull << BTN_PLUS;
    }
    b |= lost;
    // (the sticks of a controller without a gyroscope turning a shrine apparatus move neither Link nor the camera
    // meanwhile; with one, the game keeps them as on the console)
    bool sticks = !pad_menu && !(dualstick_on() && !motion_has_sensors());
    int32_t plx = sticks ? pad_lx : 0, ply = sticks ? pad_ly : 0, prx = sticks ? pad_rx : 0, pry = sticks ? pad_ry : 0;
    bool menu_stick_active = sticks && g_settings.menu_stick_debounce &&
                             (framepace_quick_ui() || (ui_menu && !framepace_map_ui()));
    prx = menu_stick_x(prx, menu_stick_active);
    bool map_keys=pc_cursor_map_navigation();
    int32_t klx = menu || map_keys ? 0 : key_lx, kly = menu || map_keys ? 0 : key_ly;
    horse_keyboard_stick(&klx, &kly);
    int32_t lx = clamp_axis(klx + plx + script_lx);
    int32_t ly = clamp_axis(kly + ply + script_ly);
    // Gate at each poll: an arrow or Enter held when a menu closes must never move the player or press A.
    // Event activity also includes cutscenes and fanfares, so it cannot identify dialogue choices safely.
    if (!menu && (framepace_title_ui() || framepace_menu_ui())) {
        lx = clamp_axis(lx + menu_lx);
        ly = clamp_axis(ly + menu_ly);
        if (menu_confirm) b |= 1ull << BTN_A;
    }
    int32_t mx = 0, my = 0;
    if (!menu) mouse_stick(&mx, &my);
    int32_t rx = clamp_axis(((menu ? 0 : key_rx + mx) + (pad_menu ? 0 : prx)) + script_rx),
             ry = clamp_axis(((menu ? 0 : key_ry + my) + (pad_menu ? 0 : pry)) + script_ry);
    if (!menu && framepace_menu_ui() && !framepace_map_ui()) {
        int32_t sub_k = (game_key_slot(BIND_MENU_SUBTAB_NEXT) - game_key_slot(BIND_MENU_SUBTAB_PREV)) * 32767;
        int32_t sub_p = pad_menu ? 0 : ((held_pad(BIND_MENU_SUBTAB_NEXT) ? 1 : 0) - (held_pad(BIND_MENU_SUBTAB_PREV) ? 1 : 0)) * 32767;
        int32_t sub_w = pc_cursor_page_stick() * 32767;
        if (sub_k || sub_p || sub_w) rx = clamp_axis(rx + sub_k + sub_p + sub_w);
    }
    // d-pad / arrow keys walk (setting) while the stick is at rest. "At rest" has a dead zone: a controller's stick
    // never reads exactly 0 (a DualSense rests at a few hundred), which used to turn the d-pad off altogether.
    if ((!menu || !pad_menu) && g_settings.dpad_move && (int64_t)lx * lx + (int64_t)ly * ly < 8000ll * 8000) {
        uint64_t d = (menu ? 0 : key_buttons) | (pad_menu ? 0 : pad_buttons) | script_buttons;
        int dx = (int)((d >> BTN_RIGHT) & 1) - (int)((d >> BTN_LEFT) & 1);
        int dy = (int)((d >> BTN_UP) & 1) - (int)((d >> BTN_DOWN) & 1);
        // (while Magnesis holds an object, up and down push it away and pull it closer: Link walked as well, #1581)
        if (dy && magnesis_holding()) dy = 0;
        int32_t m = dx && dy ? 23170 : 32767;  // diagonals: same speed (32767 / sqrt 2)
        if (dx || dy) lx = dx * m, ly = dy * m;
    }
    // Mirrored world (Gameplay page): the scene is flipped left to right (runtime/nvn/vulkan/exec.c scene_post), so in
    // play left and right on the sticks, the keys and the mouse go the other way; the game's menus and the overlay
    // are not flipped (the gyroscope: runtime/hle/motion.c mirror)
    // (While a message box shows, the camera still takes the right stick: that one stays flipped, #1936. The left one moves
    // Link under a line spoken in play, and the choices of a conversation, which aren't flipped.)
    extern bool ui_layout_mirror_rotate(void);  // runtime/ui_layout.c
    bool play_sticks = !framepace_quick_ui() && !framepace_menu_ui() && !framepace_title_ui() && (!in_menu || cam_reading());
    if (g_settings.mirrored_world &&
        (play_sticks || framepace_map_ui() || map_keys || ui_layout_mirror_rotate())) {  // (in play, on the map and turning
                                                                                         //  Link in the inventory)
        rx = -rx;
        if (!(in_menu && framepace_dialogue_ui() && framepace_in_event())) lx = -lx;
    }
    control_input_apply(&b, &lx, &ly, &rx, &ry);
    // (after the control endpoint's buttons and sticks: a scripted press latches as a player's does)
    b = toggle_sprint(b, lx, ly, in_play);
    b = unconsumed_buttons(b);
    { extern uint64_t quick_replace_buttons(uint64_t); b = quick_replace_buttons(b); }
    b = quick_drop_action_filter_buttons(b);
    // (Tilink Beats, the Master Cycle Zero's radio: R, and the selector's stick and d-pad, are its own while Link rides)
    tilinkbeats_input(&b, &rx, &ry, in_play, 1ull << BTN_R, 1ull << BTN_LEFT, 1ull << BTN_RIGHT);
    bool guard_assist = (g_settings.guard_crouch != GUARD_ACTION_ON || g_settings.guard_scope != GUARD_ACTION_ON) &&
                        in_play && !dualstick_on() && !pc_gyro_keyboard_active() && !freecam_active();
    act_moving((int64_t)lx * lx + (int64_t)ly * ly > 8000ll * 8000);
    prompt_text_poll();
    b = act_poll(!in_menu, b, guard_assist ? g_settings.guard_crouch : GUARD_ACTION_ON,
                 guard_assist ? g_settings.guard_scope : GUARD_ACTION_ON);
    // stick directions also appear as buttons (bits 16-23)
    if (lx < -16000) b |= 1ull << 16;
    if (ly > 16000) b |= 1ull << 17;
    if (lx > 16000) b |= 1ull << 18;
    if (ly < -16000) b |= 1ull << 19;
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    *(uint64_t *)(s + 8) = b;
    static uint64_t last_b;
    if (b != last_b && getenv("SAVAGEWIND_INPUT")) LOG("[input] id %#x buttons %#llx (sampling %lld, lr %llx)\n", id, (unsigned long long)b, (long long)sampling, (unsigned long long)c->x[30]);
    last_b = b;
    *(int32_t *)(s + 16) = lx;
    *(int32_t *)(s + 20) = ly;
    *(int32_t *)(s + 24) = rx;
    *(int32_t *)(s + 28) = ry;
    *(uint32_t *)(s + 32) = 1;  // IsConnected
}

HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_state_fullkey) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_state_dual) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_state_left) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_state_handheld) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_state_right) { fill_state(c); }

// int GetNpadStates(State *out, int count, const NpadIdType &id): the newest `count` samples, newest first (BOTW
// 1.8.2 reads its controllers only this way). Every sample is the current state, with sampling numbers counting
// back from the newest.
static void fill_states(Cpu *c) {
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    int count = (int)c->x[1];
    uint64_t id_ptr = c->x[2];
    if (!out || count <= 0) { c->x[0] = 0; return; }
    uint64_t saved = c->x[1];
    c->x[1] = id_ptr;  // (fill_state's arguments: state, &id)
    fill_state(c);
    c->x[1] = saved;
    int64_t newest = *(int64_t *)out;
    for (int i = 1; i < count; i++) {
        memcpy(out + 0x28 * i, out, 0x28);
        *(int64_t *)(out + 0x28 * i) = newest - i;
    }
    c->x[0] = (uint64_t)count;
}
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", hid_states_fullkey) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", hid_states_dual) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", hid_states_left) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", hid_states_handheld) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", hid_states_right) { fill_states(c); }

// FullKey for player 1 only (we report docked mode, where Handheld is unavailable)
HLE_FUNC("_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    static int nlog;
    if (nlog++ < 4) LOG("[input] GetNpadStyleSet id %#x\n", id);
    c->x[0] = id == 0 ? 1 : 0;  // docked: no handheld controller
}

// BindNpadStyleSetUpdateEvent(id, SystemEventType*, clear mode): signaled once so the game sees a
// controller connected.
#include "../kernel.h"
HLE_FUNC("_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS_2os15SystemEventTypeENS3_14EventClearModeE", hid_bind_style_event) {
    KEvent *ev;
    uint32_t r = kernel_create_event(&ev);
    klock();
    kernel_signal(ev);
    kunlock();
    uint64_t clear_mode = c->x[2];
    c->x[0] = c->x[1];
    c->x[1] = r;
    c->x[2] = 0;
    c->x[3] = clear_mode;
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
    LOG("[input] style set update event bound\n");
}

// The SDK's vibration node graph stays recompiled; its mixed output reaches services/hid_set.c.
HLE_FUNC("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", hid_init_vibration) { (void)c; }
HLE_FUNC("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_vibration_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int n = (int)c->x[1] < 2 ? (int)c->x[1] : 2;
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2];
    for (int i = 0; i < n; i++) out[i] = 3u | (id & 0xFF) << 8 | (uint32_t)i << 16;  // style, player, device, padding
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", hid_vibration_info) {
    uint32_t *info = (uint32_t *)(uintptr_t)c->x[0];
    uint32_t h = *(uint32_t *)(uintptr_t)c->x[1];
    info[0] = 1;        // VibrationDeviceType_LinearResonantActuator
    info[1] = 1 + ((h >> 16) & 1);  // position: left = 1, right = 2
}
