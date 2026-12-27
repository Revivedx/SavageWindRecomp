// Back + Start opens or closes the menu (menu.mm). The buttons of every controller count together, so a pair of
// Joy-Cons that shows as two controllers works, and one hold of both toggles the menu once: a controller that Windows
// lists twice, or a button that bounces, opened it and closed it again at once (#1831). It can toggle again when no
// controller holds either button.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { MENU_CHORD_BACK = 1, MENU_CHORD_START = 2, MENU_CHORD_PADS = 16 };
typedef struct {
    struct { uint32_t id; unsigned held; } pad[MENU_CHORD_PADS];
    bool done;  // this hold has toggled the menu
} MenuChord;

// A press or release of `button` (MENU_CHORD_*) on controller `id`; true: toggle the menu.
static inline bool menu_chord_button(MenuChord *c, uint32_t id, unsigned button, bool down) {
    int slot = -1;
    for (int i = 0; i < MENU_CHORD_PADS; i++)
        if (c->pad[i].held && c->pad[i].id == id) { slot = i; break; }
    for (int i = 0; slot < 0 && down && i < MENU_CHORD_PADS; i++)
        if (!c->pad[i].held) slot = i;
    if (slot >= 0) {
        c->pad[slot].id = id;
        if (down) c->pad[slot].held |= button;
        else c->pad[slot].held &= ~button;
    }
    unsigned all = 0;
    for (int i = 0; i < MENU_CHORD_PADS; i++) all |= c->pad[i].held;
    if (!all) c->done = false;
    if (!down || c->done || all != (MENU_CHORD_BACK | MENU_CHORD_START)) return false;
    return c->done = true;
}
// A controller that is gone holds nothing.
static inline void menu_chord_removed(MenuChord *c, uint32_t id) {
    menu_chord_button(c, id, MENU_CHORD_BACK | MENU_CHORD_START, false);
}
