#pragma once
#include <stdbool.h>
#include <SDL3/SDL.h>
#include "cpu.h"
typedef struct { float x, y, alpha; int current, maximum; } DurabilityLabel;
enum { DURABILITY_LABELS = 60 };  // (the inventory's three pages)
int inventory_durability(DurabilityLabel *labels);
// A screen of the game was just drawn: if it has numbers, they are put where its tiles are now
void inventory_durability_drawn(Cpu *c, uint64_t screen);
// The numbers go with the picture they were made for: `sent` when the game hands over a picture (its number for that
// picture), `taken` when that picture is about to be shown
unsigned inventory_durability_sent(void);
void inventory_durability_taken(unsigned picture);
bool inventory_durability_quick(void);
bool inventory_durability_active(void);
bool inventory_durability_prompt(void);
void inventory_durability_toggle(void);
bool input_durability_down(void);
bool pc_cursor_enabled(void);
bool pc_cursor_active(void);
bool pc_cursor_preview_active(void);
bool pc_cursor_event(const SDL_Event *e);
void pc_cursor_window(SDL_Window *window);
void pc_cursor_frame(void);
void rt_pc_button_group(Cpu *c);
void rt_pc_cursor_manager(Cpu *c, uint64_t activate, uint64_t bounds);
uint64_t pc_cursor_buttons(uint64_t buttons);
int pc_cursor_page_stick(void);  // the wheel in the Album and the Compendium: 1 right, -1 left, 0 at rest
bool pc_cursor_hover_box(float box[4]);
bool pc_cursor_hover_pressed(void);
bool pc_cursor_map_navigation(void);
bool pc_cursor_sensor_active(void);
bool pc_cursor_hide_system(void);
bool pc_cursor_rotate_drag(void);  // left button held in the inventory's Rotate mode: the mouse turns Link (#346)
int rt_pc_map_focus(Cpu *c, int position);

void pc_cursor_options_page_changed(void);
void pc_cursor_options_tick(uint64_t screen);

void pc_cursor_options_focus(uint64_t screen, uint64_t row, unsigned kind);
