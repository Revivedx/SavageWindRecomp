// The interactive map's strip: see map_strip.h
#include <SDL3/SDL.h>
#include <math.h>

#include "map_strip.h"
#include "rt.h"

#define FRESH_NS 120000000ull  // the map is up while it was drawn this recently

static SDL_SpinLock strip_lock;
static StripView strip_view;
static uint64_t strip_drawn;  // when, 0: never
static bool shown;
static int chosen, over = -1, pressed = -1;
static unsigned switched;

static bool up_now(void) { return strip_drawn && plat_now_ns() - strip_drawn < FRESH_NS && !strip_view.busy; }
static int at_now(float x, float y) {
    if (!up_now()) return -1;
    if (strip_view.prompt[2] > strip_view.prompt[0] && x >= strip_view.prompt[0] && x <= strip_view.prompt[2] && y >= strip_view.prompt[1] && y <= strip_view.prompt[3])
        return STRIP_PROMPT;
    if (!shown || strip_view.step <= 0 || fabsf(y - strip_view.y) > strip_view.step * .5f) return -1;
    int i = (int)floorf((x - strip_view.x) / strip_view.step + .5f);
    return i >= 0 && i < STRIP_ITEMS ? i : -1;
}
static void act_now(StripAct a) {
    if (a == STRIP_OPEN) shown = !shown;
    else if (!shown || !strip_view.ready) return;
    else if (a == STRIP_SWITCH) switched ^= 1u << chosen;
    else chosen = (chosen + (a == STRIP_NEXT ? 1 : STRIP_ITEMS - 1)) % STRIP_ITEMS;
}

#define LOCKED(type, expr) SDL_LockSpinlock(&strip_lock); type r = (expr); SDL_UnlockSpinlock(&strip_lock); return r
bool map_strip_open(void) { LOCKED(bool, shown); }
bool map_strip_up(void) { LOCKED(bool, up_now()); }
bool map_strip_live(void) { LOCKED(bool, shown && up_now()); }
int map_strip_chosen(void) { LOCKED(int, chosen); }
int map_strip_at(float x, float y) { LOCKED(int, at_now(x, y)); }
int map_strip_over(void) { LOCKED(int, up_now() ? over : -1); }

void map_strip_frame(const StripView *v) {
    uint64_t now = plat_now_ns();
    SDL_LockSpinlock(&strip_lock);
    strip_view = *v;
    strip_drawn = now;
    SDL_UnlockSpinlock(&strip_lock);
}
unsigned map_strip_switched(void) {
    SDL_LockSpinlock(&strip_lock);
    unsigned r = switched;
    switched = 0;
    SDL_UnlockSpinlock(&strip_lock);
    return r;
}
void map_strip_act(StripAct a) {
    SDL_LockSpinlock(&strip_lock);
    act_now(a);
    SDL_UnlockSpinlock(&strip_lock);
}
void map_strip_pointer(float x, float y) {
    SDL_LockSpinlock(&strip_lock);
    int was = over;
    over = at_now(x, y);
    // (entered, not rested on: the keys can choose another one with the pointer left there)
    if (over != was && over >= 0 && over < STRIP_ITEMS) chosen = over;
    SDL_UnlockSpinlock(&strip_lock);
}
bool map_strip_click(bool down, float x, float y) {
    SDL_LockSpinlock(&strip_lock);
    int at = at_now(x, y), was = pressed;
    bool mine = down ? at >= 0 : was >= 0;
    pressed = down ? at : -1;
    if (!down && was >= 0 && at == was) {
        if (at < STRIP_ITEMS) chosen = at;
        act_now(at == STRIP_PROMPT ? STRIP_OPEN : STRIP_SWITCH);
    }
    SDL_UnlockSpinlock(&strip_lock);
    return mine;
}
void map_strip_drop(void) {
    SDL_LockSpinlock(&strip_lock);
    pressed = -1;
    SDL_UnlockSpinlock(&strip_lock);
}
