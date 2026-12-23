// Whether the equipment durability numbers are on screen (pc_cursor.c). The option Show Equipment Durability says how the
// inventory and the choice of equipment to replace open; the Durability button shows or hides the numbers in them, with
// the option on or off (#1838). What the button did lasts until the menu closes.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { DURABILITY_VIEW_GAP = 8 };  // game frames without the menu after which it is another opening
typedef struct {
    bool shown, option, opened;
    uint64_t frame;
} DurabilityView;

// Every game frame a menu with the numbers is open (the game thread).
static inline void durability_view_frame(DurabilityView *v, uint64_t frame, bool option) {
    if (!v->opened || frame - v->frame > DURABILITY_VIEW_GAP || option != v->option)  // (opened, or the option changed)
        __atomic_store_n(&v->shown, option, __ATOMIC_RELAXED);
    v->opened = true;
    v->option = option;
    v->frame = frame;
}
// The button (the UI thread, only while the menu is open).
static inline void durability_view_toggle(DurabilityView *v) { __atomic_xor_fetch((uint8_t *)&v->shown, 1, __ATOMIC_RELAXED); }
static inline bool durability_view_shown(const DurabilityView *v) { return __atomic_load_n(&v->shown, __ATOMIC_RELAXED); }
