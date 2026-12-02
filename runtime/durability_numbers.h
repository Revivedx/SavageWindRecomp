// Remaining durability as a percentage on the gear icons: the pouch's grid and the quick selector's row
// (runtime/durability_numbers.c reads the game at each UI draw, runtime/ui/durability_numbers.mm draws them).
//
// Read-only. Nothing of the game's state or rendering is changed: the game thread publishes a small snapshot while one
// of the two screens draws, and the overlay draws it in window pixels sized and placed from each icon's own live rect,
// so window resolution, aspect and the screens' own animations carry over with no setting of their own. Every other
// screen is left exactly as it was (nothing is published for it, and a snapshot goes stale when it stops drawing).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { DURA_KIND_NONE, DURA_KIND_POUCH, DURA_KIND_SELECTOR };
enum { DURA_CELLS_MAX = 21, DURA_OCCLUDE_MAX = 16 };

typedef struct {
    float x0, y0, x1, y1;  // the icon's rect in the layout's 1280x720 space, y up
    int points;            // remaining durability in hundredths (940: 9.4, 1700: 17)
} DurabilityCell;

typedef struct {
    int kind, count, occlude_count;
    float extra_y;   // the tall-window space the pause screen's layout is fitted with (nvn/output_scale.h)
    float clip[4];   // the part of the layout the cells are visible in (layout units, y up; empty: none)
    float occlude[DURA_OCCLUDE_MAX][4];  // active popup bounds over the grid (layout units, y up; drawn numbers skip them)
    uint8_t text_alpha;                   // 255 normally; dimmed to match a modal scrim (0 treated as 255)
    DurabilityCell cells[DURA_CELLS_MAX];
} DurabilitySnapshot;

// The game thread, at every UI layout draw (runtime/ui_layout.c rt_ui_draw_chain): publishes the pouch's or the
// selector's cells when that screen is the one drawing, and does nothing at all for any other screen.
void rt_durability_numbers_ui_draw(Cpu *c);
// Any thread: a consistent copy of the last snapshot; false when there is none, or when it is old.
bool durability_numbers_read(DurabilitySnapshot *out);
// Any thread: whether there is a snapshot worth drawing now (the option is on and a screen published just now).
bool durability_numbers_active(void);

#ifdef __cplusplus
}
#endif
