// Per-action bindings (runtime/hle/bindings.c, docs/ACTIONS.md): which host input drives each of the game's actions,
// the answers to the game's hold / pressed queries, the menus falling back to the Switch layer, two actions on one key,
// the capture and savagewind.ini. No window, controller or game files: a made-up mask table stands in for the game's.
#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "game_sites.h"
#include "input_bind.h"
#include "settings.h"
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }  // (runtime/hle/input.c)
bool input_toggle_sprint_action(bool held) { return held; }  // (runtime/hle/input.c)
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

GameSites g_site;  // (no game: the HUD prompt check finds no screens)

static uint64_t now;
Uint64 SDL_GetTicks(void) { return now; }
Uint64 SDL_GetTicksNS(void) { return now * 1000000ull; }
int input_pad_family(void) { return 0; }
bool settings_steam_deck(void) { return false; }

// The game's 1.9.0 table (main): Jump reads X, Attack Y, Shield bash A, Lower shield B (the pad mask bits are sead's)
static uint32_t masks[ACT_COUNT];
static int key_down[BIND_MOUSE_LAST + 1];
static int held(int sc) { return sc > 0 && sc <= BIND_MOUSE_LAST && key_down[sc]; }

static const int JUMP = 2, ATTACK = 3, SHIELD_BASH = 5, LOWER_SHIELD = 9;

static void host(uint64_t key_buttons, uint64_t pad_buttons, uint32_t pad_host) {
    act_publish(act_scan_keys(key_buttons, held), act_scan_pad(pad_buttons, pad_host));
}
static void poll_actions(bool live) { act_poll(live, 0, GUARD_ACTION_ON, GUARD_ACTION_ON); }
static int hold(int id) { return rt_act_query(0, 0, (uint64_t)id, 0x1234, (uint64_t)(uintptr_t)masks); }
static int trig(int id) { return rt_act_query(1, 0, (uint64_t)id, 0x1234, (uint64_t)(uintptr_t)masks); }

static void defaults_are_untouched(void) {
    act_masks(NULL);
    for (int id = 0; id < ACT_COUNT; id++) {
        int b = act_switch_button(id);
        assert(b >= 0 && act_is_default(id));
        assert(g_act_key[id] == g_bind_key[b] && g_act_pad[id] == g_bind_pad[b]);
        key_down[g_act_key[id]] = 1;
        assert(!(act_scan_keys(0, held) >> id & 1));
        key_down[g_act_key[id]] = 0;
        assert(!(act_scan_pad(0, 1u << g_act_pad[id]) >> id & 1));
    }
    act_masks(masks);
    host(1ull << BIND_X, 1ull << BIND_X, 1u << SDL_GAMEPAD_BUTTON_NORTH);
    poll_actions(true);
    for (int id = 0; id < ACT_COUNT; id++) assert(hold(id) == -1 && trig(id) == -1);
    host(0, 0, 0);
    assert(rt_act_query(0, 0, 41, 0, 0) == -1 && rt_act_query(1, 0, 4000000000ull, 0, 0) == -1);
}

static void a_bound_action_follows_its_key(void) {
    act_set(BIND_DEV_KEY, JUMP, SDL_SCANCODE_G);
    assert(!act_is_default(JUMP) && act_is_default(ATTACK));
    poll_actions(true);
    assert(hold(JUMP) == 0 && trig(JUMP) == 0);
    assert(hold(ATTACK) == -1);  // factory-default actions leave the game in control
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 1 && trig(JUMP) == 1);
    poll_actions(true);  // still down; the press was read
    assert(hold(JUMP) == 1 && trig(JUMP) == 0);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0 && trig(JUMP) == 0);
    // the Switch layer's key for the same button no longer reaches the action: Space is X, but Jump left X
    host(1ull << BIND_X, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0);
}

static void a_press_is_not_lost_when_nobody_asked(void) {
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);   // pressed here, but the game does not ask before the next poll
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    poll_actions(true);
    assert(trig(JUMP) == 1);  // still delivered once
    poll_actions(true);
    assert(trig(JUMP) == 0);
}

// ...but not kept for long: while a message is up the game asks about no player action, and the press that closed it
// must not jump once the player is asked again
static void a_press_nobody_asked_about_expires(void) {
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    for (int i = 0; i < 10; i++) now += 50, poll_actions(true);  // 500 ms of polls nobody read
    assert(trig(JUMP) == 0);
}

// A conversation answers like the HUD prompt: with Jump on Interact's button, the press that picks an answer doesn't
// jump. Lines only spoken over play (the camera still turns) leave the button to Jump.
static bool dialogue_up, cam_live;
bool framepace_dialogue_ui(void) { return dialogue_up; }
bool input_cam_live(void) { return cam_live; }
static void a_conversation_answer_does_not_jump(void) {
    act_reset();
    int a = g_act_pad[0];  // (Interact's controller button)
    act_set(BIND_DEV_PAD, JUMP, a);
    dialogue_up = true;
    host(0, 0, 0), poll_actions(true);
    host(0, 0, 1u << a), now += 16, poll_actions(true);
    assert(hold(JUMP) == 0 && trig(JUMP) == 0);
    host(0, 0, 0), now += 16, poll_actions(true);
    dialogue_up = false, now += 300, poll_actions(true);  // closed, and the prompt's moment is over
    host(0, 0, 1u << a), now += 16, poll_actions(true);
    assert(trig(JUMP) == 1);
    host(0, 0, 0), now += 16, poll_actions(true);
    dialogue_up = cam_live = true, poll_actions(true);
    host(0, 0, 1u << a), now += 16, poll_actions(true);
    assert(trig(JUMP) == 1);
    dialogue_up = cam_live = false;
    host(0, 0, 0), act_reset(), poll_actions(true);
}

static void menus_use_the_switch_layer(void) {
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(false);
    assert(hold(JUMP) == -1 && trig(JUMP) == -1);
    poll_actions(true);  // held through the menu closing: held, not newly pressed
    assert(hold(JUMP) == 1 && trig(JUMP) == 0);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    poll_actions(true);
}

static void two_actions_share_a_key(void) {
    act_set(BIND_DEV_KEY, ATTACK, SDL_SCANCODE_G);
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 1 && hold(ATTACK) == 1 && trig(JUMP) == 1 && trig(ATTACK) == 1);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0 && hold(ATTACK) == 0);
    act_set(BIND_DEV_KEY, ATTACK, ACT_FOLLOW);
    assert(act_is_default(ATTACK));
}

static void the_default_side_keeps_its_factory_binding(void) {
    // Jump has a key of its own; its controller side is left at the default, which is the Switch button X
    assert(g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_NORTH);
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_NORTH);
    poll_actions(true);
    assert(hold(JUMP) == 1);
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_WEST);  // Attack's default
    poll_actions(true);
    assert(hold(JUMP) == 0);
    // ... or a controller button of its own
    act_set(BIND_DEV_PAD, JUMP, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    host(0, 1ull << BIND_X, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0);  // X no longer jumps
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    poll_actions(true);
    assert(hold(JUMP) == 1);
    // ... or none
    act_set(BIND_DEV_PAD, JUMP, ACT_NONE);
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    poll_actions(true);
    assert(hold(JUMP) == 0);
    act_set(BIND_DEV_PAD, JUMP, ACT_FOLLOW);
    assert(!act_is_default(JUMP));  // the changed key still keeps both host sides active
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_NORTH);
    poll_actions(true);
    assert(hold(JUMP) == 1);
    act_set(BIND_DEV_KEY, JUMP, ACT_FOLLOW);
    assert(act_is_default(JUMP));
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == -1 && trig(JUMP) == -1);
}

static void a_pad_only_override_uses_both_host_sides(void) {
    act_set(BIND_DEV_PAD, JUMP, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    host(1ull << BIND_X, 1ull << BIND_X, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0);  // custom on one device means raw Switch state is ignored on both
    key_down[SDL_SCANCODE_SPACE] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 1 && trig(JUMP) == 1);  // unchanged keyboard side uses its factory host key
    key_down[SDL_SCANCODE_SPACE] = 0;
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    poll_actions(true);
    assert(hold(JUMP) == 1);
    bind_reset_slot(BIND_ACTION + JUMP);
    assert(hold(JUMP) == -1 && trig(JUMP) == -1);
    act_set(BIND_DEV_PAD, JUMP, ACT_NONE);
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0);
    act_reset();
    poll_actions(true);
    assert(hold(JUMP) == -1 && trig(JUMP) == -1);
    assert(bind_settings_load("act_key_2", "G"));
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 1 && trig(JUMP) == 1);
    key_down[SDL_SCANCODE_G] = 0;
    act_reset();
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == -1 && trig(JUMP) == -1);
}

static void the_switch_button_comes_from_the_game_table(void) {
    assert(act_switch_button(JUMP) == BIND_X && act_switch_button(ATTACK) == BIND_Y);
    assert(act_switch_button(SHIELD_BASH) == BIND_A && act_switch_button(LOWER_SHIELD) == BIND_B);
    assert(act_switch_button(ACT_COUNT) == -1 && act_switch_button(-1) == -1);
}

static void capture_and_settings(void) {
    SDL_Event e = {0};
    act_reset();
    bind_capture_begin(BIND_DEV_KEY, BIND_ACTION + JUMP);
    int dev, slot, ms;
    assert(bind_capture_active(&dev, &slot, &ms) && dev == BIND_DEV_KEY && slot == BIND_ACTION + JUMP);
    e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_E;  // E is the Switch layer's A key: nothing swaps
    assert(bind_capture_event(&e));
    assert(g_act_key[JUMP] == SDL_SCANCODE_E && g_bind_key[BIND_A] == SDL_SCANCODE_E);
    int other, serial;
    assert(bind_last_result(&dev, &slot, &other, &serial) == 1 && slot == BIND_ACTION + JUMP && other == -1);
    assert(!strcmp(act_name(JUMP), "Jump") && !strcmp(bind_input_name(BIND_ACTION + JUMP), "Jump"));
    assert(act_name(ATTACK + 20) == NULL && !strcmp(bind_input_name(BIND_ACTION + 7), "Action"));
    assert(act_hidden(7) && act_hidden(29) && !act_hidden(JUMP) && !act_hidden(13) && !act_hidden(40));
    for (int i = 0; i < ACT_COUNT; i++) assert(act_hidden(i) || act_name(i));  // every action on the page has a name
    // a second action on the same key
    bind_capture_begin(BIND_DEV_KEY, BIND_ACTION + ATTACK);
    assert(bind_capture_event(&e) && g_act_key[ATTACK] == SDL_SCANCODE_E && g_act_key[JUMP] == SDL_SCANCODE_E);
    // a controller button, and a mouse button
    bind_capture_begin(BIND_DEV_PAD, BIND_ACTION + SHIELD_BASH);
    e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN; e.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
    assert(bind_capture_event(&e) && g_act_pad[SHIELD_BASH] == SDL_GAMEPAD_BUTTON_SOUTH);
    bind_capture_begin(BIND_DEV_KEY, BIND_ACTION + LOWER_SHIELD);
    e = (SDL_Event){0}; e.type = SDL_EVENT_MOUSE_BUTTON_DOWN; e.button.button = SDL_BUTTON_X1;
    assert(bind_capture_event(&e) && g_act_key[LOWER_SHIELD] == BIND_MOUSE + SDL_BUTTON_X1);
    // Escape cancels and keeps the old one
    bind_capture_begin(BIND_DEV_KEY, BIND_ACTION + LOWER_SHIELD);
    e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_ESCAPE;
    assert(bind_capture_event(&e) && g_act_key[LOWER_SHIELD] == BIND_MOUSE + SDL_BUTTON_X1);
    // BIND_DEV_ANY (the in-game Options page): a key binds the keyboard side, a controller button the other side
    bind_capture_begin(BIND_DEV_ANY, BIND_ACTION + 12);
    e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_G;
    assert(bind_capture_event(&e) && g_act_key[12] == SDL_SCANCODE_G && g_act_pad[12] == SDL_GAMEPAD_BUTTON_SOUTH);
    bind_capture_begin(BIND_DEV_ANY, BIND_ACTION + 12);
    e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN; e.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
    assert(bind_capture_event(&e) && g_act_pad[12] == SDL_GAMEPAD_BUTTON_EAST && g_act_key[12] == SDL_SCANCODE_G);
    bind_reset_slot(BIND_ACTION + 12);  // one row back to its default, both sides
    assert(g_act_key[12] == SDL_SCANCODE_LSHIFT && g_act_pad[12] == SDL_GAMEPAD_BUTTON_SOUTH);
    // a keyboard-only stick direction ignores a controller button but takes a key
    bind_capture_begin(BIND_DEV_ANY, BIND_LS_UP);
    e = (SDL_Event){0}; e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN; e.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
    int16_t walk = g_bind_key[BIND_LS_UP];
    assert(bind_capture_event(&e) && g_bind_key[BIND_LS_UP] == walk);
    e = (SDL_Event){0}; e.type = SDL_EVENT_KEY_DOWN; e.key.scancode = SDL_SCANCODE_H;
    assert(bind_capture_event(&e) && g_bind_key[BIND_LS_UP] == SDL_SCANCODE_H);
    bind_reset_slot(BIND_LS_UP);
    assert(g_bind_key[BIND_LS_UP] == walk);
    act_set(BIND_DEV_PAD, ATTACK, ACT_NONE);

    // savagewind.ini: only what differs, and back
    FILE *f = tmpfile();  // not open_memstream: that is POSIX only and this also runs on Windows
    bind_settings_save(f);
    long len = ftell(f);
    char *buf = malloc((size_t)len + 1);
    rewind(f);
    assert(fread(buf, 1, (size_t)len, f) == (size_t)len);
    buf[len] = 0;
    fclose(f);
    assert(strstr(buf, "act_key_2 = E\n") && strstr(buf, "act_key_3 = E\n") && strstr(buf, "act_pad_5 = south\n"));
    assert(strstr(buf, "act_key_9 = Mouse Back\n") && strstr(buf, "act_pad_3 = none\n"));
    assert(!strstr(buf, "act_key_0") && !strstr(buf, "act_pad_2"));
    int16_t key[ACT_COUNT], pad[ACT_COUNT];
    memcpy(key, g_act_key, sizeof key);
    memcpy(pad, g_act_pad, sizeof pad);
    act_reset();
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char k[64], v[64];
        if (sscanf(line, "%63s = %63[^\n]", k, v) == 2) bind_settings_load(k, v);
    }
    free(buf);
    assert(!memcmp(key, g_act_key, sizeof key) && !memcmp(pad, g_act_pad, sizeof pad));
    // junk is ignored
    assert(bind_settings_load("act_key_99", "E") && bind_settings_load("act_key_x", "E") &&
           bind_settings_load("act_pad_1", "nonsense"));
    assert(g_act_key[1] == SDL_SCANCODE_LSHIFT && g_act_pad[1] == SDL_GAMEPAD_BUTTON_SOUTH);
    act_reset();
    for (int id = 0; id < ACT_COUNT; id++) assert(act_is_default(id));
}

