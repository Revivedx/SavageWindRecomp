#pragma once
#include "imgui.h"

// Copies only the needed bitmap glyphs from the player's own Font_EU archive
// into ImGui's atlas. No game font data is shipped or written to disk.
// scale: 2 to 4, the letters drawn again that much larger as Sharper text draws the
// game's (cache_dir: where it keeps their outlines, NULL: nowhere); 1: the game's texels.
void quick_hint_fonts_load(ImFontAtlas *atlas, ImFont **text, ImFont **buttons, int scale = 1, const char *cache_dir = nullptr);
// The letters loaded last were only enlarged, their outlines still being made, and are drawn from them now: load again
bool quick_hint_fonts_ready(void);
// Other button icons (keys for a controller's, or back): the few icons drawn again in the atlas as it is, whose texture
// then has to be made again. false: load the fonts again instead.
bool quick_hint_icons_redraw(ImFontAtlas *atlas);

// The same, for other overlays: each fonts[i] (a font of Font_EU, e.g. "Caption_00.bffnt") with the characters in
// chars only, into out[i] (NULL: not there). Their glyphs' pixels go in with game_fonts_fill, once every font is in the
// atlas (it builds it).
void game_fonts_add(ImFontAtlas *atlas, const char *const *fonts, int n, const unsigned *chars, int nchars, ImFont **out);
void game_fonts_fill(ImFontAtlas *atlas);
