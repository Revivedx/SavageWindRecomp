// Exercise the window-thread cursor policy and ordinary gameplay bindings without opening a window.
// Unrelated guest imports are left out; SDL window operations are replaced below.
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle.h"
// The test calls the host entry points directly; don't root unrelated guest imports in HLE sections.
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/hle/input.c"
uint64_t quick_drop_action_filter_buttons(uint64_t b) { return b; }
#include "../runtime/hle/bindings.c"
#include "../runtime/map_strip.c"

Settings g_settings = {.mouse_camera = true, .pc_cursor = true};
static bool pointer_ui, map_pointer, captured, freed, visible = true, relative, rotate_drag;
static bool gyro_active, game_menu, title_menu, motion_tilt, gyro_reset;
static int gyro_pitch, gyro_roll, gyro_yaw;
static float tilt_mouse_x, tilt_mouse_y, tilt_mouse_yaw;
static bool sensor_pad;
static bool sensor_turning;  // (motion_turning: the controller is being turned)
static int relative_changes, visibility_changes;
static uint64_t now = 1000000000;

bool pc_cursor_active(void) { return pointer_ui; }
bool pc_cursor_hide_system(void) { return map_pointer; }
bool pc_cursor_map_navigation(void) { return map_pointer; }
bool pc_cursor_rotate_drag(void) { return rotate_drag; }
uint64_t pc_cursor_buttons(uint64_t buttons) { return buttons; }
int pc_cursor_page_stick(void) { return 0; }
void pc_cursor_window(SDL_Window *w) { (void)w; }
bool menu_input_captured(void) { return captured; }
static int armor_steps;
void equip_set_step(int by) { armor_steps += by; }
bool prof_toggle(void) { return false; }
bool menu_cursor_free(void) { return freed; }
void vibration_update(SDL_Gamepad *p, bool focused, int tension) { (void)p; (void)focused; (void)tension; }
void vibration_pad_closed(SDL_Gamepad *p) { (void)p; }
void motion_tilt_held(bool held) { motion_tilt = held; }
bool pc_gyro_keyboard_active(void) { return gyro_active; }
void motion_keyboard(int p,int r,int y,bool reset) { gyro_pitch=p;gyro_roll=r;gyro_yaw=y;gyro_reset=reset; }
void motion_poll(void) {}
bool control_enabled(void) { return false; }
bool control_fly_toggle(void) { abort(); }
void control_fly_wheel(float notches) { (void)notches;abort(); }
// (the free camera, hle/freecam.c: off here)
bool freecam_active(void) { return false; }
void freecam_toggle(void) { abort(); }
void freecam_key(int scancode, bool down) { (void)scancode; (void)down; abort(); }
void freecam_pad_buttons(uint32_t buttons) { (void)buttons; }  // (camera path keys: off with the free camera)
static int photo_takes = 0;
void photo_take(void) { photo_takes++; }
void photo_pad(uint32_t buttons) { (void)buttons; }
bool settings_steam_deck(void) { return false; }
void freecam_mouse(float dx, float dy) { (void)dx; (void)dy; abort(); }
void freecam_pad(float lx, float ly, float rx, float ry, float up, float down, bool fast, bool slow) {
    (void)lx; (void)ly; (void)rx; (void)ry; (void)up; (void)down; (void)fast; (void)slow;
}
void control_input_frame(uint64_t frame) { (void)frame; }
void control_input_apply(uint64_t *b,int32_t *lx,int32_t *ly,int32_t *rx,int32_t *ry) {
    (void)b;(void)lx;(void)ly;(void)rx;(void)ry;
}
uint64_t renderer_present_count(void) { return 0; }
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w) {
    (void)w;return win_focused?SDL_WINDOW_INPUT_FOCUS:0;
}
uint64_t plat_now_ns(void) { return now; }
void plat_accessibility_shortcuts(bool allow) { (void)allow; }
GameSites g_site;  // (no game: runtime/hle/bindings.c finds no HUD prompt)
const char *g_game_version;  // (no game: the bow is idle)
uint64_t g_heap_max;
void sheikah_cursor_use(SDL_Window *w) { (void)w; }
bool SDL_SetWindowRelativeMouseMode(SDL_Window *w, bool on) {
    (void)w; relative = on; relative_changes++; return true;
}
bool SDL_CursorVisible(void) { return visible; }
bool SDL_ShowCursor(void) { visible = true; visibility_changes++; return true; }
bool SDL_HideCursor(void) { visible = false; visibility_changes++; return true; }
SDL_MouseButtonFlags SDL_GetMouseState(float *x, float *y) { (void)x; (void)y; return 0; }

// Unrelated game/window entry points must never run in this synthetic test.
void pc_cursor_frame(void) { abort(); }
bool framepace_menu_ui(void) { return game_menu; }
bool framepace_quick_ui(void) { return false; }
bool framepace_map_ui(void) { return false; }
bool framepace_title_ui(void) { return title_menu; }
Cpu *kernel_current_cpu(void) { abort(); }
static bool quick_open, sort_shown;  // (the quick menu, as pc_cursor.c drops the clicks over it, and its prompts)
static int drop_shown, quick_dropped;
bool pc_cursor_quick_menu(void) { return quick_open; }
bool quick_inventory_sort_hint(void) { return sort_shown; }
int quick_drop_hint_state(void) { return drop_shown; }
bool pc_cursor_event(const SDL_Event *e) {
    if (!quick_open || (e->type != SDL_EVENT_MOUSE_BUTTON_DOWN && e->type != SDL_EVENT_MOUSE_BUTTON_UP)) return false;
    quick_dropped++;
    return true;
}
void motion_pad_opened(SDL_Gamepad *p) { (void)p; abort(); }
void motion_pad_closed(void) { abort(); }
void motion_sensor_event(const SDL_Event *e) { (void)e; abort(); }
void motion_mouse(float x, float y) { tilt_mouse_x=x;tilt_mouse_y=y; }
void motion_mouse_yaw(float steps) { tilt_mouse_yaw=steps; }
bool motion_has_sensors(void) { return sensor_pad; }
bool motion_turning(void) { return sensor_pad && sensor_turning; }
void motion_script(float p, float r, float x, float y) { (void)p; (void)r; (void)x; (void)y; abort(); }
void motion_pads(SDL_Gamepad *in_use, SDL_Gamepad *const *p, int n) { (void)in_use; (void)p; (void)n; }
void motion_pad_removed(SDL_Gamepad *p) { (void)p; }
bool motion_pad_pressed(SDL_JoystickID id, uint64_t ns) { (void)id; (void)ns; return false; }
bool motion_pads_twins(SDL_JoystickID a, SDL_JoystickID b) { (void)a; (void)b; return false; }
bool motion_pad_sensor_only(SDL_Gamepad *p) { (void)p; return false; }
SDL_JoystickID motion_sensor_pad(void) { return 0; }
void motion_device_sensor_event(const SDL_Event *e) { (void)e; }
bool framepace_dialogue_ui(void) { return false; }
bool framepace_in_event(void) { return false; }
bool ui_scope_up(void) { return false; }
void watch_arm(void) { abort(); }