static char *save_bindings(void) {
    FILE *f = tmpfile();
    assert(f);
    bind_settings_save(f);
    long len = ftell(f);
    assert(len >= 0);
    char *buf = malloc((size_t)len + 1);
    assert(buf);
    rewind(f);
    assert(fread(buf, 1, (size_t)len, f) == (size_t)len);
    buf[len] = 0;
    fclose(f);
    return buf;
}

static void load_bindings(char *buf) {
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        char k[64], v[64];
        assert(sscanf(line, "%63s = %63[^\n]", k, v) == 2);
        assert(bind_settings_load(k, v));
    }
}

static void reset_bindings(void) {
    bind_reset(BIND_DEV_KEY);
    bind_reset(BIND_DEV_PAD);
    act_reset();  // fresh ini load: no explicit act_* lines have been seen yet
    assert(bind_settings_load("act_schema", "0"));  // simulate a new process loading a legacy file
}

static void migration_and_independent_defaults(void) {
    reset_bindings();
    char legacy[] = "bind_key_x = H\nbind_pad_x = south\nact_key_11 = G\nact_pad_11 = none\n";
    load_bindings(legacy);
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) == 0);  // migration refreshed the custom-action gate
    assert(g_bind_key[BIND_X] == SDL_SCANCODE_H && g_bind_pad[BIND_X] == SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_act_key[JUMP] == SDL_SCANCODE_H && g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_act_key[11] == SDL_SCANCODE_G && g_act_pad[11] == ACT_NONE);
    assert(g_act_key[19] == SDL_SCANCODE_H && g_act_pad[19] == SDL_GAMEPAD_BUTTON_SOUTH);
    char *saved = save_bindings();
    assert(strstr(saved, "act_key_2 = H\n") && strstr(saved, "act_pad_2 = south\n"));
    reset_bindings();
    load_bindings(saved);
    free(saved);
    assert(g_act_key[JUMP] == SDL_SCANCODE_H && g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_act_key[11] == SDL_SCANCODE_G && g_act_pad[11] == ACT_NONE);

    // Explicit action lines win in either order, on each device independently (including factory defaults).
    reset_bindings();
    char ordered[] = "act_key_2 = Space\nact_pad_2 = north\nbind_key_x = H\nbind_pad_x = south\n";
    load_bindings(ordered);
    assert(act_is_default(JUMP));
    assert(g_act_key[19] == SDL_SCANCODE_H && g_act_pad[19] == SDL_GAMEPAD_BUTTON_SOUTH);
    // Runtime edits to the raw Switch layer never move actions.
    g_bind_key[BIND_X] = SDL_SCANCODE_J;
    g_bind_pad[BIND_X] = SDL_GAMEPAD_BUTTON_WEST;
    assert(g_act_key[JUMP] == SDL_SCANCODE_SPACE && g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_NORTH);
    bind_reset_slot(BIND_X);
    assert(g_act_key[19] == SDL_SCANCODE_H);
    bind_reset_slot(BIND_ACTION + 19);
    assert(act_is_default(19));
    act_set(BIND_DEV_KEY, JUMP, SDL_SCANCODE_G);
    act_set(BIND_DEV_PAD, JUMP, ACT_NONE);
    assert(!bind_is_default_slot(BIND_DEV_KEY, BIND_ACTION + JUMP));
    bind_reset(BIND_DEV_KEY);
    assert(g_act_key[JUMP] == SDL_SCANCODE_SPACE && g_act_pad[JUMP] == ACT_NONE);
    bind_reset(BIND_DEV_PAD);
    assert(act_is_default(JUMP) && bind_is_default(BIND_DEV_PAD) && bind_is_default(BIND_DEV_KEY));
    char *defaults = save_bindings();
    assert(!strcmp(defaults, "act_schema = 2\n"));
    free(defaults);
    reset_bindings();
    assert(bind_settings_load("bind_key_x", "none") && g_act_key[JUMP] == ACT_NONE);
    assert(bind_settings_load("bind_pad_x", "none") && g_act_pad[JUMP] == ACT_NONE);
    reset_bindings();
}

static void schema_migration_is_one_time(void) {
    reset_bindings();
    char legacy[] = "bind_key_x = H\nbind_pad_x = south\n";
    load_bindings(legacy);
    assert(g_act_key[JUMP] == SDL_SCANCODE_H && g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_SOUTH);
    bind_reset_slot(BIND_ACTION + JUMP);
    char *saved = save_bindings();
    assert(!strncmp(saved, "act_schema = 2\n", strlen("act_schema = 2\n")));
    assert(!strstr(saved, "act_key_2 =") && !strstr(saved, "act_pad_2 ="));
    assert(strstr(saved, "bind_key_x = H\n") && strstr(saved, "bind_pad_x = south\n"));
    // Fresh reloads keep Jump at its own defaults and preserve all other migrated values byte for byte.
    for (int round = 0; round < 2; round++) {
        char *copy = malloc(strlen(saved) + 1);
        assert(copy);
        strcpy(copy, saved);
        reset_bindings();
        load_bindings(copy);
        free(copy);
        assert(g_act_key[JUMP] == SDL_SCANCODE_SPACE && g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_NORTH);
        assert(g_act_key[19] == SDL_SCANCODE_H && g_act_pad[19] == SDL_GAMEPAD_BUTTON_SOUTH);
        host(0, 0, 0);
        poll_actions(true);
        assert(hold(JUMP) == -1 && trig(JUMP) == -1 && hold(19) == 0);
        char *again = save_bindings();
        assert(!strcmp(saved, again));
        free(saved);
        saved = again;
    }
    free(saved);
    // Resetting action defaults within a schema-2 session must not re-enable legacy migration.
    act_reset();
    assert(bind_settings_load("bind_key_x", "G") && bind_settings_load("bind_pad_x", "west"));
    assert(g_act_key[JUMP] == SDL_SCANCODE_SPACE && g_act_pad[JUMP] == SDL_GAMEPAD_BUTTON_NORTH);
    reset_bindings();
}

static void capture_pad(int dev, int slot, int button) {
    SDL_Event e = {0};
    e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    e.gbutton.button = (Uint8)button;
    bind_capture_begin(dev, slot);
    assert(bind_capture_active(NULL, NULL, NULL));
    assert(bind_capture_event(&e));
    assert(!bind_capture_active(NULL, NULL, NULL) && g_bind_pad[slot] == button);
}

static void host_pad_slots(void) {
    reset_bindings();
    assert(g_bind_key[BIND_DURABILITY] == SDL_SCANCODE_LCTRL);
    assert(g_bind_pad[BIND_DURABILITY] == SDL_GAMEPAD_BUTTON_LEFT_STICK);
    capture_pad(BIND_DEV_ANY, BIND_DURABILITY, SDL_GAMEPAD_BUTTON_MISC2);
    assert(g_bind_pad[BIND_LSTICK] == SDL_GAMEPAD_BUTTON_LEFT_STICK);
    bind_reset_slot(BIND_DURABILITY);
    capture_pad(BIND_DEV_PAD, BIND_LSTICK, SDL_GAMEPAD_BUTTON_MISC2);
    assert(g_bind_pad[BIND_DURABILITY] == SDL_GAMEPAD_BUTTON_LEFT_STICK);
    bind_reset_slot(BIND_LSTICK);
    for (int slot = BIND_WALK; slot <= BIND_GYRO_CENTER; slot++) {
        assert(bind_pad_slot(slot) && g_bind_pad[slot] == -1);
        assert(bind_is_default_slot(BIND_DEV_PAD, slot));
        capture_pad(BIND_DEV_PAD, slot, SDL_GAMEPAD_BUTTON_MISC2);
        assert(!bind_is_default_slot(BIND_DEV_PAD, slot));
        bind_reset_slot(slot);
        capture_pad(BIND_DEV_ANY, slot, SDL_GAMEPAD_BUTTON_MISC2);
        bind_reset_slot(slot);
        assert(g_bind_pad[slot] == -1 && bind_is_default_slot(BIND_DEV_PAD, slot));
    }
    // The armor sets' keys: unbound until chosen, and they take no button or key from anything (#643)
    for (int slot = BIND_ARMOR_NEXT; slot <= BIND_ARMOR_PREV; slot++) {
        assert(bind_pad_slot(slot) && g_bind_pad[slot] == -1 && g_bind_key[slot] == 0);
        capture_pad(BIND_DEV_ANY, slot, SDL_GAMEPAD_BUTTON_EAST);
        assert(g_bind_pad[BIND_A] == SDL_GAMEPAD_BUTTON_EAST);
        bind_reset_slot(slot);
        assert(g_bind_pad[slot] == -1);
    }
    assert(bind_slot_from_name("armor_next") == BIND_ARMOR_NEXT && bind_slot_from_name("armor_prev") == BIND_ARMOR_PREV);
    for (int slot = BIND_LS_UP; slot <= BIND_RS_RIGHT; slot++) assert(!bind_pad_slot(slot));
    // Host actions share inputs without taking raw menu buttons or another action's binding.
    capture_pad(BIND_DEV_ANY, BIND_WALK, SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_bind_pad[BIND_B] == SDL_GAMEPAD_BUTTON_SOUTH && g_bind_pad[BIND_LS_UP] == 0);
    assert(g_act_pad[12] == SDL_GAMEPAD_BUTTON_SOUTH);  // independent action, no swap
    capture_pad(BIND_DEV_PAD, BIND_TILT, SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_bind_pad[BIND_WALK] == SDL_GAMEPAD_BUTTON_SOUTH);
    capture_pad(BIND_DEV_PAD, BIND_GYRO_UP, SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_bind_pad[BIND_TILT] == SDL_GAMEPAD_BUTTON_SOUTH);
    capture_pad(BIND_DEV_ANY, BIND_GYRO_DOWN, SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_bind_pad[BIND_GYRO_UP] == SDL_GAMEPAD_BUTTON_SOUTH && g_bind_pad[BIND_TILT] == SDL_GAMEPAD_BUTTON_SOUTH);
    // A trigger is also capturable on the new slots.
    SDL_Event e = {0}; e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER; e.gaxis.value = 20000;
    bind_capture_begin(BIND_DEV_ANY, BIND_WALK);
    assert(bind_capture_event(&e) && g_bind_pad[BIND_WALK] == PADB_LTRIGGER && g_bind_pad[BIND_ZL] == PADB_LTRIGGER);

    // Every added ini name round-trips. Unbinding an existing raw pad slot also survives a save.
    static const char *const names[] = {"walk", "tilt", "gyro_up", "gyro_down", "gyro_left", "gyro_right",
                                        "gyro_turn_left", "gyro_turn_right", "gyro_center"};
    for (int i = 0; i < 9; i++) {
        char key[64]; snprintf(key, sizeof key, "bind_pad_%s", names[i]);
        assert(bind_settings_load(key, "misc2"));
        assert(g_bind_pad[BIND_WALK + i] == SDL_GAMEPAD_BUTTON_MISC2);
    }
    assert(bind_settings_load("bind_pad_zl", "none"));
    char *saved = save_bindings();
    assert(strstr(saved, "bind_pad_zl = none\n"));
    for (int i = 0; i < 9; i++) {
        char line[64]; snprintf(line, sizeof line, "bind_pad_%s = misc2\n", names[i]);
        assert(strstr(saved, line));
    }
    reset_bindings();
    load_bindings(saved);
    free(saved);
    for (int i = 0; i < 9; i++) assert(g_bind_pad[BIND_WALK + i] == SDL_GAMEPAD_BUTTON_MISC2);
    assert(g_bind_pad[BIND_ZL] == -1);
    bind_settings_load("bind_pad_walk", "none");
    bind_settings_load("bind_pad_tilt", "bad-button");
    assert(g_bind_pad[BIND_WALK] == -1 && g_bind_pad[BIND_TILT] == SDL_GAMEPAD_BUTTON_MISC2);
    reset_bindings();
}

