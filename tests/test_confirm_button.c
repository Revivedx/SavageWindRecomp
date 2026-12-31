// Controls > Confirm button (discussion #1658): what it shows for every combination of the four controls it replaced, as
// an older savagewind.ini has them, that reading them changes nothing, and what choosing Right or Bottom does.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "confirm_button.h"
#include "game_sites.h"
#include "input_bind.h"
#include "settings.h"

#define check(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #c, what); exit(1); } } while (0)

GameSites g_site;
Settings g_settings;
static char what[256] = "";
static int family;  // (the controller's: 0 Nintendo, 1 Xbox)
int input_pad_family(void) { return family; }
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }
bool input_toggle_sprint_action(bool held) { return held; }
bool settings_steam_deck(void) { return false; }
bool framepace_dialogue_ui(void) { return false; }
bool input_cam_live(void) { return false; }
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
bool glyphs_hud_layout_drawn(void) {  // (runtime/nvn/glyphs.c)
    return g_settings.button_layout != BUTTON_LAYOUT_AUTO && !(g_settings.button_layout == BUTTON_LAYOUT_XBOX && family);
}

enum { SOUTH = SDL_GAMEPAD_BUTTON_SOUTH, EAST = SDL_GAMEPAD_BUTTON_EAST, WEST = SDL_GAMEPAD_BUTTON_WEST,
       NORTH = SDL_GAMEPAD_BUTTON_NORTH };
enum { INTERACT = 0, JUMP = 2, CANCEL = 14, DISMOUNT = 25 };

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
    bind_reset(BIND_DEV_PAD), bind_reset(BIND_DEV_KEY);
    for (const char *p = text; *p; p += strcspn(p, "\n") + 1) {
        snprintf(line, sizeof line, "%.*s", (int)strcspn(p, "\n"), p);
        if (sscanf(line, "%63s = %63[^\n]", key, val) == 2) check(bind_settings_load(key, val));
    }
}
static void agrees(bool bottom) {  // every place says it: play, both kinds of menus and the HUD
    check(g_bind_pad[BIND_A] == (bottom ? SOUTH : EAST) && g_bind_pad[BIND_B] == (bottom ? EAST : SOUTH));
    for (int id = 0; id < ACT_COUNT; id++) {
        const int sb = act_switch_button(id);
        if (sb == BIND_A) check(g_act_pad[id] != g_bind_pad[BIND_B]);
        if (sb == BIND_B) check(g_act_pad[id] != g_bind_pad[BIND_A]);
    }
    check(!g_settings.game_menu_swap_ab && !g_settings.menu_xbox_ab);
    check(confirm_button() == (bottom ? CONFIRM_BOTTOM : CONFIRM_RIGHT));
}

// The bindings an older version leaves in the file. Its "Swap A and B" wrote the two and every action on them.
static char swapped[4096];
static const struct { const char *name, *ini; int play; } k_binds[] = {
    {"factory", "", CONFIRM_RIGHT},
    {"the button", swapped, CONFIRM_BOTTOM},
    {"Cancel left behind (#934)", "act_schema = 2\nact_pad_14 = east\n", CONFIRM_CUSTOM},
    {"Interact and Cancel by hand", "act_schema = 2\nact_pad_0 = south\nact_pad_14 = east\n", CONFIRM_CUSTOM},
    {"Interact on X", "act_schema = 2\nact_pad_0 = north\n", CONFIRM_RIGHT},
    {"GameCube places", "act_schema = 2\nbind_pad_a = south\nbind_pad_b = west\nbind_pad_y = east\n", CONFIRM_CUSTOM},
    {"no back button", "act_schema = 2\nbind_pad_b = none\n", CONFIRM_CUSTOM},
};
// Where each HUD button layout draws confirm: east, south, or south with back elsewhere (GameCube)
static const int k_drawn[BUTTON_LAYOUT_COUNT] = {-1, CONFIRM_RIGHT, CONFIRM_BOTTOM, CONFIRM_BOTTOM, CONFIRM_RIGHT, CONFIRM_CUSTOM};

static void every_old_combination(void) {
    static char before[4096], after[4096];
    int shown[CONFIRM_COUNT] = {0};
    for (size_t b = 0; b < sizeof k_binds / sizeof *k_binds; b++)
        for (int n = 0; n < 2 * 2 * BUTTON_LAYOUT_COUNT * 2; n++) {
            const bool own = n & 1, game = n >> 1 & 1;
            const int layout = (n >> 2) % BUTTON_LAYOUT_COUNT;
            family = (n >> 2) / BUTTON_LAYOUT_COUNT;
            snprintf(what, sizeof what, "%s, menus %d, game menus %d, layout %d, family %d", k_binds[b].name, own, game, layout, family);
            for (int to = CONFIRM_RIGHT; to <= CONFIRM_BOTTOM; to++) {
                load(k_binds[b].ini);
                g_settings.menu_xbox_ab = own, g_settings.game_menu_swap_ab = game, g_settings.button_layout = layout;
                saved(before, sizeof before);

                // Each place on its own, as the older version played it
                const int play = k_binds[b].play;
                const int menus = own ? CONFIRM_BOTTOM : play;
                const int games = play == CONFIRM_CUSTOM ? play : game ? !play : play;
                const int hud = layout == BUTTON_LAYOUT_AUTO || (layout == BUTTON_LAYOUT_XBOX && family) ? play : k_drawn[layout];
                const int want = play == menus && play == games && play == hud ? play : CONFIRM_CUSTOM;
                check(confirm_button() == want);
                shown[want]++;

                // Reading it changes nothing, and neither does choosing Custom or what it is already at
                confirm_button_set(CONFIRM_CUSTOM);
                if (to == want) confirm_button_set(to);
                saved(after, sizeof after);
                check(!strcmp(before, after));
                check(g_settings.menu_xbox_ab == own && g_settings.game_menu_swap_ab == game && g_settings.button_layout == layout);

                if (to == want) continue;
                confirm_button_set(to);
                agrees(to == CONFIRM_BOTTOM);
            }
        }
    check(shown[CONFIRM_RIGHT] && shown[CONFIRM_BOTTOM] && shown[CONFIRM_CUSTOM]);
}

