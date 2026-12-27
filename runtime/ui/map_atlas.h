// Cheats > Interactive map (runtime/ui/map_atlas.mm), and what it shares with the hints on the map (runtime/ui/menu.mm)
#pragma once
#include "imgui.h"
#include "../collectibles.h"

// A frame with the game's map up and the option on. ready: the records have been read
void map_atlas_draw(ImGuiIO &io, const CollectMapView &v, bool ready);
// It is open: D-pad Up is its own then, not the light beacons'
bool map_atlas_open(void);
float map_atlas_prompt_room(void);  // what its first prompt took on the bar, for another one beside it

// (runtime/ui/menu.mm)
ImU32 collect_col(int r, int g, int b, float a);
void collect_haze(ImDrawList *dl, ImVec2 a, ImVec2 b, float feather, ImU32 col);
ImFont *collect_font(const char *text, ImFont *fallback);  // (fallback null: the menu's font)
float collect_text(ImDrawList *dl, ImFont *font, float size, ImVec2 pos, ImU32 col, ImU32 glow, float glow_r,
                   const char *text, float slant = .18f);
void collect_leaf(ImDrawList *dl, ImVec2 c, float s, ImU32 col);
void collect_temple(ImDrawList *dl, ImVec2 c, float s, ImU32 col);
void collect_boss(ImDrawList *dl, ImVec2 c, float s, ImU32 col);
void collect_chest(ImDrawList *dl, ImVec2 c, float s, ImU32 col);
void collect_check(ImDrawList *dl, ImVec2 c, float s, ImU32 col, float w);
// key: the name of a key or button to show instead of icon. lit: the pointer is over it. box: where it is on the screen
float collect_prompt(ImDrawList *dl, const CollectMapView &v, float cx, float cy, float s, float u, const char *label, int bind,
                     const char *icon, float right, const char *key = nullptr, bool lit = false, ImVec4 *box = nullptr);
void collect_panel(ImDrawList *dl, int region, const CollectCounts &c, float x, float y, float u, float alpha,
                   const bool shown[COLLECT_KINDS]);  // (of shown, the Koroks, shrines, mini-bosses and chests)
