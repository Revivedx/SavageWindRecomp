// The interactive map's strip (Cheats > Interactive map, runtime/ui/map_atlas.mm): whether it is open, which kind is
// chosen, and what a key, a click or the pointer does to it. Three threads meet here: the render thread draws it and
// says where it is (map_strip_frame), the main thread brings keys and clicks (runtime/hle/input.c, pc_cursor.c), and the
// game thread asks what isn't the map's own (pc_cursor.c). No game, window or bindings needed: tests/test_pc_controls.c.
// Places are in the pointer's layout units (1280x720, centred, y up).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { STRIP_ITEMS = 9, STRIP_PROMPT = STRIP_ITEMS };  // (the kinds and, last, done / left; then the "Places" prompt)
typedef enum { STRIP_OPEN, STRIP_PREV, STRIP_NEXT, STRIP_SWITCH } StripAct;

// x, y: the first icon's centre; step: from one to the next. prompt: its box (left, bottom, right, top; none: right < left).
// ready: the places can be shown (else only opening and closing works). busy: the game has something of its own over the
// map (the stamps): nothing is the strip's meanwhile
typedef struct { float x, y, step, prompt[4]; bool ready, busy; } StripView;
void map_strip_frame(const StripView *v);  // each frame with the map up and the option on

bool map_strip_open(void);       // (also while the map isn't up: it comes back as it was left)
bool map_strip_up(void);         // the map is up with the option on and nothing over it: the opening key works
bool map_strip_live(void);       // ... and the strip is open: its keys and clicks are its own, not the map's
void map_strip_act(StripAct a);
int map_strip_chosen(void);      // 0 .. STRIP_ITEMS - 1
unsigned map_strip_switched(void);  // the items switched since the last call, a bit for each

int map_strip_at(float x, float y);       // what is there: an item, STRIP_PROMPT or -1 (the map's)
void map_strip_pointer(float x, float y); // the pointer moved there with no button held: an icon entered is chosen
int map_strip_over(void);                 // what it is over
// The left button. True: it is the strip's (down on an item or the prompt, and that press's release wherever it comes).
// It switches on the release, over the same thing it was pressed on.
bool map_strip_click(bool down, float x, float y);
void map_strip_drop(void);                // the press is lost (the window's focus left)

#ifdef __cplusplus
}
#endif
