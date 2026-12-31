// Controls > Confirm button (discussion #1658): one row for what four controls said until 0.7.3: the button "Swap A and
// B", "Swap A and B in game menus", "Xbox menu confirm/back" and "HUD button layout". It keeps nothing of its own: it is
// read from the bindings and the settings of those four, which savagewind.ini still has.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { CONFIRM_RIGHT, CONFIRM_BOTTOM, CONFIRM_CUSTOM, CONFIRM_COUNT };

// The row's value for one combination. play: CONFIRM_*, from the controller's bindings (bind_confirm); layout:
// BUTTON_LAYOUT_*; layout_drawn: the HUD goes by it (glyphs_hud_layout_drawn), not by the bindings. Custom: the four
// don't say the same.
int confirm_button_of(int play, bool own_menus, bool game_menus, int layout, bool layout_drawn);
// The HUD button layout to keep once the row is at Right or Bottom
int confirm_button_layout(bool bottom, int layout);

int confirm_button(void);          // now
void confirm_button_set(int to);   // CONFIRM_RIGHT or CONFIRM_BOTTOM; Custom can only be left

#ifdef __cplusplus
}
#endif