static void update(void) { input_mouse_update((SDL_Window *)(uintptr_t)1); }
// A tilt of the right stick (a fraction of full, along X) as a camera gets it: the Controls dead zone, then the game's
// stick input (its 0.5 % dead zone, the rest over 0.99, squared); whether that is a resting stick's noise
static bool stick_rest(float tilt) {
    _Atomic int32_t x, y;
    dead_zone(&x, &y, (int32_t)lroundf(tilt * 32767), 0, g_settings.stick_deadzone[1]);
    float m = x / 32767.0f;
    m = m > 0.005f ? (m - 0.005f) / 0.99f : 0;
    float v[2] = {m * m, 0};
    return gyro_rest(v);
}
// ---- the interactive map's strip: its keys and clicks, and what the game's map still gets of them
static void strip_draw(bool ready, bool busy) {  // a frame with the map up
    StripView v = {-168, -251, 42, {-590, -335, -490, -305}, ready, busy};
    map_strip_frame(&v);
}
static void key(SDL_Scancode sc, bool down) {
    SDL_Event e = {0};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.scancode = sc;
    input_handle_event(&e);
}
// A key pressed on the map that is the strip's: nothing of it for the game (its buttons, the menus' arrows and Enter)
static void strip_key(SDL_Scancode sc) {
    strip_draw(true, false);
    key(sc, true);
    assert(!key_buttons && !menu_lx && !menu_ly && !menu_confirm && !key_lx && !key_ly);
    key(sc, false);
    assert(!key_buttons);
}
static void strip_keys_test(void) {
    const uint64_t left = 1ull << BTN_LEFT, a = 1ull << BTN_A;
    game_menu = true;
    // the map not up: every key is the game's
    key(SDL_SCANCODE_4, true), assert(key_buttons == 1ull << BTN_DOWN && !map_strip_open());
    key(SDL_SCANCODE_4, false);
    // closed: only the opening key is the strip's; key 2 stays the sensor's, the arrows and Enter the menus'
    strip_draw(true, false);
    key(SDL_SCANCODE_2, true), assert(key_buttons == left), key(SDL_SCANCODE_2, false);
    key(SDL_SCANCODE_LEFT, true), assert(menu_lx == -32767), key(SDL_SCANCODE_LEFT, false);
    key(SDL_SCANCODE_RETURN, true), assert(menu_confirm);
    // opened with Enter still down since before: that press stays the game's until it is let go
    key(SDL_SCANCODE_4, true), assert(map_strip_live() && !key_buttons && menu_confirm && !map_strip_switched());
    key(SDL_SCANCODE_4, false), key(SDL_SCANCODE_RETURN, false);
    // open: arrows, Enter and the d-pad's keys choose and switch, and none of them reaches the map
    assert(map_strip_chosen() == 0);
    strip_key(SDL_SCANCODE_RIGHT), assert(map_strip_chosen() == 1);
    strip_key(SDL_SCANCODE_1), assert(map_strip_chosen() == 2);
    strip_key(SDL_SCANCODE_2), strip_key(SDL_SCANCODE_LEFT), strip_key(SDL_SCANCODE_LEFT);
    assert(map_strip_chosen() == STRIP_ITEMS - 1);
    strip_key(SDL_SCANCODE_RETURN), assert(map_strip_switched() == 1u << (STRIP_ITEMS - 1) && !map_strip_switched());
    strip_key(SDL_SCANCODE_KP_ENTER), assert(map_strip_switched());
    strip_key(SDL_SCANCODE_3), assert(map_strip_switched());
    strip_key(SDL_SCANCODE_UP), strip_key(SDL_SCANCODE_DOWN);
    assert(!map_strip_switched() && map_strip_chosen() == STRIP_ITEMS - 1);
    // any other key stays the game's, and Alt+Enter the window's
    strip_draw(true, false);
    key(SDL_SCANCODE_E, true), assert(key_buttons == a), key(SDL_SCANCODE_E, false);
    SDL_Event e = {0};
    e.type = SDL_EVENT_KEY_DOWN, e.key.scancode = SDL_SCANCODE_RETURN, e.key.mod = SDL_KMOD_LALT;
    input_handle_event(&e), key(SDL_SCANCODE_RETURN, false);
    assert(!map_strip_switched());
    // arrows and Enter bound to something in the game: not on the map while the strip is open, there again when closed
    g_bind_key2[BIND_A] = SDL_SCANCODE_LEFT, g_bind_key2[BIND_B] = SDL_SCANCODE_RETURN;
    strip_key(SDL_SCANCODE_LEFT), strip_key(SDL_SCANCODE_RETURN), assert(map_strip_switched());
    strip_draw(true, false);
    key(SDL_SCANCODE_LEFT, true);  // (held while the strip closes: still not the map's)
    key(SDL_SCANCODE_4, true), key(SDL_SCANCODE_4, false);
    assert(!map_strip_open() && !key_buttons);
    key(SDL_SCANCODE_LEFT, false);
    key(SDL_SCANCODE_LEFT, true), assert(key_buttons == a), key(SDL_SCANCODE_LEFT, false);
    g_bind_key2[BIND_A] = g_bind_key2[BIND_B] = 0;
    // the stamps up over the map; the records not read yet; the map gone; the keyboard off
    map_strip_act(STRIP_OPEN);
    strip_draw(true, true);
    key(SDL_SCANCODE_RETURN, true), assert(menu_confirm && !map_strip_switched()), key(SDL_SCANCODE_RETURN, false);
    strip_draw(false, false);
    key(SDL_SCANCODE_RETURN, true), assert(!menu_confirm && !map_strip_switched()), key(SDL_SCANCODE_RETURN, false);
    now += 200000000;
    key(SDL_SCANCODE_2, true), assert(key_buttons == left && !map_strip_live()), key(SDL_SCANCODE_2, false);
    strip_draw(true, false);
    g_settings.input_source = INPUT_SOURCE_PAD_MOUSE;
    key(SDL_SCANCODE_4, true), key(SDL_SCANCODE_4, false), assert(map_strip_open());
    g_settings.input_source = INPUT_SOURCE_AUTO;
    puts("PASS: the interactive map's keys, and none of them on the map under it");
}
static void strip_binding_test(void) {
    // the opening key is D-pad Down's until it has one of its own
    assert(map_strip_open() && bind_host(BIND_DEV_KEY, BIND_MAP_PLACES, false) == SDL_SCANCODE_4 &&
           bind_host(BIND_DEV_PAD, BIND_MAP_PLACES, false) == SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    g_bind_key[BIND_DOWN] = SDL_SCANCODE_G;
    strip_key(SDL_SCANCODE_G), assert(!map_strip_open());
    g_bind_key[BIND_DOWN] = SDL_SCANCODE_4;
    bind_set1(BIND_DEV_KEY, BIND_MAP_PLACES, SDL_SCANCODE_RIGHT);
    strip_key(SDL_SCANCODE_RIGHT), assert(map_strip_open());
    strip_key(SDL_SCANCODE_4), assert(map_strip_open());  // (D-pad Down does nothing then)
    strip_key(SDL_SCANCODE_RIGHT), assert(!map_strip_open());
    now += 200000000;
    key(SDL_SCANCODE_RIGHT, true), assert(menu_lx == 32767), key(SDL_SCANCODE_RIGHT, false);  // (the menus' arrow all the same)
    bind_set1(BIND_DEV_KEY, BIND_MAP_PLACES, 0);
    strip_draw(true, false);
    key(SDL_SCANCODE_4, true), assert(!map_strip_open());
    // (the game's D-pad Down then, and known as a key's: map_atlas.mm opens it with a controller's only)
    assert(input_buttons_keyboard() == 1ull << BTN_DOWN && !(input_buttons_now() & ~input_buttons_keyboard()));
    key(SDL_SCANCODE_4, false);
    // a side button of the mouse, bound to something else too
    bind_set1(BIND_DEV_KEY, BIND_MAP_PLACES, BIND_MOUSE + SDL_BUTTON_X1);
    g_bind_key2[BIND_X] = BIND_MOUSE + SDL_BUTTON_X1;
    pointer_ui = true;
    SDL_Event e = {0};
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN, e.button.button = SDL_BUTTON_X1;
    input_handle_event(&e), assert(map_strip_open() && !key_buttons);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP, input_handle_event(&e);
    pointer_ui = false;
    g_bind_key2[BIND_X] = 0;
    bind_set1(BIND_DEV_KEY, BIND_MAP_PLACES, BIND_HOST_DEFAULT);
    assert(bind_is_default(BIND_DEV_KEY));
    // a controller button of its own: on the map the press is the strip's alone, elsewhere the button's as ever
    host_test = true;
    bind_set1(BIND_DEV_PAD, BIND_MAP_PLACES, SDL_GAMEPAD_BUTTON_NORTH);
    test_pad = 1u << SDL_GAMEPAD_BUTTON_NORTH;
    recompute_pad(), assert(!map_strip_open() && !pad_buttons);
    now += 200000000;  // (the map closes with it held)
    recompute_pad(), assert(!pad_buttons);
    test_pad = 0, recompute_pad();
    test_pad = 1u << SDL_GAMEPAD_BUTTON_NORTH;
    recompute_pad(), assert(!map_strip_open() && pad_buttons == 1ull << BTN_X);
    test_pad = 0, recompute_pad();
    bind_set1(BIND_DEV_PAD, BIND_MAP_PLACES, BIND_HOST_DEFAULT);
    strip_draw(true, false);
    test_pad = 1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN;  // (D-pad Down again: it goes the way it always did, map_atlas.mm presses)
    recompute_pad(), assert(!map_strip_open() && pad_buttons == 1ull << BTN_DOWN);
    test_pad = 0, recompute_pad();
    host_test = false;
    puts("PASS: the interactive map's own key, mouse button and controller button");
}
static void strip_clicks_test(void) {
    strip_draw(true, false);
    assert(map_strip_at(0, -251) < 0 && !map_strip_click(true, 0, -251));  // (closed: the icons' place is the map's)
    assert(map_strip_click(true, -540, -320) && map_strip_click(false, -540, -320) && map_strip_open());
    // an icon switches on the release over it, and the map gets neither edge
    for (int i = 0; i < STRIP_ITEMS; i++) {
        float x = -168 + 42 * i;
        assert(map_strip_at(x, -251) == i && map_strip_at(x + 17, -268) == i);
        assert(map_strip_click(true, x, -251) && !map_strip_switched());
        assert(map_strip_click(false, x + 5, -250) && map_strip_switched() == 1u << i && map_strip_chosen() == i);
    }
    assert(map_strip_at(0, -200) < 0 && map_strip_at(-200, -251) < 0 && map_strip_at(200, -251) < 0);
    assert(map_strip_click(true, 0, -251) && map_strip_click(false, 0, 100) && !map_strip_switched());   // (let go elsewhere)
    assert(!map_strip_click(true, 0, 100) && !map_strip_click(false, 0, -251) && !map_strip_switched());  // (a drag of the map)
    assert(map_strip_click(true, 0, -251));
    map_strip_drop();
    assert(!map_strip_click(false, 0, -251) && !map_strip_switched());
    // the pointer chooses what it enters, and the keys go on from there with it resting
    map_strip_pointer(-168, -251), assert(map_strip_chosen() == 0 && map_strip_over() == 0);
    strip_key(SDL_SCANCODE_RIGHT), map_strip_pointer(-167, -251), assert(map_strip_chosen() == 1);
    map_strip_pointer(0, 0), assert(map_strip_over() == -1 && map_strip_chosen() == 1);
    strip_draw(true, true);
    assert(!map_strip_click(true, 0, -251) && !map_strip_click(true, -540, -320));
    now += 200000000;
    game_menu = false;
    puts("PASS: the interactive map's clicks and pointer");
}

// The next / previous armor set (#643): one step per press, none for a key held on, unbound or pressed in the overlay
static void armor_set_test(void) {
    key(SDL_SCANCODE_F9, true), key(SDL_SCANCODE_F9, false);
    assert(!armor_steps);
    g_bind_key[BIND_ARMOR_NEXT] = SDL_SCANCODE_F9, g_bind_key2[BIND_ARMOR_PREV] = SDL_SCANCODE_F10;
    key(SDL_SCANCODE_F9, true), key(SDL_SCANCODE_W, true), key(SDL_SCANCODE_W, false);
    assert(armor_steps == 1);
    key(SDL_SCANCODE_F9, false), key(SDL_SCANCODE_F9, true), key(SDL_SCANCODE_F9, false);
    assert(armor_steps == 2);
    key(SDL_SCANCODE_F10, true), key(SDL_SCANCODE_F10, false);
    assert(armor_steps == 1);
    captured = true;
    key(SDL_SCANCODE_F9, true);
    captured = false;
    key(SDL_SCANCODE_W, true), key(SDL_SCANCODE_W, false), key(SDL_SCANCODE_F9, false);
    assert(armor_steps == 1);
    g_bind_key[BIND_ARMOR_NEXT] = g_bind_key2[BIND_ARMOR_PREV] = 0;
}
int main(void) {
    unsetenv("SAVAGEWIND_INPUT"); unsetenv("SAVAGEWIND_HOST_INPUT");
    assert(g_bind_key[BIND_RIGHT] == SDL_SCANCODE_1);
    assert(g_bind_key[BIND_LEFT] == SDL_SCANCODE_2);
    assert(g_bind_key[BIND_UP] == SDL_SCANCODE_3);
    assert(g_bind_key[BIND_DOWN] == SDL_SCANCODE_4);
    update(); assert(relative && !visible);
    pointer_ui = true;
    update(); assert(!relative && visible);  // ordinary menus still need the host cursor
    int changes = relative_changes;
    map_pointer = true;
    update(); assert(!relative && !visible && relative_changes == changes);
    // This used to return early because relative mode was already off.
    map_pointer = false;
    update(); assert(visible && relative_changes == changes);
    map_pointer = true; update(); assert(!visible);
    freed = true; update(); assert(visible && !relative);
    // The quick menu reads the mouse's movement: relative there, its buttons still not the camera's (#1564)
    freed = false; map_pointer = false; quick_open = true; update(); assert(relative && !mouse_held);
    captured = true; update(); assert(!relative);
    captured = quick_open = false; map_pointer = true; update(); assert(!relative);
    freed = false; update(); assert(!visible);
    captured = true; update(); assert(visible);
    captured = false; win_focused = false; update(); assert(visible);
    win_focused = true; update(); assert(!visible);
    pointer_ui = map_pointer = false; update(); assert(relative && !visible);
    armor_set_test();
    g_settings.mouse_camera = false; update(); assert(!relative && visible);
    changes = visibility_changes; update(); assert(visibility_changes == changes);
    puts("PASS: camera/menu/map transitions, absolute map input, F2, focus, overlay and idle cursor visibility");

    // Pointer support must leave normal play bindings alone: F draws the bow,
    // right mouse raises the shield/locks on, and left mouse attacks.
    mouse_held=true;
    SDL_Event e={0};e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_RIGHT;
    input_handle_event(&e);assert(input_buttons_now()&(1ull<<BTN_ZL));
    assert(!(input_buttons_now()&(1ull<<BTN_ZR)));
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);
    e.type=SDL_EVENT_KEY_DOWN;e.key.scancode=SDL_SCANCODE_F;
    input_handle_event(&e);assert(input_buttons_now()&(1ull<<BTN_ZR));
    e.type=SDL_EVENT_KEY_UP;input_handle_event(&e);
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_LEFT;
    input_handle_event(&e);assert(input_buttons_now()&(1ull<<BTN_Y));
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);

    // Quick inventory replacement's selector open: left and right clicks are its A and B, kept from the bindings
    // (no attack, no shield) through their release, even when it closes in between; closed, they are bound again.
    input_replace_mouse(true);
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_LEFT;input_handle_event(&e);
    assert(input_replace_clicks()==1&&!(input_buttons_now()&(1ull<<BTN_Y)));
    e.button.button=SDL_BUTTON_RIGHT;input_handle_event(&e);
    assert(input_replace_clicks()==3&&!(input_buttons_now()&(1ull<<BTN_ZL)));
    input_replace_mouse(false);
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);
    e.button.button=SDL_BUTTON_LEFT;input_handle_event(&e);
    assert(input_replace_clicks()==0&&!(input_buttons_now()&((1ull<<BTN_Y)|(1ull<<BTN_ZL))));
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;input_handle_event(&e);
    assert(input_replace_clicks()==0&&(input_buttons_now()&(1ull<<BTN_Y)));
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);assert(!(input_buttons_now()&(1ull<<BTN_Y)));

    // Rebinding "Menu: sort / sensor" to a key must not hijack Attack in play (#608)
    int16_t saved_bind_y = g_bind_key[BIND_Y];
    g_bind_key[BIND_Y] = SDL_SCANCODE_Y;
    e.type=SDL_EVENT_KEY_DOWN;e.key.scancode=SDL_SCANCODE_Y;
    input_handle_event(&e);
    assert(!(input_buttons_now()&(1ull<<BTN_Y)));  // Y key does NOT attack in gameplay
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_LEFT;
    input_handle_event(&e);
    assert(input_buttons_now()&(1ull<<BTN_Y));     // mouse left still attacks
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);
    e.type=SDL_EVENT_KEY_UP;e.key.scancode=SDL_SCANCODE_Y;input_handle_event(&e);
    g_bind_key[BIND_Y] = saved_bind_y;

    // Scripted/console A/B/X/Y buttons must still reach the game in play
    script_buttons = (1ull << BTN_A) | (1ull << BTN_B) | (1ull << BTN_X) | (1ull << BTN_Y);
    assert((input_buttons_now() & script_buttons) == script_buttons);
    script_buttons = 0;

    puts("PASS: F bow, right-mouse shield/lock-on and left-mouse attack use ordinary bindings");

    mouse_held = false;
    strip_keys_test(), strip_binding_test(), strip_clicks_test();
    mouse_held = true;

    // Controller Walk scales both left-stick axes and returns to full speed on release (never cumulative).
    host_test = true;
    g_bind_pad[BIND_WALK] = SDL_GAMEPAD_BUTTON_MISC2;
    test_lx = 32767; test_ly = -32767;
    test_pad = 1u << SDL_GAMEPAD_BUTTON_MISC2;
    recompute_pad(); assert(pad_lx == 13107 && pad_ly == -13107);
    recompute_pad(); assert(pad_lx == 13107 && pad_ly == -13107);
    test_pad = 0; recompute_pad(); assert(pad_lx == 32767 && pad_ly == -32767);
    // Keyboard Walk retains its factory behavior.
    keys_down[SDL_SCANCODE_C] = keys_down[SDL_SCANCODE_W] = 1;
    recompute_keyboard(); assert(key_ly == 13107);
    keys_down[SDL_SCANCODE_C] = 0; recompute_keyboard(); assert(key_ly == 32767);
    input_reset();

    // Tilt combines devices: releasing the key while the controller button is held keeps the mouse clutch held.
    g_bind_pad[BIND_TILT] = SDL_GAMEPAD_BUTTON_MISC3;
    test_pad = 1u << SDL_GAMEPAD_BUTTON_MISC3;
    recompute_pad(); assert(tilt_held && motion_tilt);
    keys_down[SDL_SCANCODE_T] = 1; recompute_keyboard();
    test_pad = 0; recompute_pad(); assert(tilt_held && motion_tilt);
    keys_down[SDL_SCANCODE_T] = 0; recompute_keyboard(); assert(!tilt_held && !motion_tilt);
    test_pad = 1u << SDL_GAMEPAD_BUTTON_MISC3; recompute_pad();
    keys_down[SDL_SCANCODE_T] = 1; recompute_keyboard();
    keys_down[SDL_SCANCODE_T] = 0; recompute_keyboard(); assert(motion_tilt);
    captured = true; recompute_motion(); assert(!motion_tilt);
    captured = false; recompute_motion(); assert(motion_tilt);
    host_test = false; win_focused = false; recompute_pad(); assert(!motion_tilt && host_buttons == 0);
    win_focused = true; host_test = true;
    test_pad = 0; recompute_pad();
    // A controller Tilt hold also routes the mouse into motion and enables sensorless dual-stick tilt.
    test_pad = 1u << SDL_GAMEPAD_BUTTON_MISC3; recompute_pad();
    e = (SDL_Event){0}; e.type = SDL_EVENT_MOUSE_MOTION; e.motion.xrel = 5; e.motion.yrel = -3;
    input_handle_event(&e); assert(tilt_mouse_x == 5 && tilt_mouse_y == -3);
    e = (SDL_Event){0}; e.type = SDL_EVENT_MOUSE_WHEEL; e.wheel.y = 2;
    input_handle_event(&e); assert(tilt_mouse_yaw == 2);
    host_test = false; pad = (SDL_Gamepad *)(uintptr_t)1;
    assert(dualstick_on());
    sensor_pad = true; assert(!dualstick_on()); sensor_pad = false;
    pad = NULL; host_test = true; test_pad = 0; recompute_pad();
    assert(!dualstick_on());

    // Each gyro button feeds the same pitch/roll/yaw/reset state as the keyboard, only in the live context.
    g_settings.pc_gyro = true;
    for (int slot = BIND_GYRO_UP; slot <= BIND_GYRO_CENTER; slot++) {
        g_bind_pad[slot] = SDL_GAMEPAD_BUTTON_MISC4;
        test_pad = 1u << SDL_GAMEPAD_BUTTON_MISC4;
        gyro_active = false; recompute_pad();
        assert(!gyro_pitch && !gyro_roll && !gyro_yaw && !gyro_reset);
        gyro_active = true; recompute_keyboard();  // context change without a new pad event
        assert(gyro_pitch == (slot == BIND_GYRO_UP ? -1 : slot == BIND_GYRO_DOWN ? 1 : 0));
        assert(gyro_roll == (slot == BIND_GYRO_LEFT ? -1 : slot == BIND_GYRO_RIGHT ? 1 : 0));
        assert(gyro_yaw == (slot == BIND_GYRO_TURN_LEFT ? -1 : slot == BIND_GYRO_TURN_RIGHT ? 1 : 0));
        assert(gyro_reset == (slot == BIND_GYRO_CENTER));
        game_menu = true; recompute_motion(); assert(!gyro_pitch && !gyro_roll && !gyro_yaw && !gyro_reset);
        game_menu = false; title_menu = true; recompute_motion(); assert(!gyro_reset && !gyro_pitch && !gyro_roll && !gyro_yaw);
        title_menu = false; captured = true; recompute_motion(); assert(!gyro_reset && !gyro_pitch && !gyro_roll && !gyro_yaw);
        captured = false; win_focused = false; recompute_motion(); assert(!gyro_reset && !gyro_pitch && !gyro_roll && !gyro_yaw);
        win_focused = true;
        g_bind_pad[slot] = -1;
    }
    g_bind_pad[BIND_GYRO_UP] = SDL_GAMEPAD_BUTTON_MISC4;
    recompute_pad(); assert(gyro_pitch == -1);
    keys_down[SDL_SCANCODE_I] = 1; recompute_keyboard(); assert(gyro_pitch == -1);  // OR, not doubled
    keys_down[SDL_SCANCODE_I] = 0; recompute_keyboard(); assert(gyro_pitch == -1);
    keys_down[SDL_SCANCODE_K] = 1; recompute_keyboard(); assert(gyro_pitch == 0);  // opposite devices cancel
    keys_down[SDL_SCANCODE_K] = 0; test_pad = 0; recompute_pad(); assert(gyro_pitch == 0);
    puts("PASS: controller Walk/Tilt and all gyro bindings, mixed-device holds, menu/focus/context gates");

    // With the PC pointer in a menu, left (click) and right (back) belong to the pointer, but middle click stays the
    // right stick press: Rotate in the inventory (#346).
    pointer_ui=true;mouse_held=false;  // (the menu state update() gives: no relative mode, mouse free)
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_MIDDLE;
    input_handle_event(&e);assert(input_buttons_now()&(1ull<<BTN_RSTICK));
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);assert(!(input_buttons_now()&(1ull<<BTN_RSTICK)));
    // Released after its menu closed (mouse camera off: no relative mode to reset the buttons): never stuck in play.
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;input_handle_event(&e);assert(input_buttons_now()&(1ull<<BTN_RSTICK));
    pointer_ui=false;e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);
    assert(!(input_buttons_now()&(1ull<<BTN_RSTICK)));pointer_ui=true;
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_LEFT;
    input_handle_event(&e);assert(!(input_buttons_now()&(1ull<<BTN_Y)));
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);
    e.type=SDL_EVENT_MOUSE_BUTTON_DOWN;e.button.button=SDL_BUTTON_RIGHT;
    input_handle_event(&e);assert(!(input_buttons_now()&(1ull<<BTN_ZL)));
    e.type=SDL_EVENT_MOUSE_BUTTON_UP;input_handle_event(&e);
    // A left-button drag in Rotate mode turns Link through the right stick, even with the mouse camera off.
    int32_t sx,sy;g_settings.mouse_sens=g_settings.mouse_sens_y=1;  // (the defaults: unset in this synthetic Settings)
    input_pc_rotate_motion(40,0);mouse_stick(&sx,&sy);assert(sx==0&&sy==0);  // no drag: discarded
    rotate_drag=true;now+=16000000;
    input_pc_rotate_motion(40,0);mouse_stick(&sx,&sy);assert(sx>0&&sy==0);
    now+=16000000;input_pc_rotate_motion(-40,0);mouse_stick(&sx,&sy);assert(sx<0);
    rotate_drag=false;now+=16000000;mouse_stick(&sx,&sy);assert(sx==0&&sy==0);
    puts("PASS: pointer menus keep middle click bound; Rotate-mode drag turns Link through the right stick");

    // PrintScreen captures a screenshot and does not get swallowed by normal button actions
    int shots_before = photo_takes;
    e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_PRINTSCREEN; e.key.repeat = false;
    input_handle_event(&e);
    assert(photo_takes == shots_before + 1);
    e.key.repeat = true;
    input_handle_event(&e);
    assert(photo_takes == shots_before + 1);  // key repeat ignored
    e.type = SDL_EVENT_KEY_UP;
    input_handle_event(&e);
    assert(photo_takes == shots_before + 1);
    puts("PASS: PrintScreen triggers screenshot capture");

    // Mouse bow aiming: releasing right-click cancels bow while ZR is still held, then settles without holding bare B (Sprint)
    {
        PcBow bow = {0};
        uint64_t t = 1000000000ull;
        pc_bow_aim(&bow, true, t);
        assert(pc_bow_buttons(&bow, t) == (1ull << 9));  // ZR held
        pc_bow_aim(&bow, false, t + 50000000ull);
        assert(pc_bow_buttons(&bow, t + 50000000ull) == ((1ull << 9) | (1ull << 1)));  // ZR + B cancel
        // After 120ms cancel window, enters settle: must NOT emit bare B (1ull << 1)
        assert(pc_bow_buttons(&bow, t + 180000000ull) == 0);
        assert(pc_bow_buttons(&bow, t + 260000000ull) == 0);
        puts("PASS: pc_bow settle does not emit bare B (Sprint)");
    }

    // Horseback keyboard steering + braking (#290, #1154)
    {
        g_site.horse_cam_lr = 0;
        horse_cam_ns = 0;
        int32_t lx = 32767, ly = 32767;
        horse_keyboard_stick(&lx, &ly);
        assert(lx == 32767 && ly == 32767);
        lx = -32767; ly = -32767;
        horse_keyboard_stick(&lx, &ly);
        assert(lx == -32767 && ly == -32767);

        g_site.horse_cam_lr = 0x70001234ull;
        horse_cam_ns = now;
        lx = 32767; ly = 32767;   // W + D
        horse_keyboard_stick(&lx, &ly);
        assert(lx == 32767 && ly == 0);
        lx = -32767; ly = -32767; // S + A
        horse_keyboard_stick(&lx, &ly);
        assert(lx == -13106 && ly == -32767);
        lx = 32767; ly = -32767;  // S + D
        horse_keyboard_stick(&lx, &ly);
        assert(lx == 13106 && ly == -32767);
        lx = 0; ly = -32767;      // S alone
        horse_keyboard_stick(&lx, &ly);
        assert(lx == 0 && ly == -32767);

        g_site.horse_cam_lr = 0;
        horse_cam_ns = 0;
        puts("PASS: horse keyboard stick allows braking (S) while steering (A/D)");
    }

    // Right stick 90-degree rotation helper (#1394)
    {
        int32_t rx, ry;
        rx = 0; ry = 32767; input_rotate_stick(&rx, &ry, RSTICK_ROT_0); assert(rx == 0 && ry == 32767);
        rx = 0; ry = 32767; input_rotate_stick(&rx, &ry, RSTICK_ROT_90); assert(rx == 32767 && ry == 0);
        rx = 0; ry = 32767; input_rotate_stick(&rx, &ry, RSTICK_ROT_180); assert(rx == 0 && ry == -32767);
        rx = 0; ry = 32767; input_rotate_stick(&rx, &ry, RSTICK_ROT_270); assert(rx == -32767 && ry == 0);
        rx = -32768; ry = 0; input_rotate_stick(&rx, &ry, RSTICK_ROT_90); assert(rx == 0 && ry == 32767);
        rx = 0; ry = -32768; input_rotate_stick(&rx, &ry, RSTICK_ROT_270); assert(rx == 32767 && ry == 0);
        puts("PASS: input_rotate_stick rotates right stick in 90-degree steps and clamps -32768");
    }

    // Controller and mouse (Disable keyboard in play until 0.7.3) ignores gameplay keys while leaving controller-only play intact (#1491)
    {
        bool prev_host_test = host_test, prev_focus = win_focused;
        host_test = false; win_focused = true;
        memset(keys_down, 0, sizeof keys_down);
        g_settings.input_source = INPUT_SOURCE_AUTO;
        e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_W;
        input_handle_event(&e);
        assert(key_ly > 0);
        g_settings.input_source = INPUT_SOURCE_PAD_MOUSE;
        recompute_keyboard();
        assert(key_buttons == 0 && key_lx == 0 && key_ly == 0);
        e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_SPACE;
        input_handle_event(&e);
        assert(key_buttons == 0 && key_ly == 0 && !(input_buttons_now() & (1ull << BTN_X)));
        e.type = SDL_EVENT_KEY_UP; e.key.scancode = SDL_SCANCODE_SPACE; input_handle_event(&e);
        e.type = SDL_EVENT_KEY_UP; e.key.scancode = SDL_SCANCODE_W; input_handle_event(&e);
        g_settings.input_source = INPUT_SOURCE_AUTO;
        e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_SPACE;
        input_handle_event(&e);
        assert(input_buttons_now() & (1ull << BTN_X));
        e.type = SDL_EVENT_KEY_UP; e.key.scancode = SDL_SCANCODE_SPACE; input_handle_event(&e);
        host_test = prev_host_test; win_focused = prev_focus;
        puts("PASS: Controller and mouse ignores gameplay keyboard inputs and restores cleanly");
    }

    // The aiming cameras leave a resting stick's noise to the gyroscope (#1712), and only that: small tilts of the stick
    // still turn them (#1772: a 28 % tilt did nothing)
    {
        float prev = g_settings.stick_deadzone[1];
        g_settings.stick_deadzone[1] = 0;
        assert(stick_rest(0.02f) && stick_rest(0.05f));
        assert(!stick_rest(0.10f) && !stick_rest(0.15f) && !stick_rest(0.20f) && !stick_rest(0.25f));
        g_settings.stick_deadzone[1] = 0.05f;
        assert(stick_rest(0.06f) && !stick_rest(0.10f) && !stick_rest(0.15f));
        g_settings.stick_deadzone[1] = 0.10f;  // (the default: a resting stick reads 0 already)
        assert(!stick_rest(0.11f) && !stick_rest(0.15f));
        g_settings.stick_deadzone[1] = prev;
        puts("PASS: a resting stick's noise, not a small tilt, leaves the aiming cameras to the gyroscope");
    }

    // The quick menu with the PC pointer on: a click bound to a prompt on screen is that button, any other is dropped (#1839)
    {
        bool prev_host_test = host_test, prev_focus = win_focused, prev_ui = pointer_ui;
        int16_t prev_x = g_bind_key[BIND_X];
        host_test = false; win_focused = true; pointer_ui = quick_open = true;
        const uint64_t y = 1ull << BTN_Y, x = 1ull << BTN_X, all = (1ull << BIND_PAD_COUNT) - 1;
        SDL_Event m = {0};
#define CLICK(b, down) (m.type = (down) ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP, m.button.button = (b), \
                        input_handle_event(&m), input_buttons_now() & all)
        assert(g_bind_key[BIND_Y] == BIND_MOUSE + SDL_BUTTON_LEFT);
        sort_shown = false; quick_dropped = 0;  // (no Sort on screen: dropped, as ever)
        assert(!CLICK(SDL_BUTTON_LEFT, true) && !CLICK(SDL_BUTTON_LEFT, false) && quick_dropped == 2);
        sort_shown = true; quick_dropped = 0;
        assert(CLICK(SDL_BUTTON_LEFT, true) == y && !CLICK(SDL_BUTTON_LEFT, false) && !quick_dropped);
        assert(!CLICK(SDL_BUTTON_RIGHT, true) && !CLICK(SDL_BUTTON_RIGHT, false) && quick_dropped == 2);  // (ZL: no prompt)
        assert(CLICK(SDL_BUTTON_LEFT, true) == y);  // (held as the menu closes: its release still counts)
        quick_open = sort_shown = false;
        assert(!CLICK(SDL_BUTTON_LEFT, false));
        quick_open = sort_shown = true;             // (the window loses the focus: let go)
        assert(CLICK(SDL_BUTTON_LEFT, true) == y);
        window_focus(false); window_focus(true);
        assert(!(input_buttons_now() & all) && !CLICK(SDL_BUTTON_LEFT, false));
        g_bind_key[BIND_Y] = SDL_SCANCODE_T; quick_dropped = 0;  // (Sort on another key: the click isn't its)
        assert(!CLICK(SDL_BUTTON_LEFT, true) && !CLICK(SDL_BUTTON_LEFT, false) && quick_dropped == 2);
        g_bind_key[BIND_X] = BIND_MOUSE + SDL_BUTTON_LEFT;       // (Drop on it: only while Drop can be used)
        drop_shown = 1;
        assert(!CLICK(SDL_BUTTON_LEFT, true) && !CLICK(SDL_BUTTON_LEFT, false));
        drop_shown = 2;
        assert(CLICK(SDL_BUTTON_LEFT, true) == x && !CLICK(SDL_BUTTON_LEFT, false));
        g_settings.input_source = INPUT_SOURCE_PAD_MOUSE;
        assert(!CLICK(SDL_BUTTON_LEFT, true) && !CLICK(SDL_BUTTON_LEFT, false));
        g_settings.input_source = INPUT_SOURCE_AUTO;