// There and back gives the same bindings, with the player's own on other buttons, a second one and the ledge prompt's
static void there_and_back(void) {
    static char before[4096], middle[4096], after[4096];
    strcpy(what, "there and back");
    family = 0;
    memset(&g_settings, 0, sizeof g_settings);
    load("act_schema = 2\nact_pad_2 = west\nact_pad_3 = north\nact_pad_25 = lstick\nbind_pad2_zl = lpaddle1\nbind_key_a = K\n");
    act_set2(BIND_DEV_PAD, INTERACT, SDL_GAMEPAD_BUTTON_LEFT_PADDLE2);
    act_set(BIND_DEV_PAD, ACT_CLIMB_DOWN, EAST);
    const int16_t keys = g_bind_key[BIND_A];
    saved(before, sizeof before);
    check(confirm_button() == CONFIRM_RIGHT);
    for (int i = 0; i < 2; i++) {
        confirm_button_set(CONFIRM_BOTTOM);
        agrees(true);
        check(g_act_pad[INTERACT] == SOUTH && g_act_pad[CANCEL] == EAST && act_bound(BIND_DEV_PAD, ACT_CLIMB_DOWN, false) == SOUTH);
        check(g_act_pad[JUMP] == WEST && g_act_pad[3] == NORTH && g_act_pad[DISMOUNT] == SDL_GAMEPAD_BUTTON_LEFT_STICK);
        check(g_act_pad2[INTERACT] == SDL_GAMEPAD_BUTTON_LEFT_PADDLE2 && g_bind_pad2[BIND_ZL] == SDL_GAMEPAD_BUTTON_LEFT_PADDLE1);
        check(g_bind_pad[BIND_X] == NORTH && g_bind_pad[BIND_Y] == WEST && g_bind_key[BIND_A] == keys);
        // the file it writes is read as the same choice
        saved(middle, sizeof middle);
        load(middle);
        agrees(true);
        confirm_button_set(CONFIRM_RIGHT);
        agrees(false);
        saved(after, sizeof after);
        check(!strcmp(before, after));
    }
}

// From buttons that are neither, the button in the way takes the place left free: none ends up on two, none is lost
static void from_other_buttons(void) {
    strcpy(what, "other buttons");
    for (int to = CONFIRM_RIGHT; to <= CONFIRM_BOTTOM; to++) {
        load("act_schema = 2\n");
        bind_move_whole(BIND_DEV_PAD, BIND_A, NORTH);  // (X's: X goes to the right button)
        check(confirm_button() == CONFIRM_CUSTOM);
        confirm_button_set(to);
        agrees(to == CONFIRM_BOTTOM);
        unsigned used = 0;
        for (int i = BIND_A; i <= BIND_Y; i++) used |= 1u << g_bind_pad[i];
        check(used == (1u << SOUTH | 1u << EAST | 1u << WEST | 1u << NORTH));
        check(g_bind_pad[BIND_Y] == WEST && g_bind_pad[BIND_X] == NORTH && g_act_pad[JUMP] == NORTH);
    }
}

// The HUD's X and Y stay where a layout chosen by hand drew them, where there is one that does
static void hud_layouts(void) {
    strcpy(what, "HUD layouts");
    static const int right[] = {BUTTON_LAYOUT_AUTO, BUTTON_LAYOUT_NINTENDO, BUTTON_LAYOUT_AUTO, BUTTON_LAYOUT_AUTO, BUTTON_LAYOUT_SWAP_XY, BUTTON_LAYOUT_AUTO};
    static const int bottom[] = {BUTTON_LAYOUT_AUTO, BUTTON_LAYOUT_AUTO, BUTTON_LAYOUT_SWAP_AB, BUTTON_LAYOUT_XBOX, BUTTON_LAYOUT_XBOX, BUTTON_LAYOUT_AUTO};
    for (int i = 0; i < BUTTON_LAYOUT_COUNT; i++)
        check(confirm_button_layout(false, i) == right[i] && confirm_button_layout(true, i) == bottom[i]);
}

int main(void) {
    // what "Swap A and B" of 0.7.3 leaves in the file: the two inputs and every action on either button
    bind_reset(BIND_DEV_PAD);
    size_t at = (size_t)snprintf(swapped, sizeof swapped, "act_schema = 2\nbind_pad_a = south\nbind_pad_b = east\n");
    for (int id = 0; id < ACT_COUNT; id++)
        if (g_act_pad[id] == EAST || g_act_pad[id] == SOUTH)
            at += (size_t)snprintf(swapped + at, sizeof swapped - at, "act_pad_%d = %s\n", id, g_act_pad[id] == EAST ? "south" : "east");
    every_old_combination();
    there_and_back();
    from_other_buttons();
    hud_layouts();
    puts("confirm button: ok");
    return 0;
}
