// Controls > Letters on this controller (#807, #1969), with made-up controllers: an Xbox-lettered one in Switch mode
// that sends its buttons by place and one that sends them by letter, a genuine Pro Controller nobody touched the row for,
// two alike, one that goes and comes back, and the settings file.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "confirm_button.h"
#include "game_sites.h"
#include "input_bind.h"
#include "settings.h"

#define check(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

GameSites g_site;
Settings g_settings;
bool glyphs_hud_layout_drawn(void) { return false; }
static int family;
int input_pad_family(void) { return family; }
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }
bool input_toggle_sprint_action(bool held) { return held; }
bool settings_steam_deck(void) { return false; }
bool framepace_dialogue_ui(void) { return false; }
bool input_cam_live(void) { return false; }
uint64_t rt_log_bytes;
void rt_log_capped(void) {}

enum { SOUTH = SDL_GAMEPAD_BUTTON_SOUTH, EAST = SDL_GAMEPAD_BUTTON_EAST, WEST = SDL_GAMEPAD_BUTTON_WEST,
       NORTH = SDL_GAMEPAD_BUTTON_NORTH };

typedef struct { SDL_JoystickID id; SDL_Gamepad *pad; } Pad;
static Pad attach(int vendor, int product, const char *name) {
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = 6, d.nbuttons = 15;
    d.vendor_id = (Uint16)vendor, d.product_id = (Uint16)product, d.name = name;
    Pad p = {SDL_AttachVirtualJoystick(&d), NULL};
    check(p.id);
    p.pad = SDL_OpenGamepad(p.id);
    check(p.pad);
    bind_pad_connected();
    bind_pad_letters_update();
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    return p;
}
static void detach(Pad *p) {
    SDL_CloseGamepad(p->pad);
    check(SDL_DetachVirtualJoystick(p->id));
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
}
// Sends raw button `raw`; the event goes the way of the window's loop. The button that arrived, or -1 when it was taken.
static int send(const Pad *p, int raw, bool down) {
    check(SDL_SetJoystickVirtualButton(SDL_GetGamepadJoystick(p->pad), raw, down));
    SDL_UpdateJoysticks();
    int got = -2;
    for (SDL_Event e; SDL_PollEvent(&e);)
        if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
            check(got == -2 && e.gbutton.down == down);
            got = bind_capture_event(&e) ? -1 : e.gbutton.button;
        }
    return got;
}
static int press(const Pad *p, int raw) {
    int got = send(p, raw, true);
    if (got >= 0) check(SDL_GetGamepadButton(p->pad, (SDL_GamepadButton)got));  // (the state says the same)
    check(send(p, raw, false) == (got == -1 ? raw : got) || got == -1);
    bind_pad_letters_update();
    return got;
}
static void order(const Pad *p, int s, int e, int w, int n) {
    check(press(p, SOUTH) == s && press(p, EAST) == e && press(p, WEST) == w && press(p, NORTH) == n);
}
static int fam(const Pad *p) {
    return bind_pad_family(SDL_GetGamepadType(p->pad), SDL_GetGamepadVendor(p->pad), SDL_GetGamepadProduct(p->pad),
                           SDL_GetGamepadName(p->pad), false);
}
static void saved(char *out, size_t n) {
    FILE *f = tmpfile();
    check(f);
    bind_settings_save(f);
    rewind(f);
    out[fread(out, 1, n - 1, f)] = 0;
    fclose(f);
}
static void load(const char *text) {
    char line[128], key[64], val[64];
    for (const char *p = text; *p; p += strcspn(p, "\n") + 1) {
        snprintf(line, sizeof line, "%.*s", (int)strcspn(p, "\n"), p);
        if (sscanf(line, "%63s = %63[^\n]", key, val) == 2) check(bind_settings_load(key, val));
    }
}