static void captures_allow_shared_action_inputs(void) {
    const int captures[] = {BIND_DEV_PAD, BIND_DEV_KEY, BIND_DEV_ANY};
    for (unsigned c = 0; c < sizeof captures / sizeof *captures; c++) {
        for (int dev = BIND_DEV_PAD; dev <= BIND_DEV_KEY; dev++) {
            if (captures[c] != BIND_DEV_ANY && captures[c] != dev) continue;
            reset_bindings();
            int16_t *raw = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key;
            int16_t *actions = dev == BIND_DEV_PAD ? g_act_pad : g_act_key;
            const int host = raw[BIND_B];
            SDL_Event e = {0};
            e.type = dev == BIND_DEV_PAD ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_KEY_DOWN;
            if (dev == BIND_DEV_PAD) e.gbutton.button = (Uint8)host;
            else e.key.scancode = (SDL_Scancode)host;
            // Every host action and game action can share the menu-back input. Only the chosen slot changes.
            for (int n = BIND_WALK; n <= BIND_GYRO_CENTER + ACT_COUNT; n++) {
                int slot = n <= BIND_GYRO_CENTER ? n : BIND_ACTION + n - BIND_GYRO_CENTER - 1;
                int16_t expected_raw[BIND_KEY_COUNT], expected_actions[ACT_COUNT];
                memcpy(expected_raw, raw, sizeof expected_raw);
                memcpy(expected_actions, actions, sizeof expected_actions);
                if (bind_slot_is_action(slot)) expected_actions[slot - BIND_ACTION] = host;
                else expected_raw[slot] = host;
                bind_capture_begin(captures[c], slot);
                assert(bind_capture_event(&e));
                assert(!bind_capture_active(NULL, NULL, NULL));
                assert(!memcmp(raw, expected_raw, sizeof expected_raw));
                assert(!memcmp(actions, expected_actions, sizeof expected_actions));
                int actual_dev, actual_slot, other;
                assert(bind_last_result(&actual_dev, &actual_slot, &other, NULL) == 1);
                assert(actual_dev == dev && actual_slot == slot && other == -1);
            }
            // Direct action edits also leave all existing bindings in place.
            for (int id = 0; id < ACT_COUNT; id++) act_set(dev, id, raw[BIND_A]);
            for (int id = 0; id < ACT_COUNT; id++) assert(actions[id] == raw[BIND_A]);
            assert(raw[BIND_B] == host);
            // Raw Switch slots still swap with each other without displacing any shared host actions.
            int old_a = raw[BIND_A];
            bind_capture_begin(dev, BIND_A);
            assert(bind_capture_event(&e));
            assert(raw[BIND_A] == host && raw[BIND_B] == old_a);
            for (int slot = BIND_WALK; slot <= BIND_GYRO_CENTER; slot++) assert(raw[slot] == host);
            for (int id = 0; id < ACT_COUNT; id++) assert(actions[id] == old_a);
            int other;
            assert(bind_last_result(NULL, NULL, &other, NULL) == 2 && other == BIND_B);
        }
    }
    reset_bindings();
}

static void names_and_groups(void) {
    static const char *const names[] = {"Move forward", "Move back", "Move left", "Move right",
        "Camera up", "Camera down", "Camera left", "Camera right", "Walk", "Tilt (hold)",
        "Gyro tilt up", "Gyro tilt down", "Gyro tilt left", "Gyro tilt right", "Gyro turn left", "Gyro turn right", "Gyro recenter"};
    for (int i = 0; i < 17; i++) assert(!strcmp(bind_input_name(BIND_LS_UP + i), names[i]));
    for (int slot = -1; slot <= BIND_KEY_COUNT; slot++) {
        if (bind_key_gyro(slot)) assert(!strcmp(bind_input_group(slot), "gyro"));
        else assert(!bind_input_group(slot));
    }
    static const char *const menu_names[] = {"Menu: confirm", "Menu: back", "Menu: Hero's Path", "Menu: sort / sensor"};
    for (int i = 0; i < 4; i++) assert(!strcmp(bind_input_name(BIND_A + i), menu_names[i]));
    assert(!strcmp(bind_input_name(BIND_PLUS), "Pause menu") && !strcmp(bind_input_name(BIND_MINUS), "Map (Sheikah Slate)"));
    assert(!strcmp(bind_input_name(BIND_UP), "Quick menu: runes") && !strcmp(bind_input_name(BIND_LEFT), "Quick menu: shields"));
    assert(!strcmp(bind_input_name(BIND_RIGHT), "Quick menu: weapons"));
    assert(!strcmp(bind_input_name(BIND_DOWN), "Magnesis: pull closer"));
    // no listed input is called by its Switch button
    static const char *const raw[] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus", "Minus", "D-pad Left", "D-pad Up",
                                      "D-pad Right", "D-pad Down"};
    for (int slot = 0; slot < BIND_PAD_COUNT; slot++)
        for (unsigned i = 0; i < sizeof raw / sizeof *raw; i++) assert(strcmp(bind_input_name(slot), raw[i]));
}

static void swapped_jump_sprint_masks_keep_keyboard_bindings(void) {
    act_reset();
    masks[2] = 0x2;   // BOTW JumpButtonChange: Jump -> B
    masks[12] = 0x8;  // Sprint -> X
    assert(act_is_default(2) && act_is_default(12));
    poll_actions(true);
    assert(hold(2) == 0 && hold(12) == 0);
    // Keyboard still follows its configured bindings (Space = Jump, Left Shift = Sprint)
    key_down[SDL_SCANCODE_SPACE] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(2) == 1 && trig(2) == 1 && hold(12) == 0 && trig(12) == 0);
    key_down[SDL_SCANCODE_SPACE] = 0;
    key_down[SDL_SCANCODE_LSHIFT] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(2) == 0 && trig(2) == 0 && hold(12) == 1 && trig(12) == 1);
    key_down[SDL_SCANCODE_LSHIFT] = 0;
    // Uncustomized controller still follows the game's swapped Switch layout (B = Jump, X = Sprint)
    host(0, 0, 1u << g_bind_pad[BIND_B]);
    poll_actions(true);
    assert(hold(2) == 1 && trig(2) == 1 && hold(12) == 0 && trig(12) == 0);
    host(0, 0, 1u << g_bind_pad[BIND_X]);
    poll_actions(true);
    assert(hold(2) == 0 && trig(2) == 0 && hold(12) == 1 && trig(12) == 1);
    host(0, 0, 0);
    // Restoring the 1.9.0 masks returns both to game fallthrough (-1)
    masks[2] = 0x8;
    masks[12] = 0x2;
    poll_actions(true);
    assert(hold(2) == -1 && hold(12) == -1);
}

// Controls > Confirm button at Bottom sets the Xbox convention: the Switch's A and its actions on the bottom button, B and
// its actions on the right one. A second press keeps it (#934: it swapped back), and A / B actions a swap kept from
// before left on the other of the two follow; other actions stay where they are.
static void swap_ab_sets_the_xbox_convention(void) {
    const int south = SDL_GAMEPAD_BUTTON_SOUTH, east = SDL_GAMEPAD_BUTTON_EAST;
    bind_reset(BIND_DEV_PAD);
    for (int press = 0; press < 3; press++) {
        if (press == 2) act_set(BIND_DEV_PAD, 14, south), act_set(BIND_DEV_PAD, 0, east);  // (Cancel, Interact left behind)
        bind_confirm_at(true);
        assert(g_bind_pad[BIND_A] == south && g_bind_pad[BIND_B] == east);
        for (int id = 0; id < ACT_COUNT; id++) {
            int sb = act_switch_button(id);
            if (sb == BIND_A) assert(g_act_pad[id] == south);
            else if (sb == BIND_B) assert(g_act_pad[id] == east);
            else assert(g_act_pad[id] != south && g_act_pad[id] != east);
        }
    }
    host(0, 0, 1u << east);  // Cancel (let go, close the paraglider) on the right button, Interact not
    poll_actions(true);
    assert(hold(14) == 1 && hold(0) == 0);
    host(0, 0, 0);
    poll_actions(true);
    bind_reset(BIND_DEV_PAD);
}

static void guard_rebind_updates_hidden_lock_on(void) {
    // Rebinding action 13 ("Guard / lock on") to R2 (SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER / rtrigger)
    // must also make hidden action 29 (lock-on) follow R2 instead of staying on L2 (#1016).
    act_reset();
    int r2 = SDL_GAMEPAD_BUTTON_EAST;
    int l2 = g_act_pad[13];
    assert(l2 != r2);
    act_set(BIND_DEV_PAD, 13, r2);
    host(0, 0, 1u << r2);
    poll_actions(true);
    assert(hold(13) == 1 && hold(29) == 1);
    host(0, 0, 1u << l2);
    poll_actions(true);
    assert(hold(13) == 0 && hold(29) == 0);
    host(0, 0, 0);
    poll_actions(true);
    act_reset();
}

// Magnesis: pull closer (the raw D-pad Down, #967) moved to G: Call horse and Throw distance, at their factory
// defaults on D-pad Down, keep 4 (they answer from their own bindings now), while the raw input, which the game reads
// for Magnesis and for the hidden actions on D-pad Down, is G. The same for an action on L when Menu: previous tab moves.
static void a_moved_menu_input_leaves_its_actions(void) {
    act_reset();
    bind_reset(BIND_DEV_KEY);
    const int CALL_HORSE = 35, THROW_DISTANCE = 37, HIDDEN_DOWN = 22, AIM_RUNE = 33;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(CALL_HORSE) == -1 && hold(THROW_DISTANCE) == -1 && hold(HIDDEN_DOWN) == -1);
    bind_settings_load("act_schema", "2");  // (a raw line is not a legacy one to migrate into the actions)
    bind_settings_load("bind_key_down", "G");  // (the ini path: refreshes the actions)
    assert(g_bind_key[BIND_DOWN] == SDL_SCANCODE_G && act_is_default(CALL_HORSE) && act_is_default(THROW_DISTANCE));
    key_down[SDL_SCANCODE_4] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(CALL_HORSE) == 1 && trig(CALL_HORSE) == 1 && hold(THROW_DISTANCE) == 1);
    assert(hold(HIDDEN_DOWN) == -1);  // (no row of its own: the game goes on reading the raw input)
    key_down[SDL_SCANCODE_4] = 0;
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(CALL_HORSE) == 0 && hold(THROW_DISTANCE) == 0);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    poll_actions(true);
    // L on the controller: Aim rune keeps the left bumper when Menu: previous tab moves to the right one
    assert(hold(AIM_RUNE) == -1);
    bind_settings_load("bind_pad_l", "rshoulder");
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    poll_actions(true);
    assert(hold(AIM_RUNE) == 1);
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    poll_actions(true);
    assert(hold(AIM_RUNE) == 0);
    host(0, 0, 0);
    poll_actions(true);
    // ZL on the keyboard (#1103): Menu: previous tab 2 moved to G, Guard / lock on and the hidden lock-on check keep
    // right click, and G does neither
    const int GUARD = 13, HIDDEN_LOCK_ON = 29, RIGHT_CLICK = BIND_MOUSE + SDL_BUTTON_RIGHT;
    assert(g_bind_key[BIND_ZL] == RIGHT_CLICK && act_is_default(GUARD));
    bind_settings_load("bind_key_zl", "G");
    assert(g_bind_key[BIND_ZL] == SDL_SCANCODE_G && act_is_default(GUARD));
    key_down[RIGHT_CLICK] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(GUARD) == 1 && hold(HIDDEN_LOCK_ON) == 1);
    key_down[RIGHT_CLICK] = 0;
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(GUARD) == 0 && hold(HIDDEN_LOCK_ON) == 0);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    poll_actions(true);
    // back to the defaults: the game's own answers again
    bind_reset(BIND_DEV_KEY);
    bind_reset(BIND_DEV_PAD);
    assert(hold(CALL_HORSE) == -1 && hold(AIM_RUNE) == -1);
    act_reset();
}

