#pragma once
#include "imgui.h"

// The gear icons' durability percentages (runtime/durability_numbers.h): drawn over the game's picture while the pouch
// or the quick selector is up, in the game's own font from the player's files (menu.mm's hint font). Sized and placed
// from each icon's live rect, so the window's size, the screens' animations and the selector's focus scaling carry
// over. Nothing else is drawn, and no other screen is touched.
void durability_numbers_draw(const ImGuiIO &io, ImFont *font);
