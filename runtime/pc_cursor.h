#pragma once
#include <stdbool.h>
#include <SDL3/SDL.h>
#include "cpu.h"
typedef struct { float x, y; int current, maximum; } DurabilityLabel;
int inventory_durability(DurabilityLabel *labels);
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