// "Reset keyboard to defaults" then rebinding Guard: the reset must not leave the hidden lock-on check (29) a binding
// of its own, or Guard's new key would stop moving it (#1016) and the old one would go on targeting (#1057).
static void a_reset_leaves_the_hidden_lock_on_check_following_guard(void) {
    act_reset();
    bind_reset(BIND_DEV_KEY);
    act_set(BIND_DEV_KEY, 13, SDL_SCANCODE_F);
    host(0, 0, 0);
    poll_actions(true);
    key_down[BIND_MOUSE + SDL_BUTTON_RIGHT] = 1;  // its factory-default input, now nobody's
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(13) == 0 && hold(29) == 0);
    key_down[BIND_MOUSE + SDL_BUTTON_RIGHT] = 0;
    key_down[SDL_SCANCODE_F] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(13) == 1 && hold(29) == 1);
    key_down[SDL_SCANCODE_F] = 0;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(13) == 0 && hold(29) == 0);
    bind_reset(BIND_DEV_KEY);
    act_reset();
}

// The player's report (#1057): Bow on the right mouse button and Guard / lock on on F, the other way round from the
// factory defaults. The right mouse button must aim the bow only, and the hidden lock-on check (29) must follow
// Guard's F, so pressing it must not target as well.
static void bow_and_guard_swapped_on_mouse_and_key_leaves_lock_on_on_the_guard_key(void) {
    act_reset();
    host(0, 0, 0);
    poll_actions(true);
    assert(g_act_key[18] == SDL_SCANCODE_F && g_act_key[13] == BIND_MOUSE + SDL_BUTTON_RIGHT);  // factory defaults
    // The swap the Controls page makes: Bow takes the guard's right mouse button, Guard takes the bow's F.
    act_set(BIND_DEV_KEY, 18, BIND_MOUSE + SDL_BUTTON_RIGHT);
    act_set(BIND_DEV_KEY, 13, SDL_SCANCODE_F);
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(13) == 0 && hold(18) == 0 && hold(29) == 0);
    key_down[BIND_MOUSE + SDL_BUTTON_RIGHT] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(18) == 1 && trig(18) == 1);   // the bow aims
    assert(hold(13) == 0 && hold(29) == 0);   // ...and nothing locks on
    key_down[BIND_MOUSE + SDL_BUTTON_RIGHT] = 0;
    key_down[SDL_SCANCODE_F] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(18) == 0);
    assert(hold(13) == 1 && hold(29) == 1);  // Guard, and the hidden lock-on check with it
    key_down[SDL_SCANCODE_F] = 0;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(13) == 0 && hold(29) == 0);
    act_reset();
}

// #1103: Menu: previous tab 2 (ZL) on another key leaves Guard / lock on on its own in play, the game's raw ZL too
static void a_moved_menu_tab_leaves_guard_in_play(void) {
    act_reset();
    bind_reset(BIND_DEV_KEY);
    const int GUARD = 13, BOW = 18;
    uint64_t zl = 1ull << BIND_ZL, zr = 1ull << BIND_ZR;
    int guard_key = g_act_key[GUARD];
    key_down[guard_key] = 1;  // factory defaults: the raw input as it comes
    assert(act_gameplay_buttons(zl, held, 0) == zl);
    key_down[guard_key] = 0;
    bind_settings_load("act_schema", "2");
    bind_settings_load("bind_key_zl", "G");
    assert(g_bind_key[BIND_ZL] == SDL_SCANCODE_G && g_act_key[GUARD] == guard_key);
    // the menu's key gives the raw ZL (key_buttons): in play it no longer reaches the game
    key_down[SDL_SCANCODE_G] = 1;
    assert(!(act_gameplay_buttons(zl, held, 0) & zl));
    key_down[SDL_SCANCODE_G] = 0;
    key_down[guard_key] = 1;
    assert(act_gameplay_buttons(0, held, 0) & zl);
    key_down[guard_key] = 0;
    // Bow on another key: ZR in play from it, not from Menu: next tab 2's
    act_set(BIND_DEV_KEY, BOW, SDL_SCANCODE_H);
    key_down[SDL_SCANCODE_H] = 1;
    assert(act_gameplay_buttons(0, held, 0) & zr);
    key_down[SDL_SCANCODE_H] = 0;
    assert(!(act_gameplay_buttons(zr, held, 0) & zr));
    act_reset();
    bind_reset(BIND_DEV_KEY);
}

