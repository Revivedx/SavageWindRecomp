// Controls > Confirm button: see confirm_button.h
#include "confirm_button.h"

#include "input_bind.h"
#include "nvn/glyphs.h"
#include "settings.h"

// Where a HUD button layout draws the button that confirms (glyphs_hud_positions)
static int layout_says(int layout) {
    switch (layout) {
    case BUTTON_LAYOUT_NINTENDO: case BUTTON_LAYOUT_SWAP_XY: return CONFIRM_RIGHT;
    case BUTTON_LAYOUT_SWAP_AB: case BUTTON_LAYOUT_XBOX: return CONFIRM_BOTTOM;
    default: return CONFIRM_CUSTOM;  // (GameCube: A at the bottom, B on the left)
    }
}

int confirm_button_of(int play, bool own_menus, bool game_menus, int layout, bool layout_drawn) {
    // "Xbox menu confirm/back" only ever adds to the bindings; "Swap A and B in game menus" swaps what they say
    if (play == CONFIRM_CUSTOM || game_menus || (own_menus && play != CONFIRM_BOTTOM)) return CONFIRM_CUSTOM;
    return !layout_drawn || layout_says(layout) == play ? play : CONFIRM_CUSTOM;
}

int confirm_button_layout(bool bottom, int layout) {
    if (layout_says(layout) == (bottom ? CONFIRM_BOTTOM : CONFIRM_RIGHT)) return layout;
    if (bottom && layout == BUTTON_LAYOUT_SWAP_XY) return BUTTON_LAYOUT_XBOX;  // (X and Y stay where they were drawn)
    return BUTTON_LAYOUT_AUTO;
}

int confirm_button(void) {
    return confirm_button_of(bind_confirm(), g_settings.menu_xbox_ab, g_settings.game_menu_swap_ab,
                             g_settings.button_layout, glyphs_hud_layout_drawn());
}

void confirm_button_set(int to) {
    if (to != CONFIRM_RIGHT && to != CONFIRM_BOTTOM) return;
    if (confirm_button() == to) return;
    bind_confirm_at(to == CONFIRM_BOTTOM);
    g_settings.menu_xbox_ab = g_settings.game_menu_swap_ab = false;
    g_settings.button_layout = confirm_button_layout(to == CONFIRM_BOTTOM, g_settings.button_layout);
}
