// A capture starts while the game's confirm input is held. Its release must reach input.c, or confirm is still
// held when the capture ends and the game's Options screen immediately starts another capture (#175).
#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>

#include "game_sites.h"
#include "input_bind.h"
enum { SENSOR_PAD = 7, STEAM_PAD = 8 };
bool input_pad_id_sensor_only(SDL_JoystickID id) { return id == SENSOR_PAD; }  // (runtime/hle/input.c)
bool input_toggle_sprint_action(bool held) { return held; }  // (runtime/hle/input.c)

GameSites g_site;  // (no game: the HUD prompt check finds no screens)
static uint64_t now;
Uint64 SDL_GetTicks(void) { return now; }
int input_pad_family(void) { return 1; }
bool settings_steam_deck(void) { return false; }
bool framepace_dialogue_ui(void) { return false; }
bool input_cam_live(void) { return false; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

// Model the held state on the other side of the same event routing as the window loop. No window or controller.
static bool held;
static void release_to_game(SDL_Event e) {
    assert(!bind_capture_event(&e));
    held = false;
}

static void waiting(void) {
    int dev, slot, ms;
    assert(bind_capture_active(&dev, &slot, &ms));
}

static void ended(int expected) {
    int dev, slot, other, serial, ms;
    assert(!bind_capture_active(&dev, &slot, &ms));
    assert(bind_last_result(&dev, &slot, &other, &serial) == expected);
    assert(!held);
}

int main(void) {
    SDL_Event e = {0};
    held = true;
    bind_capture_begin(BIND_DEV_KEY, BIND_RIGHT);
    e.type = SDL_EVENT_KEY_UP; e.key.scancode = SDL_SCANCODE_E;
    release_to_game(e); waiting();  // releasing confirm must not assign a binding
    e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_B;
    assert(bind_capture_event(&e));
    assert(g_bind_key[BIND_RIGHT] == SDL_SCANCODE_B);
    ended(1);

    held = true;
    bind_capture_begin(BIND_DEV_KEY, BIND_RIGHT);
    e = (SDL_Event){0}; e.type = SDL_EVENT_MOUSE_BUTTON_UP; e.button.button = SDL_BUTTON_LEFT;
    release_to_game(e); waiting();
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN; e.button.button = SDL_BUTTON_X1;
    assert(bind_capture_event(&e));
    assert(g_bind_key[BIND_RIGHT] == BIND_MOUSE + SDL_BUTTON_X1);
    ended(1);

    held = true;
    bind_capture_begin(BIND_DEV_PAD, BIND_RIGHT);
    e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_BUTTON_UP; e.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
    release_to_game(e); waiting();
    e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN; e.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
    assert(bind_capture_event(&e)); ended(2);  // B already uses the south button: swap

    const int devices[] = {BIND_DEV_KEY, BIND_DEV_PAD};
    for (unsigned i = 0; i < sizeof devices / sizeof *devices; i++) {
        int dev = devices[i];
        for (int axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER; axis <= SDL_GAMEPAD_AXIS_RIGHT_TRIGGER; axis++) {
            held = true;
            bind_capture_begin(dev, BIND_A);
            e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
            e.gaxis.axis = axis; e.gaxis.value = 0;
            release_to_game(e); waiting();
            e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_ESCAPE;
            assert(bind_capture_event(&e)); ended(3);
        }
    }

    held = true;
    bind_capture_begin(BIND_DEV_KEY, BIND_A);
    e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_UP; e.key.scancode = SDL_SCANCODE_E;
    release_to_game(e); now += BIND_CAPTURE_MS;
    ended(4);  // idle timeout also leaves confirm released

    // A new binding still needs a press, and sticks must not navigate the remapping UI during capture.
    bind_capture_begin(BIND_DEV_PAD, BIND_A);
    e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFTX; e.gaxis.value = 20000;
    assert(bind_capture_event(&e)); waiting();
    // A DualSense behind Steam Input gives only motion. Its R2 reaches the game as Steam's left trigger.
    e.gaxis.which = SENSOR_PAD;
    e.gaxis.axis = SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    assert(bind_capture_event(&e)); waiting();
    e.gaxis.which = STEAM_PAD;
    e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
    assert(bind_capture_event(&e));
    assert(g_bind_pad[BIND_A] == PADB_LTRIGGER);
    ended(2);  // ZL already uses the left trigger
    // Optional gyro bindings may overlap normal keys and each other without mutating existing bindings.
    bind_reset(BIND_DEV_KEY);
    int camera_up=g_bind_key[BIND_RS_UP];
    bind_capture_begin(BIND_DEV_KEY,BIND_GYRO_DOWN);
    e=(SDL_Event){0};e.type=SDL_EVENT_KEY_DOWN;e.key.scancode=SDL_SCANCODE_I;
    assert(bind_capture_event(&e));assert(g_bind_key[BIND_GYRO_DOWN]==SDL_SCANCODE_I);
    assert(g_bind_key[BIND_GYRO_UP]==SDL_SCANCODE_I&&g_bind_key[BIND_RS_UP]==camera_up);
    bind_capture_begin(BIND_DEV_KEY,BIND_GYRO_CENTER);
    e.key.scancode=SDL_SCANCODE_H;assert(bind_capture_event(&e));
    assert(g_bind_key[BIND_GYRO_CENTER]==SDL_SCANCODE_H&&g_bind_key[BIND_RS_UP]==camera_up);

    // Console defaults to the key left of 1, can be rebound, and frees its old key for other bindings once moved
    // (#1020). Bound to F12, the key left of 1 is no longer the console's (#1402: it opened it as well).
    assert(g_bind_key[BIND_CONSOLE] == SDL_SCANCODE_GRAVE && !bind_pad_slot(BIND_CONSOLE));
    bind_capture_begin(BIND_DEV_KEY, BIND_CONSOLE);
    e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_F12;
    assert(bind_capture_event(&e));
    assert(g_bind_key[BIND_CONSOLE] == SDL_SCANCODE_F12);
    bind_capture_begin(BIND_DEV_KEY, BIND_WALK);
    e.key.scancode = SDL_SCANCODE_GRAVE;
    assert(bind_capture_event(&e));
    assert(g_bind_key[BIND_WALK] == SDL_SCANCODE_GRAVE);
    bind_reset(BIND_DEV_KEY);

    // A sub-tab row takes its button from the main tab rows, main or second, and gives it back the same way; nothing
    // else loses one, and the actions of L in play keep theirs (D1658)
    bind_reset(BIND_DEV_PAD);
    const int lb = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, y = g_bind_pad[BIND_Y], rune = act_bound(BIND_DEV_PAD, 33, false);
    int d, s, other, serial;
    assert(g_bind_pad[BIND_L] == lb && rune == lb);
    e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    bind_capture_begin(BIND_DEV_PAD, BIND_MENU_SUBTAB_PREV);
    e.gbutton.button = (Uint8)y;
    assert(bind_capture_event(&e)); ended(1);
    assert(g_bind_pad[BIND_Y] == y);  // (Menu: sort keeps its button)
    bind_capture_begin(BIND_DEV_PAD, BIND_MENU_SUBTAB_PREV);
    e.gbutton.button = (Uint8)lb;
    assert(bind_capture_event(&e));
    assert(bind_last_result(&d, &s, &other, &serial) == 8 && s == BIND_MENU_SUBTAB_PREV && other == BIND_L);
    assert(g_bind_pad[BIND_MENU_SUBTAB_PREV] == lb && g_bind_pad[BIND_L] == -1 && g_bind_pad[BIND_Y] == y);
    assert(act_bound(BIND_DEV_PAD, 33, false) == rune && bind_actions_follow());
    bind_actions_follow_now();
    assert(act_bound(BIND_DEV_PAD, 33, false) == rune);
    bind_capture_begin(BIND_DEV_PAD, BIND_L);
    assert(bind_capture_event(&e)); ended(8);
    assert(g_bind_pad[BIND_L] == lb && g_bind_pad[BIND_MENU_SUBTAB_PREV] == -1);
    bind_capture_begin_alt(BIND_DEV_PAD, BIND_MENU_SUBTAB_NEXT, true);  // (the second button does it too)
    e.gbutton.button = SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    assert(bind_capture_event(&e)); ended(8);
    assert(g_bind_pad2[BIND_MENU_SUBTAB_NEXT] == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER && g_bind_pad[BIND_R] == -1);
    bind_reset(BIND_DEV_KEY);
    bind_capture_begin(BIND_DEV_KEY, BIND_MENU_SUBTAB_PREV);
    e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_Q;
    assert(bind_capture_event(&e)); ended(8);
    assert(g_bind_key[BIND_MENU_SUBTAB_PREV] == SDL_SCANCODE_Q && g_bind_key[BIND_L] == 0 && bind_actions_follow());
    bind_reset(BIND_DEV_KEY);
    bind_reset(BIND_DEV_PAD);

    puts("binding capture: confirm releases, assignments, cancellation and timeout passed");
    return 0;
}