#undef CLICK
        g_bind_key[BIND_Y] = BIND_MOUSE + SDL_BUTTON_LEFT; g_bind_key[BIND_X] = prev_x;
        drop_shown = 0; quick_open = sort_shown = false; pointer_ui = prev_ui;
        host_test = prev_host_test; win_focused = prev_focus;
        puts("PASS: a click bound to a quick menu prompt on screen is its button, and any other is dropped");
    }

    // Controls > Input source: Controller blocks keyboard, mouse camera/capture, mouse clicks, Esc, pc_bow & locks prompts
    {
        bool prev_host_test = host_test, prev_focus = win_focused;
        bool prev_cam = g_settings.mouse_camera, prev_bow = g_settings.pc_bow;
        bool prev_ui = pointer_ui, prev_cap = captured, prev_freed = freed;
        int prev_src = g_settings.input_source;
        host_test = false; win_focused = true;
        pointer_ui = captured = freed = false;
        g_settings.mouse_camera = true; g_settings.pc_bow = true;
        g_settings.input_source = INPUT_SOURCE_AUTO;
        assert(mouse_capture_wanted(true));
        input_mouse_update((SDL_Window *)1);
        assert(relative && mouse_held);
        g_settings.input_source = INPUT_SOURCE_CONTROLLER;
        assert(!mouse_capture_wanted(true));
        input_mouse_update((SDL_Window *)1);
        assert(!relative && !mouse_held);
        assert(input_last_device() == DEVICE_PAD);
        memset(keys_down, 0, sizeof keys_down);
        memset(mouse_down, 0, sizeof mouse_down);
        // Gameplay key press ignored
        SDL_Event ev = {0};
        ev.type = SDL_EVENT_KEY_DOWN; ev.key.scancode = SDL_SCANCODE_W;
        input_handle_event(&ev);
        assert(key_ly == 0 && key_buttons == 0);
        // Mouse motion & mouse buttons & pc_bow & Esc all ignored
        ev.type = SDL_EVENT_MOUSE_MOTION; ev.motion.xrel = 40; ev.motion.yrel = -20;
        input_handle_event(&ev);
        int32_t mx = 1, my = 1;
        mouse_stick(&mx, &my);
        assert(mx == 0 && my == 0 && cam_dx_milli == 0 && cam_dy_milli == 0 && cam_pace.n == 0);
        ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN; ev.button.button = SDL_BUTTON_RIGHT;
        input_handle_event(&ev);
        assert(!pc_bow_wanted && pc_bow_sample() == 0);
        ev.button.button = SDL_BUTTON_LEFT;
        input_handle_event(&ev);
        assert(!mouse_down[SDL_BUTTON_LEFT] && key_buttons == 0);
        input_pc_escape(true);
        assert(escape_buttons == 0);
        // Controller and mouse: the mouse still turns the camera, the keyboard does nothing
        g_settings.input_source = INPUT_SOURCE_PAD_MOUSE;
        input_mouse_update((SDL_Window *)1);
        input_handle_event(&ev);
        assert(relative && mouse_held && key_ly == 0);
        ev.type = SDL_EVENT_KEY_UP;
        input_handle_event(&ev);
        // Switching to Keyboard/Mouse locks automatic icons to keyboard and restores mouse capture
        g_settings.input_source = INPUT_SOURCE_KBM;
        assert(mouse_capture_wanted(true));
        input_mouse_update((SDL_Window *)1);
        assert(relative && mouse_held);
        assert(input_last_device() == DEVICE_KEYBOARD);
        ev.type = SDL_EVENT_KEY_UP; ev.key.scancode = SDL_SCANCODE_W;
        input_handle_event(&ev);
        ev.type = SDL_EVENT_KEY_DOWN; ev.key.scancode = SDL_SCANCODE_SPACE;
        input_handle_event(&ev);
        assert(input_buttons_now() & (1ull << BTN_X));
        ev.type = SDL_EVENT_KEY_UP; ev.key.scancode = SDL_SCANCODE_SPACE;
        input_handle_event(&ev);
        g_settings.input_source = prev_src;
        g_settings.mouse_camera = prev_cam; g_settings.pc_bow = prev_bow;
        pointer_ui = prev_ui; captured = prev_cap; freed = prev_freed;
        host_test = prev_host_test; win_focused = prev_focus;
        input_mouse_update((SDL_Window *)1);
        puts("PASS: input_source isolates Controller and Keyboard/Mouse modes cleanly");
    }
}

uint64_t quick_replace_buttons(uint64_t b) { return b; }
void tilinkbeats_input(uint64_t *b, int32_t *rx, int32_t *ry, bool p, uint64_t r, uint64_t l, uint64_t rt) { (void)b, (void)rx, (void)ry, (void)p, (void)r, (void)l, (void)rt; }
bool tilinkbeats_wheel(float notches) { (void)notches; return false; }
bool tilinkbeats_key(int key) { (void)key; return false; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