static void crouch_and_scope_require_a_hold_while_guarding(void) {
    const uint64_t guard = 1ull << BIND_ZL, crouch = 1ull << BIND_LSTICK, scope = 1ull << BIND_RSTICK;
    assert(act_poll(true, guard | crouch | scope, GUARD_ACTION_ON, GUARD_ACTION_ON) == (guard | crouch | scope));
    assert(act_poll(true, guard, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == guard);
    assert(act_poll(true, guard | crouch, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == guard);
    now += 60;
    assert(act_poll(true, guard | crouch | scope, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == guard);
    now += 239;
    assert(act_poll(true, guard | crouch, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == guard);
    now++;
    assert(act_poll(true, guard | crouch, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == (guard | crouch));
    assert(act_poll(true, guard | scope, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == guard);
    assert(act_poll(true, scope, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == 0);  // releasing guard mid-click does not fire Scope
    now += 300;
    assert(act_poll(true, guard | scope, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == guard);
    assert(act_poll(true, 0, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == 0);
    assert(act_poll(true, scope, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == scope);
    assert(act_poll(false, guard | crouch | scope, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD) == (guard | crouch | scope));

    act_poll(true, guard, GUARD_ACTION_OFF, GUARD_ACTION_ON);
    assert(act_poll(true, guard | crouch | scope, GUARD_ACTION_OFF, GUARD_ACTION_ON) == (guard | scope));
    now += 500;
    assert(act_poll(true, guard | crouch | scope, GUARD_ACTION_OFF, GUARD_ACTION_ON) == (guard | scope));
    assert(act_poll(true, crouch, GUARD_ACTION_OFF, GUARD_ACTION_ON) == 0);
    act_poll(true, 0, GUARD_ACTION_OFF, GUARD_ACTION_ON);
    assert(act_poll(true, crouch, GUARD_ACTION_OFF, GUARD_ACTION_ON) == crouch);

    const int scope_action = 15, crouch_action = 17;
    const int click = SDL_GAMEPAD_BUTTON_LEFT_STICK;
    act_set(BIND_DEV_PAD, scope_action, SDL_GAMEPAD_BUTTON_BACK);
    act_set(BIND_DEV_PAD, crouch_action, SDL_GAMEPAD_BUTTON_START);
    act_set2(BIND_DEV_PAD, crouch_action, click);
    uint64_t actions = (1ull << scope_action) | (1ull << crouch_action);
    uint32_t buttons = (1u << SDL_GAMEPAD_BUTTON_BACK) | (1u << click);
    assert(act_scan_pad(0, buttons) == actions);
    host(0, 0, 0);
    act_poll(true, guard, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD);
    host(0, 0, buttons);
    act_poll(true, guard, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD);
    assert(!hold(scope_action) && !trig(scope_action) && !hold(crouch_action) && !trig(crouch_action));
    now += 299;
    act_poll(true, guard, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD);
    assert(!hold(scope_action) && !trig(scope_action) && !hold(crouch_action) && !trig(crouch_action));
    now++;
    act_poll(true, guard, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD);
    assert(hold(scope_action) && trig(scope_action) && hold(crouch_action) && trig(crouch_action));
    act_poll(true, guard, GUARD_ACTION_HOLD, GUARD_ACTION_HOLD);
    assert(hold(scope_action) && !trig(scope_action) && hold(crouch_action) && !trig(crouch_action));
    host(0, 0, 0);
    act_poll(true, guard, GUARD_ACTION_ON, GUARD_ACTION_OFF);
    host(0, 0, buttons);
    act_poll(true, guard, GUARD_ACTION_ON, GUARD_ACTION_OFF);
    assert(!hold(scope_action) && !trig(scope_action) && hold(crouch_action) && trig(crouch_action));
    now += 500;
    act_poll(true, guard, GUARD_ACTION_ON, GUARD_ACTION_OFF);
    assert(!hold(scope_action) && !trig(scope_action) && hold(crouch_action) && !trig(crouch_action));
    host(0, 0, 0);
    act_reset();
    poll_actions(true);
}

// #1492: every keyboard binding cleared (bind_key_* = none) makes the actions custom; the controller must still follow
// the game's own "swap jump and cancel" (B = Jump, X = Sprint) and not the factory layout.
static void cleared_keyboard_keeps_the_swapped_controller(void) {
    act_reset();
    static const char *const slots[] = {"a", "b", "x", "y", "l", "r", "zl", "zr", "plus", "minus"};
    for (size_t i = 0; i < sizeof slots / sizeof *slots; i++) {
        char k[32];
        snprintf(k, sizeof k, "bind_key_%s", slots[i]);
        bind_settings_load(k, "none");
    }
    masks[2] = 0x2;
    masks[12] = 0x8;
    poll_actions(true);
    host(0, 0, 1u << g_bind_pad[BIND_B]);
    poll_actions(true);
    printf("#1492 B: jump %d sprint %d\n", hold(2), hold(12));
    assert(hold(2) == 1 && hold(12) != 1);
    host(0, 0, 1u << g_bind_pad[BIND_X]);
    poll_actions(true);
    printf("#1492 X: jump %d sprint %d\n", hold(2), hold(12));
    assert(hold(2) != 1 && hold(12) == 1);
    host(0, 0, 0);
    masks[2] = 0x8;
    masks[12] = 0x2;
    bind_reset(BIND_DEV_KEY);
    act_reset();
    poll_actions(true);
}

// #1492, the Controls page's way: every action's keyboard binding unbound one by one (act_key_<id> = none) makes the
// actions custom. The game swaps jump and cancel inside isHold / isTrig (a B mask tested as X and back), not in its
// table, so the runtime's answers from factory controller bindings must make the same swap: B jumps, X sprints / cancels.
static void unbound_keyboard_actions_keep_the_swapped_controller(void) {
    act_reset();
    for (int id = 0; id < ACT_COUNT; id++)
        if (!act_hidden(id)) act_set(BIND_DEV_KEY, id, ACT_NONE);
    act_jump_swap(true);
    poll_actions(true);
    host(0, 0, 1u << g_bind_pad[BIND_B]);
    poll_actions(true);
    printf("#1492u B: jump %d sprint %d cancel %d\n", hold(2), hold(12), trig(14));
    assert(hold(2) == 1 && hold(12) == 0 && trig(14) == 0);
    host(0, 0, 1u << g_bind_pad[BIND_X]);
    poll_actions(true);
    printf("#1492u X: jump %d sprint %d cancel %d\n", hold(2), hold(12), trig(14));
    assert(hold(2) == 0 && hold(12) == 1 && trig(14) == 1);
    // the swap off again: the factory layout (X jumps)
    act_jump_swap(false);
    poll_actions(true);
    host(0, 0, 1u << g_bind_pad[BIND_X]);
    poll_actions(true);
    assert(hold(2) == 1 && hold(12) == 0);
    // a controller binding of the player's own is never swapped: Jump on Y stays on Y
    act_set(BIND_DEV_PAD, 2, g_bind_pad[BIND_Y]);
    act_jump_swap(true);
    host(0, 0, 0);
    poll_actions(true);
    host(0, 0, 1u << g_bind_pad[BIND_Y]);
    poll_actions(true);
    assert(hold(2) == 1);
    host(0, 0, 0);
    act_jump_swap(false);
    act_reset();
    poll_actions(true);
}

// #1468: Sprint moved to the left stick press with the game's Swap jump and cancel on. The game reads Jump on B then, so
// the rebuilt Switch buttons must put Sprint on X: L3 set B and Link jumped before he sprinted.
static void swapped_sprint_on_l3_does_not_jump(void) {
    act_reset();
    act_set(BIND_DEV_PAD, 12, SDL_GAMEPAD_BUTTON_LEFT_STICK);
    act_jump_swap(true);
    uint64_t raw = act_gameplay_buttons(0, NULL, 1u << SDL_GAMEPAD_BUTTON_LEFT_STICK);
    assert(!(raw >> BIND_B & 1) && (raw >> BIND_X & 1));
    raw = act_gameplay_buttons(0, NULL, 1u << g_bind_pad[BIND_B]);  // B: Jump (a factory binding, swapped)
    assert((raw >> BIND_B & 1) && !(raw >> BIND_X & 1));
    raw = act_gameplay_buttons(0, NULL, 1u << g_bind_pad[BIND_X]);  // X: Cancel
    assert(!(raw >> BIND_B & 1) && (raw >> BIND_X & 1));
    act_jump_swap(false);  // unswapped: L3 is the Switch's B (Sprint), X jumps
    raw = act_gameplay_buttons(0, NULL, 1u << SDL_GAMEPAD_BUTTON_LEFT_STICK);
    assert((raw >> BIND_B & 1) && !(raw >> BIND_X & 1));
    raw = act_gameplay_buttons(0, NULL, 1u << g_bind_pad[BIND_X]);
    assert(!(raw >> BIND_B & 1) && (raw >> BIND_X & 1));
    act_reset();
    poll_actions(true);
}

// #1468: while the weapon is held up to throw (R), the game cancels the throw with action 14 (Cancel), asked as a
// press (SAVAGEWIND_ACTLOG run, 2026-12-05: "pressed: 14" on B with 28 held). Cancel moved to Y: Y cancels, B no more.
static void a_moved_cancel_stops_the_throw_on_its_new_button(void) {
    act_reset();
    act_set(BIND_DEV_PAD, 14, g_bind_pad[BIND_Y]);
    poll_actions(true);
    host(0, 0, 1u << g_bind_pad[BIND_R]);
    poll_actions(true);
    assert(hold(28) == -1);  // (Throw weapon at its factory binding: the game reads R itself)
    host(0, 0, (1u << g_bind_pad[BIND_R]) | (1u << g_bind_pad[BIND_Y]));
    poll_actions(true);
    printf("#1468 Y while throwing: cancel %d\n", trig(14));
    assert(trig(14) == 1);
    host(0, 0, 1u << g_bind_pad[BIND_R]);
    poll_actions(true);
    host(0, 0, (1u << g_bind_pad[BIND_R]) | (1u << g_bind_pad[BIND_B]));
    poll_actions(true);
    printf("#1468 B while throwing: cancel %d\n", trig(14));
    assert(trig(14) != 1 && hold(14) != 1);
    host(0, 0, 0);
    act_reset();
    poll_actions(true);
}

// #1491: bind_clear_keyboard clears all gameplay keyboard slots & actions while leaving controller bindings intact.
static void clear_keyboard_leaves_controller_intact(void) {
    reset_bindings();
    assert(!bind_keyboard_cleared());
    bind_clear_keyboard();
    assert(bind_keyboard_cleared());
    assert(g_bind_key[BIND_CONSOLE] == SDL_SCANCODE_GRAVE);
    assert(g_bind_pad[BIND_A] == SDL_GAMEPAD_BUTTON_EAST);
    poll_actions(true);
    // Pressing Space on the keyboard does not trigger Jump, while controller X still jumps.
    host(SDL_SCANCODE_SPACE, 0, 0);
    poll_actions(true);
    assert(hold(JUMP) != 1);
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_NORTH);
    poll_actions(true);
    assert(hold(JUMP) == 1);
    host(0, 0, 0);
    bind_reset(BIND_DEV_KEY);
    assert(!bind_keyboard_cleared());
    reset_bindings();
}

// The Simple mode moves a whole button: its menu input and every action on it, and whatever was on the new one takes the
// old (#1344, #1024: only the menus moved, and Jump and Attack stayed where they were).
static void a_whole_button_takes_its_actions(void) {
    reset_bindings();
    assert(bind_actions_follow());
    const int west = SDL_GAMEPAD_BUTTON_WEST, north = SDL_GAMEPAD_BUTTON_NORTH;
    assert(bind_move_whole(BIND_DEV_PAD, BIND_Y, north) == BIND_X);
    assert(g_bind_pad[BIND_Y] == north && g_bind_pad[BIND_X] == west && bind_actions_follow());
    for (int id = 0; id < ACT_COUNT; id++) {
        if (act_hidden(id)) continue;
        if (act_switch_button(id) == BIND_Y) assert(g_act_pad[id] == north);
        else if (act_switch_button(id) == BIND_X) assert(g_act_pad[id] == west);
        else assert(g_act_pad[id] != north && g_act_pad[id] != west);
    }
    host(0, 0, 1u << west);
    poll_actions(true);
    assert(hold(2) == 1 && hold(3) == 0);  // Jump on the left button, Attack not
    // the game's Swap jump and cancel still swaps Jump and Sprint, between the buttons they are on now
    act_jump_swap(true);
    host(0, 0, 1u << west);
    poll_actions(true);
    // (Sprint is still on its own button, so the game answers it: from X, which it reads for Sprint with that option)
    assert(hold(2) == 0 && hold(12) == -1 && (act_gameplay_buttons(0, NULL, 1u << west) & (1ull << BIND_X | 1ull << BIND_B)) == 1ull << BIND_X);
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_SOUTH);
    poll_actions(true);
    assert(hold(2) == 1);
    act_jump_swap(false);
    host(0, 0, 0);
    poll_actions(true);
    // back to the defaults the same way; a button nothing was on takes the actions alone
    bind_move_whole(BIND_DEV_PAD, BIND_Y, BIND_HOST_DEFAULT);
    assert(bind_is_default(BIND_DEV_PAD) && bind_actions_follow());
    assert(bind_move_whole(BIND_DEV_PAD, BIND_ZL, SDL_GAMEPAD_BUTTON_LEFT_PADDLE1) == -1);
    assert(g_act_pad[13] == SDL_GAMEPAD_BUTTON_LEFT_PADDLE1 && bind_actions_follow());
    reset_bindings();
    // the keyboard: Space (Jump) and E (Interact) change places
    assert(bind_move_whole(BIND_DEV_KEY, BIND_X, SDL_SCANCODE_E) == BIND_A);
    assert(g_act_key[2] == SDL_SCANCODE_E && g_act_key[0] == SDL_SCANCODE_SPACE && bind_actions_follow());
    reset_bindings();
    // an action on its own button, and the menus moved alone (before this fix): not following, until they are put back
    g_bind_pad[BIND_X] = (int16_t)west, g_bind_pad[BIND_Y] = (int16_t)north;
    assert(!bind_actions_follow());
    bind_actions_follow_now();
    assert(bind_actions_follow() && g_act_pad[2] == west && g_act_pad[3] == north);
    reset_bindings();
}

// ---- What the player gets. For an action the runtime leaves to the game (rt_act_query -1), the game tests the action's
// mask on the Switch word fill_state built (act_game_buttons), and its Swap jump and cancel tests a B mask as X and an
// X mask as B (bindings.c a_jump_swap). play_pad models that answer, so a test can say which actions one press does.
static bool game_swap;  // the game's own Swap jump and cancel (the runtime's copy: act_jump_swap)
static int mask_slot(uint32_t m) {
    switch (m) {
    case 0x1: return BIND_A; case 0x2: return BIND_B; case 0x4: return BIND_ZL; case 0x8: return BIND_X;
    case 0x10: return BIND_Y; case 0x20: return BIND_ZR; case 0x40: return BIND_RSTICK; case 0x80: return BIND_LSTICK;
    case 0x2000: return BIND_L; case 0x4000: return BIND_R; case 0x10000: return BIND_UP; case 0x20000: return BIND_DOWN;
    default: return -1;
    }
}
// One controller poll with `pad_host` held, in fill_state's order: the visible actions the game takes as held
static uint64_t play_pad(uint32_t pad_host) {
    uint64_t raw = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] >= 0 && (pad_host >> g_bind_pad[i] & 1)) raw |= 1ull << i;
    act_publish(act_scan_keys(0, held), act_scan_pad(raw, pad_host));
    raw = act_poll(true, act_game_buttons(raw, held, pad_host), GUARD_ACTION_ON, GUARD_ACTION_ON);
    uint64_t seen = 0;
    for (int id = 0; id < ACT_COUNT; id++) {
        if (act_hidden(id)) continue;
        int r = hold(id);
        if (r < 0) {
            uint32_t m = masks[id];
            if (game_swap && (m == 0x2 || m == 0x8)) m ^= 0xa;
            int slot = mask_slot(m);
            r = slot >= 0 && (raw >> slot & 1);
        }
        if (r) seen |= 1ull << id;
    }
    return seen;
}
static uint64_t tap(uint32_t pad_host) {
    play_pad(0), now += 16;
    uint64_t seen = play_pad(pad_host);
    now += 16, play_pad(0), now += 16;
    return seen;
}
#define BIT(id) (1ull << (id))
#define PAD(b) (1u << (b))
enum { SPRINT = 12, CANCEL = 14, CROUCH = 17, DISMOUNT = 25, HORSE_SPEED = 26, RUNE = 34, CYCLE_GO = 38, CYCLE_BRAKE = 39 };
static const int SOUTH = SDL_GAMEPAD_BUTTON_SOUTH, EAST = SDL_GAMEPAD_BUTTON_EAST, NORTH = SDL_GAMEPAD_BUTTON_NORTH;
static void play_reset(void) {
    reset_bindings();
    game_swap = false, act_jump_swap(false);
    poll_actions(true);
}
static void play_swap(bool on) { game_swap = on, act_jump_swap(on); }

// Interact alone moved to the bottom button: the other actions the game reads on its Switch A stay where the page
// shows them (Shield bash, Speed up horse, Activate rune and Cycle accelerate on the right button)
static void moving_interact_leaves_the_other_a_actions(void) {
    play_reset();
    act_set(BIND_DEV_PAD, 0, SOUTH);
    uint64_t right = tap(PAD(EAST)), bottom = tap(PAD(SOUTH));
    assert(right & BIT(SHIELD_BASH) && right & BIT(HORSE_SPEED) && right & BIT(RUNE) && right & BIT(CYCLE_GO));
    assert(!(right & BIT(0)));
    assert(bottom & BIT(0) && !(bottom & (BIT(SHIELD_BASH) | BIT(HORSE_SPEED) | BIT(RUNE) | BIT(CYCLE_GO))));
    play_reset();
}

// The hybrid Xbox layout (game's Swap jump and cancel on; Interact on A, Cancel on B, Shield bash on B, its factory
// button): guarding and pressing B is Cancel and Shield bash, never Lower shield
static void hybrid_guard_and_b(void) {
    play_reset();
    play_swap(true);
    act_set(BIND_DEV_PAD, 0, SOUTH), act_set(BIND_DEV_PAD, CANCEL, EAST), act_set(BIND_DEV_PAD, SHIELD_BASH, EAST);
    uint64_t b = tap(PAD(PADB_LTRIGGER) | PAD(EAST));
    assert(b & BIT(SHIELD_BASH) && b & BIT(CANCEL));
    assert(!(b & (BIT(LOWER_SHIELD) | BIT(SPRINT) | BIT(DISMOUNT) | BIT(CYCLE_BRAKE))));
    uint64_t a = tap(PAD(SOUTH));  // Interact, and Jump where the game's swap puts it
    assert(a & BIT(0) && a & BIT(JUMP) && !(a & BIT(SHIELD_BASH)));
    play_reset();
}

// Sprint on its own button, Cancel on another: Sprint's press must not cancel (let go of a wall, close the paraglider)
static void sprint_does_not_cancel_elsewhere(void) {
    play_reset();
    play_swap(true);
    act_set(BIND_DEV_PAD, SPRINT, NORTH), act_set(BIND_DEV_PAD, LOWER_SHIELD, NORTH), act_set(BIND_DEV_PAD, CANCEL, EAST);
    uint64_t y = tap(PAD(NORTH));
    assert(y & BIT(SPRINT) && y & BIT(LOWER_SHIELD));
    assert(!(y & BIT(CANCEL)));
    assert(tap(PAD(EAST)) & BIT(CANCEL));
    play_reset();
}

// #1468: Sprint alone moved to L3. Its press still puts the weapon away (Lower shield), as B does on the Switch.
static void a_moved_sprint_puts_the_weapon_away(void) {
    play_reset();
    act_set(BIND_DEV_PAD, SPRINT, SDL_GAMEPAD_BUTTON_LEFT_STICK);
    uint64_t l3 = tap(PAD(SDL_GAMEPAD_BUTTON_LEFT_STICK));
    assert(l3 & BIT(SPRINT) && l3 & BIT(LOWER_SHIELD));
    assert(!(l3 & (BIT(CANCEL) | BIT(DISMOUNT) | BIT(CYCLE_BRAKE))));  // the rest of the B family stays on B
    uint64_t b = tap(PAD(SOUTH));
    assert(b & BIT(CANCEL) && b & BIT(DISMOUNT) && !(b & BIT(LOWER_SHIELD)) && !(b & BIT(SPRINT)));
    // Sprint unbound on the keyboard: Lower shield keeps its own key there (Left Shift) rather than following into none
    act_set(BIND_DEV_KEY, SPRINT, ACT_NONE);
    key_down[SDL_SCANCODE_LSHIFT] = 1;
    uint64_t shift = tap(0);
    key_down[SDL_SCANCODE_LSHIFT] = 0;
    assert(shift & BIT(LOWER_SHIELD) && act_effective(BIND_DEV_KEY, LOWER_SHIELD, NULL) == SDL_SCANCODE_LSHIFT);
    // Lower shield on a button of its own no longer follows Sprint (on that device), and the follow survives a reload
    act_set(BIND_DEV_PAD, LOWER_SHIELD, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    assert(tap(PAD(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) & BIT(LOWER_SHIELD));
    play_reset();
}

// #1970: Jump and Attack exchanged on their own rows. Guarding, one press is Jump and Dodge or Attack, never both; Dodge,
// Crouch step, Paraglider and Water spin attack go with their own of the two until they have a binding of their own.
static void jump_and_attack_exchanged_alone(void) {
    enum { CROUCH_STEP = 10, DODGE = 11, PARAGLIDER = 19, SPIN = 36 };
    const int west = SDL_GAMEPAD_BUTTON_WEST;
    const uint64_t jumps = BIT(JUMP) | BIT(CROUCH_STEP) | BIT(DODGE) | BIT(PARAGLIDER), attacks = BIT(ATTACK) | BIT(SPIN);
    int how;
    for (int swap = 0; swap < 2; swap++) {
        play_reset();
        play_swap(swap);
        act_set(BIND_DEV_PAD, JUMP, west), act_set(BIND_DEV_PAD, ATTACK, NORTH);
        uint64_t w = tap(PAD(PADB_LTRIGGER) | PAD(west)), n = tap(PAD(PADB_LTRIGGER) | PAD(NORTH));
        assert((w & (jumps | attacks)) == jumps && (n & (jumps | attacks)) == attacks);
        assert(act_effective(BIND_DEV_PAD, DODGE, &how) == west && how == 2);
        assert(act_effective(BIND_DEV_PAD, SPIN, &how) == NORTH && how == 2);
    }
    act_set(BIND_DEV_PAD, DODGE, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    assert(!(tap(PAD(west)) & BIT(DODGE)) && tap(PAD(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) & BIT(DODGE));
    // Jump moved and its old button free: they stay on it
    play_reset();
    act_set(BIND_DEV_PAD, JUMP, SDL_GAMEPAD_BUTTON_LEFT_STICK);
    uint64_t n = tap(PAD(NORTH));
    assert(n & BIT(DODGE) && n & BIT(PARAGLIDER) && !(n & (BIT(JUMP) | BIT(ATTACK))));
    assert(act_effective(BIND_DEV_PAD, DODGE, &how) == NORTH && how == 1);
    // The keyboard the same way, and the controller's own stay
    play_reset();
    const int jump = g_act_key[JUMP], attack = g_act_key[ATTACK];
    act_set(BIND_DEV_KEY, JUMP, attack), act_set(BIND_DEV_KEY, ATTACK, jump);
    assert(act_effective(BIND_DEV_KEY, DODGE, &how) == attack && how == 2);
    assert(act_effective(BIND_DEV_PAD, DODGE, &how) == NORTH && how == 1 && tap(PAD(NORTH)) & BIT(DODGE));
    play_reset();
}

// Confirm button at Bottom, then the game's Swap jump and cancel: Jump stays reachable (#1492 swaps between the
// buttons the two families are on now)
static void swap_ab_then_the_games_swap_keeps_jump(void) {
    play_reset();
    bind_confirm_at(true);
    play_swap(true);
    assert(tap(PAD(EAST)) & BIT(JUMP));
    assert(tap(PAD(NORTH)) & BIT(SPRINT));
    play_reset();
}

// While the host's copy of the game's swap lags (read twice a second), Cancel's own button must not jump
static void a_stale_swap_copy(void) {
    play_reset();
    act_set(BIND_DEV_PAD, CANCEL, EAST);
    game_swap = true, act_jump_swap(false);
    assert(!(tap(PAD(EAST)) & BIT(JUMP)));  // (Cancel answers from its own binding and presses no Switch bit)
    play_reset();
}

// Jump on Interact's button by its second binding: a conversation's answer must not jump (P4)
static void a_secondary_on_interacts_button(void) {
    play_reset();
    act_set(BIND_DEV_PAD, JUMP, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER), act_set2(BIND_DEV_PAD, JUMP, EAST);
    dialogue_up = true, cam_live = false;
    assert(!(tap(PAD(EAST)) & BIT(JUMP)));
    dialogue_up = false, cam_live = true, now += 300;
    // ... and Jump left at its factory binding, on Interact's button through the game's swap: the game answers it, and
    // the prompt still has the button
    play_reset();
    play_swap(true);
    act_set(BIND_DEV_PAD, 0, SOUTH);
    dialogue_up = true, cam_live = false;
    uint64_t talk = tap(PAD(SOUTH));
    assert(talk & BIT(0) && !(talk & BIT(JUMP)));
    dialogue_up = false, cam_live = true, now += 300;
    assert(tap(PAD(SOUTH)) & BIT(JUMP));  // the conversation over: the button jumps again
    play_reset();
}

// The prompts' characters stand for what the actions answer to now. With the game's swap it draws B for Jump; with
// Interact on A and Cancel on B (the hybrid), the B character shows Jump's button, the A character Interact's, and the
// X character, Sprint's family split between Y (Sprint) and B (Cancel), shows Cancel's.
static void prompt_characters_follow_the_actions(void) {
    play_reset();
    play_swap(true);
    act_set(BIND_DEV_PAD, 0, SOUTH), act_set(BIND_DEV_PAD, CANCEL, EAST);
    assert(act_prompt_host(BIND_DEV_PAD, BIND_B) == SOUTH);  // Jump, where the game's swap puts it
    assert(act_prompt_host(BIND_DEV_PAD, BIND_A) == SOUTH);  // Interact (Shield bash and the rest stay on the right)
    assert(act_prompt_host(BIND_DEV_PAD, BIND_X) == EAST);   // Cancel
    int how;
    assert(act_effective(BIND_DEV_PAD, JUMP, &how) == SOUTH && how == 1);
    assert(act_effective(BIND_DEV_PAD, SHIELD_BASH, &how) == EAST && how == 1);
    assert(act_effective(BIND_DEV_PAD, CANCEL, &how) == EAST && how == 0);
    act_set(BIND_DEV_PAD, SPRINT, SDL_GAMEPAD_BUTTON_LEFT_STICK);
    assert(act_effective(BIND_DEV_PAD, LOWER_SHIELD, &how) == SDL_GAMEPAD_BUTTON_LEFT_STICK && how == 2);
    // The shoulder buttons and the stick clicks too: ZR shows Bow's key, L Aim rune's while Pet horse has another
    play_reset();
    act_set(BIND_DEV_KEY, 18, SDL_SCANCODE_V), act_set(BIND_DEV_KEY, 27, SDL_SCANCODE_N);
    assert(act_prompt_host(BIND_DEV_KEY, BIND_ZR) == SDL_SCANCODE_V);
    assert(act_prompt_host(BIND_DEV_KEY, BIND_ZL) == BIND_MOUSE + SDL_BUTTON_RIGHT);
    assert(act_prompt_host(BIND_DEV_KEY, BIND_L) == SDL_SCANCODE_Q);
    assert(act_prompt_host(BIND_DEV_KEY, BIND_PLUS) == -1);
    play_reset();
}

// The keyboard is never swapped: with the game's Swap jump and cancel on, Space still jumps and Left Shift sprints
static void the_keyboard_keeps_its_keys_under_the_swap(void) {
    play_reset();
    play_swap(true);
    key_down[SDL_SCANCODE_SPACE] = 1;
    uint64_t space = tap(0);
    key_down[SDL_SCANCODE_SPACE] = 0, key_down[SDL_SCANCODE_LSHIFT] = 1;
    uint64_t shift = tap(0);
    key_down[SDL_SCANCODE_LSHIFT] = 0;
    assert(space & BIT(JUMP) && !(space & BIT(SPRINT)));
    assert(shift & BIT(SPRINT) && !(shift & BIT(JUMP)));
    play_reset();
}

// A reset forgets which actions were set: the hidden lock-on check (29) follows a Guard rebound after a reset on
// either device (#1057), now that act_set(ACT_FOLLOW) clears the explicit mark instead of setting it
static void a_reset_forgets_explicit_bindings(void) {
    play_reset();
    for (int dev = 0; dev < 2; dev++) {
        bind_reset(dev);
        act_set(dev, 13, dev == BIND_DEV_PAD ? SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER : SDL_SCANCODE_G);
    }
    host(0, 0, 1u << SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    poll_actions(true);
    assert(hold(29) == 1);
    host(0, 0, 0);
    key_down[SDL_SCANCODE_G] = 1;
    host(0, 0, 0);
    poll_actions(true);
    assert(hold(29) == 1);
    key_down[SDL_SCANCODE_G] = 0;
    host(0, 0, 0);
    play_reset();
}

// A layout saved and loaded again does the same
static void the_hybrid_survives_a_reload(void) {
    play_reset();
    play_swap(true);
    act_set(BIND_DEV_PAD, 0, SOUTH), act_set(BIND_DEV_PAD, CANCEL, EAST), act_set(BIND_DEV_PAD, SHIELD_BASH, EAST);
    uint32_t presses[] = {PAD(SOUTH), PAD(EAST), PAD(NORTH), PAD(PADB_LTRIGGER) | PAD(EAST)};
    uint64_t before[4];
    for (int i = 0; i < 4; i++) before[i] = tap(presses[i]);
    FILE *f = tmpfile();
    assert(f);
    bind_settings_save(f);
    rewind(f);
    reset_bindings();
    char line[256];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strstr(line, " = ");
        if (!eq) continue;
        *eq = 0;
        bind_settings_load(line, eq + 3);
    }
    fclose(f);
    poll_actions(true);
    for (int i = 0; i < 4; i++) assert(tap(presses[i]) == before[i]);
    play_reset();
}

// Hidden actions on A / B / X (1, 4, 6, 7, 8, 16, 20, 30) are never moved by the Controls page or bind_move_whole:
// with all visible face actions rebound (e.g. Xbox A/B and X/Y swapped), pressing the old Nintendo physical positions
// must not leak raw Switch A / B / X bits through act_game_buttons.
static void hidden_actions_do_not_leak_factory_face_buttons(void) {
    play_reset();
    const int west = SDL_GAMEPAD_BUTTON_WEST;
    assert(bind_move_whole(BIND_DEV_PAD, BIND_A, SOUTH) == BIND_B);
    assert(bind_move_whole(BIND_DEV_PAD, BIND_X, west) == BIND_Y);
    assert(g_bind_pad[BIND_A] == SOUTH && g_bind_pad[BIND_B] == EAST && g_bind_pad[BIND_X] == west &&
           g_bind_pad[BIND_Y] == NORTH);
    assert((act_game_buttons(0, NULL, PAD(NORTH)) & (1ull << BIND_X)) == 0);
    assert((act_game_buttons(0, NULL, PAD(SOUTH)) & (1ull << BIND_B)) == 0);
    assert((act_game_buttons(0, NULL, PAD(EAST)) & (1ull << BIND_A)) == 0);
    play_reset();
}

// A cutscene's Skip is X, read from the button itself: the button its prompt shows presses it (fill_state gives the game
// act_gameplay_buttons there), with the whole button moved and with Jump moved on its own. No other face button does.
static void a_cutscene_skips_with_the_button_its_prompt_shows(void) {
    static const int face[] = {SOUTH, EAST, SDL_GAMEPAD_BUTTON_WEST, NORTH};
    for (int layout = 0; layout < 3; layout++) {
        play_reset();
        int want = NORTH;
        if (layout == 1) bind_move_whole(BIND_DEV_PAD, BIND_X, want = SDL_GAMEPAD_BUTTON_WEST);
        if (layout == 2) act_set(BIND_DEV_PAD, JUMP, want = SDL_GAMEPAD_BUTTON_WEST);
        assert(act_prompt_host(BIND_DEV_PAD, BIND_X) == want);
        for (int i = 0; i < 4; i++)
            assert((act_gameplay_buttons(0, NULL, PAD(face[i])) >> BIND_X & 1) == (face[i] == want));
    }
    play_reset();
}

// With every action of A / B / X / Y moved (Xbox's places), none is left at its factory binding to press the button, which
// the game also reads by itself (the scope's Place pin, #1829): the moved button presses it, and only it.
static void a_button_with_all_its_actions_moved_is_still_pressed(void) {
    const int west = SDL_GAMEPAD_BUTTON_WEST;
    const uint64_t faces = 1ull << BIND_A | 1ull << BIND_B | 1ull << BIND_X | 1ull << BIND_Y;
    play_reset();
    assert(bind_move_whole(BIND_DEV_PAD, BIND_A, SOUTH) == BIND_B);
    assert(bind_move_whole(BIND_DEV_PAD, BIND_X, west) == BIND_Y);
    assert((act_game_buttons(0, NULL, PAD(SOUTH)) & faces) == 1ull << BIND_A);
    assert((act_game_buttons(0, NULL, PAD(EAST)) & faces) == 1ull << BIND_B);
    assert((act_game_buttons(0, NULL, PAD(west)) & faces) == 1ull << BIND_X);
    assert((act_game_buttons(0, NULL, PAD(NORTH)) & faces) == 1ull << BIND_Y);
    // (Interact moved on its own: the other actions on A keep it where they are)
    play_reset();
    act_set(BIND_DEV_PAD, 0, west);
    assert(!(act_game_buttons(0, NULL, PAD(west)) & 1ull << BIND_A));
    assert(act_game_buttons(0, NULL, PAD(EAST)) & 1ull << BIND_A);
    // (in the scope A is where its prompt shows it, and Attack, on that button too, leaves the press to the prompt)
    dialogue_up = true, cam_live = false;
    tap(0);
    assert((act_scope_buttons(0, NULL, PAD(west)) & faces) == 1ull << BIND_A);
    assert(!(act_scope_buttons(0, NULL, PAD(EAST)) & faces));
    dialogue_up = false, cam_live = true, now += 300;
    play_reset();
}

// A window takes A from Interact's button and from Menu: confirm: act_window_confirm is the one its base doesn't read
// (a talk reads the Switch layer, an item's window act_gameplay_buttons), unless it is that window's cancel (#1874).
static void a_window_takes_both_confirm_buttons_but_never_its_cancel(void) {
    static const int face[] = {SOUTH, EAST, SDL_GAMEPAD_BUTTON_WEST, NORTH};
    const int west = SDL_GAMEPAD_BUTTON_WEST;
    for (int layout = 0; layout < 6; layout++) {
        for (int swap = 0; swap < 2; swap++) {
            play_reset();
            game_swap = swap;
            act_jump_swap(game_swap);
            if (layout == 1) bind_confirm_at(true);
            if (layout == 2) act_set(BIND_DEV_PAD, 0, west);
            if (layout == 3) act_set(BIND_DEV_PAD, 0, SOUTH);   // (Menu: back is there)
            if (layout == 4) act_set(BIND_DEV_PAD, 0, west), act_set(BIND_DEV_PAD, CANCEL, EAST);  // (Menu: confirm is there)
            if (layout == 5) act_set2(BIND_DEV_PAD, 0, west);
            for (int i = 0; i < 4; i++) {
                const uint32_t p = PAD(face[i]);
                const uint64_t layer = (uint64_t)(g_bind_pad[BIND_A] == face[i]) << BIND_A | (uint64_t)(g_bind_pad[BIND_B] == face[i]) << BIND_B;
                const uint64_t item = act_gameplay_buttons(0, NULL, p);
                const bool t = act_window_confirm(true, NULL, p), w = act_window_confirm(false, NULL, p);
                assert(!(t && layer >> BIND_B & 1) && !(w && item >> BIND_B & 1));
                const bool talk = t || (layer >> BIND_A & 1), window = w || (item >> BIND_A & 1);
                if (layout < 2) {  // (default, Confirm button at Bottom: exactly what they answered to)
                    assert(talk == (layer >> BIND_A & 1) && window == (item >> BIND_A & 1));
                    assert(talk == window);
                }
                if (layout == 2 || layout == 5) assert(talk == (face[i] == west || face[i] == EAST) && window == talk);
                if (layout == 3) assert(talk == (face[i] == EAST) && window == (face[i] == SOUTH || face[i] == EAST));
                if (layout == 4 && !swap) assert(talk == (face[i] == west || face[i] == EAST) && window == (face[i] == west));
            }
        }
    }
    game_swap = false;
    act_jump_swap(false);
    // (the keyboard, on its own bindings)
    play_reset();
    act_set(BIND_DEV_KEY, 0, SDL_SCANCODE_K);
    key_down[SDL_SCANCODE_K] = 1;
    assert(act_window_confirm(true, held, 0) && !act_window_confirm(false, held, 0));
    key_down[SDL_SCANCODE_K] = 0, key_down[g_bind_key[BIND_A]] = 1;
    assert(act_window_confirm(false, held, 0) && !act_window_confirm(true, held, 0));
    key_down[g_bind_key[BIND_A]] = 0;
    play_reset();
}

// Any layout of the page's face button actions over the four face buttons, with the game's Swap jump and cancel and
// without: A, B, X and Y can each be pressed (what reads the button itself, #1829), and a press still does the actions
// the page shows on it and no other, so the button given for the first never does an action a second time (#1835).
static void any_layout_presses_every_button_and_no_other_action(void) {
    static const int face[] = {SOUTH, EAST, SDL_GAMEPAD_BUTTON_WEST, NORTH};
    const uint64_t faces = 1ull << BIND_A | 1ull << BIND_B | 1ull << BIND_X | 1ull << BIND_Y;
    unsigned seed = 1829;
    for (int n = 0; n < 4000; n++) {
        play_reset();
        game_swap = n & 1;
        act_jump_swap(game_swap);
        const int few = n % 3;  // (a few actions moved, about half, or all of them)
        for (int id = 0; id < ACT_COUNT; id++) {
            const int slot = act_switch_button(id);
            if (act_hidden(id) || slot < BIND_A || slot > BIND_Y) continue;
            seed = seed * 1103515245u + 12345u;
            const unsigned r = seed >> 16;
            if (few == 2 || r % (few ? 2 : 8) == 0) act_set(BIND_DEV_PAD, id, face[r >> 4 & 3]);
        }
        uint64_t pressed = 0;
        for (int i = 0; i < 4; i++) {
            pressed |= act_game_buttons(0, NULL, PAD(face[i])) & faces;
            play_pad(0);
            const uint64_t seen = play_pad(PAD(face[i]));
            for (int id = 0; id < ACT_COUNT; id++) {
                const int slot = act_switch_button(id);
                if (act_hidden(id) || slot < BIND_A || slot > BIND_Y) continue;
                assert((seen >> id & 1) == (act_effective(BIND_DEV_PAD, id, NULL) == face[i]));
            }
        }
        assert(pressed == faces);
    }
    game_swap = false;
    act_jump_swap(false);
    play_reset();
}


// Mouse bow aiming holds Bow and Cancel as actions: with one on a key of its own the game no longer reads its button
// (#1947). An action at its factory binding stays the button's.
static void a_bow_held_by_the_mouse_reaches_a_moved_action(void) {
    const int bow = 18, cancel = 14;
    play_reset();
    act_added(1ull << bow);
    poll_actions(true);
    assert(hold(bow) == -1 && hold(cancel) == -1);
    act_set(BIND_DEV_KEY, bow, SDL_SCANCODE_V);
    act_set(BIND_DEV_KEY, cancel, SDL_SCANCODE_X);
    poll_actions(true);
    assert(hold(bow) == 1 && trig(bow) == 1 && hold(cancel) == 0);
    act_added(1ull << bow | 1ull << cancel);
    poll_actions(true);
    assert(hold(bow) == 1 && trig(bow) == 0 && hold(cancel) == 1 && trig(cancel) == 1);
    act_added(0);
    poll_actions(true);
    assert(hold(bow) == 0 && hold(cancel) == 0);
    act_added(1ull << bow);
    poll_actions(false);
    assert(hold(bow) == -1);  // (a menu: the Switch layer)
    act_added(0);
    play_reset();
}

// A made-up HUD at an address of the game's: the screen manager's list with DoCommand_00 alone, its panes N_InOut_00 and
// N_A_00 (no other group, no label) as the layout file has them, visible and opaque. +0xfe: 0 not shown, 2 up.
#define HUD_AT 0x7100000000ull
static uint8_t *hud_mem;
static void hud_pane(unsigned at, unsigned parent, const char *name) {
    uint8_t *p = hud_mem + at;
    p[0x58] = 1, p[0x5a] = 255;
    strcpy((char *)p + 0xb8, name);
    *(uint64_t *)(p + 0x28) = HUD_AT + at + 0x20;  // (no children: the list's head)
    if (!parent) return;
    *(uint64_t *)(p + 0x10) = HUD_AT + parent + 0x20;  // (its only child: back to the head)
    *(uint64_t *)(hud_mem + parent + 0x28) = HUD_AT + at + 8;
}
static void hud_shown(int state) { hud_mem[0x200 + 0xfe] = (uint8_t)state; }
static void hud_make(void) {
    if (!hud_mem) {
#ifdef _WIN32
        hud_mem = VirtualAlloc((void *)(uintptr_t)HUD_AT, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        hud_mem = mmap((void *)(uintptr_t)HUD_AT, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
#endif
        assert((uintptr_t)hud_mem == HUD_AT);
    }
    *(uint64_t *)hud_mem = HUD_AT + 0x40;                                             // the manager
    *(uint32_t *)(hud_mem + 0x40 + 0x28) = 1, *(uint64_t *)(hud_mem + 0x40 + 0x30) = HUD_AT + 0x100;  // its list
    *(uint64_t *)(hud_mem + 0x100) = HUD_AT + 0x200;
    strcpy((char *)hud_mem + 0x400, "DoCommand_00");
    *(uint64_t *)(hud_mem + 0x200 + 0xd0) = HUD_AT + 0x400;
    *(uint64_t *)(hud_mem + 0x200 + 0x30) = HUD_AT + 0x500, *(uint64_t *)(hud_mem + 0x500 + 0x18) = HUD_AT + 0x800;  // its layout, the root pane
    hud_pane(0x800, 0, "RootPane");
    hud_pane(0xa00, 0x800, "N_InOut_00");
    hud_pane(0xc00, 0xa00, "N_A_00");
    g_site.screen_mgr = HUD_AT;
    hud_shown(0);
}
static void hud_gone(void) { g_site.screen_mgr = 0, now += 300, poll_actions(true); }

// Sprint on Interact's button right after a load, before any prompt has been up: the HUD's panes are visible in memory
// and nothing is on screen, so the button sprints. With the prompt up it is the prompt's.
static void a_prompt_not_shown_yet_takes_no_button(void) {
    play_reset();
    act_set(BIND_DEV_PAD, 0, SOUTH);
    hud_make();
    now += 300, play_pad(0), now += 16;
    assert(play_pad(PAD(SOUTH)) & BIT(SPRINT));
    now += 16, assert(play_pad(PAD(SOUTH)) & BIT(SPRINT));
    now += 16, play_pad(0);
    hud_shown(2);
    now += 16, play_pad(0), now += 16;
    uint64_t press = play_pad(PAD(SOUTH));
    assert(press & BIT(0) && !(press & BIT(SPRINT)));
    now += 16, play_pad(0), hud_gone();
    play_reset();
}

// #733: Interact and Sprint on one button. Held since before the prompt appeared, Sprint goes on through the prompt and
// after it; let go and pressed again with the prompt up, or pressed with it already up, the press is Interact's alone.
// Sprint at its factory binding, which the game reads from the button, and moved (or on a second button), which
// rt_act_query answers. On the keyboard too.
static uint64_t play_key(bool down) {
    key_down[SDL_SCANCODE_F] = down;
    return play_pad(0);
}
static uint64_t press_shared(int dev, int button, bool down) {
    now += 16;
    return dev == BIND_DEV_KEY ? play_key(down) : play_pad(down ? PAD(button) : 0);
}
static void a_held_sprint_goes_on_past_a_prompt(void) {
    // 0 Sprint's own button, 1 both moved, 2 Sprint's second binding, 3 a key, 4 as 0 with a key of its own for Sprint
    for (int way = 0; way < 5; way++) {
        const int dev = way == 3 ? BIND_DEV_KEY : BIND_DEV_PAD, button = way == 0 || way == 4 ? SOUTH : NORTH;
        play_reset();
        hud_make();
        act_set(dev, 0, way == 3 ? SDL_SCANCODE_F : button);
        if (way == 1 || way == 3) act_set(dev, SPRINT, way == 3 ? SDL_SCANCODE_F : button);
        if (way == 2) act_set2(BIND_DEV_PAD, SPRINT, button);
        if (way == 4) act_set(BIND_DEV_KEY, SPRINT, SDL_SCANCODE_J);
        now += 300, press_shared(dev, button, false);
        const uint64_t before = press_shared(dev, button, true);  // (all it holds, Cancel too: no action sees a new press)
        assert(before & BIT(SPRINT) && press_shared(dev, button, true) == before);
        hud_shown(2);
        for (int i = 0; i < 40; i++) assert(press_shared(dev, button, true) == before);
        hud_shown(0);
        for (int i = 0; i < 40; i++) assert(press_shared(dev, button, true) == before);

        hud_shown(2);  // a new press with the prompt up: Interact's, however long it is held
        press_shared(dev, button, true), press_shared(dev, button, false);
        for (int i = 0; i < 40; i++) {
            uint64_t seen = press_shared(dev, button, true);
            assert(seen & BIT(0) && !(seen & BIT(SPRINT)));
        }
        hud_shown(0);  // the prompt gone and its moment over: the button sprints
        for (int i = 0; i < 20; i++) press_shared(dev, button, true);
        assert(press_shared(dev, button, true) & BIT(SPRINT));

        press_shared(dev, button, false), now += 300;  // a conversation takes a held Sprint as well
        press_shared(dev, button, true), press_shared(dev, button, true);
        dialogue_up = true, cam_live = false;
        press_shared(dev, button, true);
        assert(!(press_shared(dev, button, true) & BIT(SPRINT)));
        dialogue_up = false, cam_live = true;
        press_shared(dev, button, false), hud_gone();
    }
    play_reset();
}
// The ledge prompt (D1658) on a binding of its own: Interact's query answers from it while the HUD shows those words, and
// only then. The words here are made up.
static const uint16_t WORDS[] = {'G', 'o', ' ', 'u', 'n', 'd', 'e', 'r', 0}, OTHER[] = {'W', 'a', 'v', 'e', 0};
static void hud_words(const uint16_t *words) {
    hud_pane(0xe00, 0xc00, "T_GuideA_01");
    *(uint64_t *)(hud_mem + 0xe00 + 0xe0) = HUD_AT + 0x1000;
    for (int i = 0; i == 0 || words[i - 1]; i++) ((uint16_t *)(hud_mem + 0x1000))[i] = words[i];
}
static void hud_new(const uint16_t *words) {  // (rebuilt: the earlier tests' has no label, and its panes are remembered)
    hud_gone(), hud_make(), hud_words(words), hud_shown(2);
    hud_mem[0x400] = 0, act_a_prompt_label(), hud_mem[0x400] = 'D';
}
static void climb_down_has_a_binding_of_its_own(void) {
    const int KEY = SDL_SCANCODE_H, LB = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    enum { UNBOUND, UNKNOWN, OTHER_WORDS, ON };
    for (int moved = 0; moved < 2; moved++)  // Interact at its factory binding, then on another button
        for (int way = UNBOUND; way <= ON; way++) {
            play_reset(), hud_new(way == OTHER_WORDS ? OTHER : WORDS);
            const int interact = moved ? SOUTH : EAST;
            if (moved) act_set(BIND_DEV_PAD, 0, SOUTH);
            act_climb_label(way == UNKNOWN ? 0 : act_label_hash(WORDS));
            assert(!act_climb_bound());
            if (way != UNBOUND) act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, LB), act_set(BIND_DEV_KEY, ACT_CLIMB_DOWN, KEY);
            assert(act_climb_bound() == (way != UNBOUND));
            // Interact answers, unless the prompt is known to be this one and has its own binding
            play_pad(0), now += 16;
            const uint64_t by_interact = play_pad(PAD(interact));
            assert(!!(by_interact & BIT(0)) == (way != ON));
            if (way != ON) assert(hold(0) == (moved ? 1 : -1) && trig(0) == (moved ? 1 : -1));
            else assert(!hold(0) && !trig(0));
            now += 16, play_pad(0), now += 16;
            const uint64_t by_row = play_pad(PAD(LB));
            assert(!!(by_row & BIT(0)) == (way == ON));
            if (way == ON) {
                assert(trig(0) == 1);
                now += 16, play_pad(PAD(LB));
                assert(hold(0) == 1 && trig(0) == 0);  // (one press)
                now += 16, play_pad(0), now += 16;
                key_down[KEY] = 1, play_pad(0);
                assert(hold(0) == 1 && trig(0) == 1);
                key_down[KEY] = 0;
                // Interact held as the prompt goes: nothing until it is let go, then as always
                now += 16, play_pad(PAD(interact)), hud_shown(0);
                for (int i = 0; i < 40; i++) now += 16, play_pad(PAD(interact)), assert(!hold(0) && !trig(0));
                now += 16, play_pad(0), now += 16;
                assert(play_pad(PAD(interact)) & BIT(0));
                now += 16, play_pad(0), now += 16;
                assert(!(play_pad(PAD(LB)) & BIT(0)));  // (no prompt: its binding does nothing)
                // another prompt is Interact's
                hud_words(OTHER), hud_shown(2), now += 16, play_pad(0), now += 16;
                assert(play_pad(PAD(interact)) & BIT(0));
                now += 16, play_pad(0), now += 16;
                assert(!(play_pad(PAD(LB)) & BIT(0)));
            }
            hud_shown(0), now += 300, play_pad(0), now += 16;
        }

    // On Jump's button, Jump at its factory binding: the press is the prompt's, and Jump's again once it has gone
    play_reset(), hud_new(WORDS);
    act_climb_label(act_label_hash(WORDS));
    act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, NORTH);
    play_pad(0), now += 16;
    uint64_t seen = play_pad(PAD(NORTH));
    assert(seen & BIT(0) && !(seen & BIT(JUMP)));
    hud_shown(0), now += 16;
    assert(!(play_pad(PAD(NORTH)) & (BIT(0) | BIT(JUMP))));
    now += 16, play_pad(0), now += 300, play_pad(0), now += 16;
    assert(play_pad(PAD(NORTH)) & BIT(JUMP));
    // ... and Interact moved onto Jump's button: another prompt has that button again
    act_set(BIND_DEV_PAD, 0, NORTH), act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, LB);
    now += 16, play_pad(0), hud_words(WORDS), hud_shown(2), now += 16, play_pad(0);
    hud_words(OTHER), now += 16, play_pad(0), now += 16;
    seen = play_pad(PAD(NORTH));
    assert(seen & BIT(0) && !(seen & BIT(JUMP)));

    // Bound on one device only: Interact goes on answering the prompt on the other
    for (int dev = 0; dev < 2; dev++) {
        const bool pad = dev == 0;
        play_reset(), hud_new(WORDS);
        act_set(pad ? BIND_DEV_PAD : BIND_DEV_KEY, ACT_CLIMB_DOWN, pad ? LB : KEY);
        play_pad(0), now += 16;
        assert(act_climb_prompt() && !!(play_pad(PAD(EAST)) & BIT(0)) == !pad);
        now += 16, play_pad(0), now += 16;
        key_down[SDL_SCANCODE_E] = 1;
        assert(!!(play_pad(0) & BIT(0)) == pad);
        key_down[SDL_SCANCODE_E] = 0, now += 16, play_pad(0), now += 16;
        key_down[KEY] = 1;
        assert(!!(play_pad(pad ? PAD(LB) : 0) & BIT(0)));
        key_down[KEY] = 0, hud_shown(0), now += 300, play_pad(0), now += 16;
    }

    // On the button of each action in turn, bound there: with the prompt up the press is the prompt's and no other action's
    // on the page, unless the game itself has that action on A too; with no prompt, that action's as always
    for (int id = 1; id < ACT_COUNT; id++) {
        if (act_hidden(id)) continue;
        const int b = SDL_GAMEPAD_BUTTON_MISC1;
        play_reset(), hud_new(WORDS);
        act_set(BIND_DEV_PAD, id, b), act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, b);
        play_pad(0), now += 16;
        uint64_t got = play_pad(PAD(b));
        assert(got & BIT(0));
        if (act_switch_button(id) != BIND_A) assert(!(got & BIT(id)));
        hud_shown(0), now += 16, play_pad(0), now += 300, play_pad(0), now += 16;
        got = play_pad(PAD(b));
        assert(got & BIT(id) && !(got & BIT(0)));
        now += 16, play_pad(0), now += 300;
    }

    // Its row on the Controls pages: every id once, this one after Interact, and what the pages show and set
    play_reset();
    uint64_t rows = 0;
    for (int row = 0; row <= ACT_COUNT; row++) rows |= 1ull << act_row(row);
    assert(rows == (1ull << (ACT_COUNT + 1)) - 1 && act_row(0) == 0 && act_row(1) == ACT_CLIMB_DOWN && act_row(2) == 1);
    const int slot = BIND_ACTION + ACT_CLIMB_DOWN;
    int how;
    assert(bind_slot_is_action(slot) && !bind_slot_is_action(slot + 1) && !act_hidden(ACT_CLIMB_DOWN));
    assert(!strcmp(bind_input_name(slot), act_name(ACT_CLIMB_DOWN)));
    assert(act_is_default(ACT_CLIMB_DOWN) && bind_actions_follow());
    assert(act_effective(BIND_DEV_PAD, ACT_CLIMB_DOWN, &how) == ACT_NONE && how == 1);
    bind_capture_begin(BIND_DEV_ANY, slot);
    SDL_Event press = {.gbutton = {.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN, .button = LB, .down = true}};
    assert(bind_capture_event(&press) && !bind_capture_active(NULL, NULL, NULL));
    assert(act_effective(BIND_DEV_PAD, ACT_CLIMB_DOWN, &how) == LB && how == 0 && !act_is_default(ACT_CLIMB_DOWN));
    assert(act_bound(BIND_DEV_PAD, ACT_CLIMB_DOWN, false) == LB && act_bound(BIND_DEV_KEY, ACT_CLIMB_DOWN, false) == ACT_NONE);
    assert(!bind_is_default_slot(BIND_DEV_PAD, slot) && bind_is_default_slot(BIND_DEV_KEY, slot) && !bind_actions_follow());
    for (int id = 0; id < ACT_COUNT; id++) assert(act_is_default(id));
    bind_move_whole(BIND_DEV_PAD, BIND_L, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);  // (the Simple mode: it moves with its button)
    assert(act_bound(BIND_DEV_PAD, ACT_CLIMB_DOWN, false) == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    bind_actions_follow_now();
    assert(!act_climb_bound() && bind_actions_follow());
    act_set2(BIND_DEV_KEY, ACT_CLIMB_DOWN, KEY), bind_reset_slot(slot);
    assert(!act_climb_bound());

    // Saved and read again; a reset clears it
    play_reset(), hud_gone();
    act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, ACT_NONE);
    assert(!act_climb_bound());
    char *saved = save_bindings();
    assert(!strstr(saved, "_41 = "));  // (not bound: not a word in the file)
    free(saved);
    act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, LB), act_set2(BIND_DEV_KEY, ACT_CLIMB_DOWN, KEY);
    saved = save_bindings();
    assert(strstr(saved, "act_pad_41 = lshoulder\n") && strstr(saved, "act_key2_41 = H\n"));
    bind_reset(BIND_DEV_PAD);
    assert(act_climb_bound() && !bind_is_default(BIND_DEV_KEY) && bind_is_default(BIND_DEV_PAD));
    bind_reset(BIND_DEV_KEY);
    assert(!act_climb_bound() && bind_is_default(BIND_DEV_KEY));
    char *text = strdup(saved);  // (load_bindings cuts it up)
    load_bindings(text);
    char *again = save_bindings();
    assert(act_climb_bound() && !strcmp(saved, again));
    free(saved), free(text), free(again);
    act_reset();
    assert(!act_climb_bound());
    act_climb_label(0);
    play_reset();
}

int main(void) {
    static const uint32_t k_masks_190[ACT_COUNT] = {
        0x1, 0x2, 0x8, 0x10, 0x8, 0x1, 0x8, 0x2, 0x8, 0x2, 0x8, 0x8, 0x2, 0x4, 0x2, 0x40, 0x1, 0x80, 0x20, 0x8, 0x2,
        0x10000, 0x20000, 0x10000, 0x20000, 0x2, 0x1, 0x2000, 0x4000, 0x4, 0x2, 0x4000, 0x4000, 0x2000, 0x1, 0x20000,
        0x10, 0x20000, 0x1, 0x2, 0x2000};
    memcpy(masks, k_masks_190, sizeof masks);
    act_masks(masks);
    defaults_are_untouched();
    the_switch_button_comes_from_the_game_table();
    swapped_jump_sprint_masks_keep_keyboard_bindings();
    cleared_keyboard_keeps_the_swapped_controller();
    unbound_keyboard_actions_keep_the_swapped_controller();
    swapped_sprint_on_l3_does_not_jump();
    a_moved_cancel_stops_the_throw_on_its_new_button();
    a_bound_action_follows_its_key();
    a_press_is_not_lost_when_nobody_asked();
    a_press_nobody_asked_about_expires();
    menus_use_the_switch_layer();
    two_actions_share_a_key();
    the_default_side_keeps_its_factory_binding();
    a_pad_only_override_uses_both_host_sides();
    capture_and_settings();
    migration_and_independent_defaults();
    schema_migration_is_one_time();
    captures_allow_shared_action_inputs();
    host_pad_slots();
    swap_ab_sets_the_xbox_convention();
    names_and_groups();
    a_conversation_answer_does_not_jump();
    guard_rebind_updates_hidden_lock_on();
    a_reset_leaves_the_hidden_lock_on_check_following_guard();
    bow_and_guard_swapped_on_mouse_and_key_leaves_lock_on_on_the_guard_key();
    a_moved_menu_input_leaves_its_actions();
    a_moved_menu_tab_leaves_guard_in_play();
    crouch_and_scope_require_a_hold_while_guarding();
    clear_keyboard_leaves_controller_intact();
    a_whole_button_takes_its_actions();
    moving_interact_leaves_the_other_a_actions();
    hybrid_guard_and_b();
    sprint_does_not_cancel_elsewhere();
    a_moved_sprint_puts_the_weapon_away();
    jump_and_attack_exchanged_alone();
    swap_ab_then_the_games_swap_keeps_jump();
    a_stale_swap_copy();
    a_secondary_on_interacts_button();
    the_keyboard_keeps_its_keys_under_the_swap();
    the_hybrid_survives_a_reload();
    a_reset_forgets_explicit_bindings();
    prompt_characters_follow_the_actions();
    hidden_actions_do_not_leak_factory_face_buttons();
    a_cutscene_skips_with_the_button_its_prompt_shows();
    a_button_with_all_its_actions_moved_is_still_pressed();
    a_window_takes_both_confirm_buttons_but_never_its_cancel();
    a_bow_held_by_the_mouse_reaches_a_moved_action();
    any_layout_presses_every_button_and_no_other_action();
    a_prompt_not_shown_yet_takes_no_button();
    a_held_sprint_goes_on_past_a_prompt();
    climb_down_has_a_binding_of_its_own();
    puts("action bindings: default fallthrough, custom host bindings, schema migration, held / pressed, menus, shared keys, pad capture, contexts, A / B swap, reset and ini passed");
    return 0;
}