int main(void) {
    static char before[8192], text[8192];
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    check(SDL_Init(SDL_INIT_GAMEPAD | SDL_INIT_EVENTS));

    // An old file with bindings of the player's: read and saved again, the same lines and none of ours
    const char *old = "act_schema = 2\nact_pad_2 = west\nact_pad_3 = north\nbind_pad_a = south\nbind_pad_b = east\nbind_pad2_zl = lpaddle1\n";
    load(old);
    saved(before, sizeof before);
    check(!strcmp(before, old));

    // A genuine Pro Controller, the row untouched: every button as it comes, Nintendo's letters, SDL's mapping not touched
    Pad pro = attach(0x057e, 0x2009, "Pro Controller");
    char *map = SDL_GetGamepadMapping(pro.pad);
    order(&pro, SOUTH, EAST, WEST, NORTH);
    check(fam(&pro) == 0);
    bind_pad_connected();
    check(bind_pad_letters_update());
    char *map2 = SDL_GetGamepadMapping(pro.pad);
    check(!strcmp(map, map2));
    SDL_free(map2);
    saved(text, sizeof text);
    check(!strcmp(text, before));

    // Xbox letters, sent by place: the names change, the buttons don't. Another model's press isn't taken for it
    Pad other = attach(0x045e, 0x02ea, "Xbox Controller");
    int ms;
    bind_pad_letters_choose(0x057e, 0x2009, PAD_LETTERS_XBOX);
    check(bind_pad_letters_asking(&ms) == PAD_LETTERS_XBOX && ms > 0);
    check(fam(&pro) == 0);  // (not before the press)
    check(press(&other, EAST) == -1 && press(&pro, WEST) == -1 && bind_pad_letters_asking(NULL));
    check(press(&pro, SOUTH) == -1 && !bind_pad_letters_asking(NULL));
    order(&pro, SOUTH, EAST, WEST, NORTH);
    check(fam(&pro) == 1);

    // Sent by letter (the bottom button arrives as Nintendo's A, the right one): all four go to their places
    bind_pad_letters_choose(0x057e, 0x2009, PAD_LETTERS_XBOX);
    check(press(&pro, EAST) == -1);
    order(&pro, EAST, SOUTH, NORTH, WEST);
    check(press(&pro, SDL_GAMEPAD_BUTTON_START) == SDL_GAMEPAD_BUTTON_START);
    order(&other, SOUTH, EAST, WEST, NORTH);
    // asked again, the same press gives the same answer
    bind_pad_letters_choose(0x057e, 0x2009, PAD_LETTERS_NINTENDO);
    check(press(&pro, EAST) == -1 && fam(&pro) == 0);
    order(&pro, EAST, SOUTH, NORTH, WEST);
    bind_pad_letters_choose(0x057e, 0x2009, PAD_LETTERS_XBOX);
    check(press(&pro, EAST) == -1);

    // Two alike share it, and one that goes and comes back isn't exchanged twice
    Pad twin = attach(0x057e, 0x2009, "Pro Controller");
    order(&twin, EAST, SOUTH, NORTH, WEST);
    detach(&pro);
    pro = attach(0x057e, 0x2009, "Pro Controller");
    order(&pro, EAST, SOUTH, NORTH, WEST);

    // The file: the entry comes with it, and is all that is new in it
    saved(text, sizeof text);
    check(strstr(text, "pad_057e_2009_letters = xbox\npad_057e_2009_by_letter = 1\n"));
    check(strlen(text) == strlen(before) + strlen("pad_057e_2009_letters = xbox\npad_057e_2009_by_letter = 1\n"));

    // Automatic with a button held: it waits for the release, so no button stays down
    check(send(&pro, SOUTH, true) == EAST);
    bind_pad_letters_choose(0x057e, 0x2009, PAD_LETTERS_AUTO);
    bind_pad_letters_update();
    check(send(&pro, SOUTH, false) == EAST);
    bind_pad_letters_update();
    order(&pro, SOUTH, EAST, WEST, NORTH);
    order(&twin, SOUTH, EAST, WEST, NORTH);
    map2 = SDL_GetGamepadMapping(pro.pad);
    check(!strncmp(map, map2, (size_t)(strstr(map, "platform:") - map)));  // (after that SDL adds the name's checksum)
    check(fam(&pro) == 0);
    saved(text, sizeof text);
    check(!strcmp(text, before));

    // Read from a file at the start, the controller connected before or after
    load("pad_057e_2009_letters = xbox\npad_057e_2009_by_letter = 1\n");
    bind_pad_letters_update();
    order(&pro, EAST, SOUTH, NORTH, WEST);
    check(fam(&pro) == 1);

    // Confirm button names places on the controller: with its letters told, this one's bottom button (which it sends as
    // Nintendo's A, `EAST`) confirms at Bottom and goes back at Right. Telling them again moves no binding.
    for (int i = 0; i < 2; i++) {
        confirm_button_set(CONFIRM_BOTTOM);
        check(press(&pro, EAST) == g_bind_pad[BIND_A] && press(&pro, SOUTH) == g_bind_pad[BIND_B]);
        check(g_act_pad[0] == g_bind_pad[BIND_A]);  // (Interact)
        bind_pad_letters_choose(0x057e, 0x2009, i ? PAD_LETTERS_XBOX : PAD_LETTERS_NINTENDO);
        check(press(&pro, EAST) == -1 && confirm_button() == CONFIRM_BOTTOM);
        check(press(&pro, EAST) == g_bind_pad[BIND_A]);
        confirm_button_set(CONFIRM_RIGHT);
        check(press(&pro, SOUTH) == g_bind_pad[BIND_A] && press(&pro, EAST) == g_bind_pad[BIND_B]);
        check(confirm_button() == CONFIRM_RIGHT);
    }

    // Escape leaves it as it was
    bind_pad_letters_choose(0x045e, 0x02ea, PAD_LETTERS_NINTENDO);
    SDL_Event esc = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_ESCAPE}};
    check(bind_capture_event(&esc) && !bind_pad_letters_asking(NULL) && !bind_pad_letters(0x045e, 0x02ea));

    // The page's controller: the one used last while it is connected
    bind_pad_note(other.id);
    check(bind_pad_current() == other.id);
    detach(&other);
    check(bind_pad_current() == twin.id || bind_pad_current() == pro.id);
    SDL_free(map);
    SDL_Quit();
    puts("PASS: letters on a controller");
    return 0;
}
