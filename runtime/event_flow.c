// The event flows the game loads (event_flow.h), and Options > Gameplay > Skip fast travel animation (#1263).
//
// A fast travel is two flows: Demo005_0 where Link leaves (the camera pulls back, he dissolves, then the scene change)
// and Demo005_1 where he arrives (he is hidden, the light comes down, he appears, the music comes back). With the
// option on the first goes to the scene change as soon as Link has stopped, and the second keeps only what hands the
// game back: the camera, the travel gate's own state, the sound. The entry for a cleared Divine Beast
// (ClearRemains) is part of the story and stays whole.
#include <stdatomic.h>
#include <stdio.h>

#include "event_flow.h"
#include "framepace.h"
#include "settings.h"

#define FLOW_END 0xffff
typedef struct { uint16_t event; const char *action; uint16_t next, skip; } Step;  // (action NULL: a join or a sub flow)
static const Step leave[] = {
    {8, "Demo_StopInAir", 26, 25},  // (26: the camera and the effect start; 25: off the horse, then the scene change)
    {14, "Demo_Unequip", 26, 25},
    {32, "Demo_PlayerWait", 26, 25},
    {34, "Demo_StopInAir", 26, 25},
};
static const Step arrive[] = {
    // (20 and 22 hide Link, make him see-through and bring him back in the light over 60 frames: skipped whole, as the
    // frames of that effect only count while the event lasts, and cut short he stays invisible)
    {25, "Demo_GameCamera", 20, 4},  // at a travel gate
    {4, "Demo_WarpOut", 5, 0},       // (the gate's own state, without the wait after it)
    {26, "Demo_GameCamera", 22, 23}, // anywhere else
};
static struct Travel {
    const char *name;
    const Step *steps;
    int count;
    _Atomic uint64_t file;  // as last loaded
    bool skipping;          // its steps are changed
    int frames;             // tries since it was loaded
} travel[2] = {{"Demo005_0", leave, sizeof leave / sizeof *leave}, {"Demo005_1", arrive, sizeof arrive / sizeof *arrive}};

// Every step as expected, or nothing is changed (another version's flow, or a mod's)
static bool travel_set(const struct Travel *t, bool skip) {
    const uint64_t chart = flow_chart_of(atomic_load(&t->file));
    if (!chart) return false;
    for (int i = 0; i < t->count; i++) {
        const Step *s = &t->steps[i];
        if (flow_next(chart, s->event) != (skip ? s->next : s->skip) ||
            (s->action ? !flow_is_action(chart, s->event, s->action) : LD8(flow_event(chart, s->event) + 8) == FLOW_ACTION)) return false;
    }
    for (int i = 0; i < t->count; i++)
        ST16(flow_event(chart, t->steps[i].event) + 0xa, skip ? t->steps[i].skip : t->steps[i].next);
    return true;
}

static int travel_hold;

// The flow Link leaves by stays loaded. The game binds its actors by walking it from the start, so one shortened at that
// time has no camera bound: put back whole later, it crashed at the camera's first action. It is only shortened from the
// map (or another page of the pause menu) until the loading screen, and whole the rest of the time.
static bool travel_leaving(void) {
    if (framepace_title_ui() || framepace_loading_ui()) return travel_hold = 0, false;
    if (framepace_menu_ui()) return travel_hold = 120, true;
    return travel_hold > 0 && (framepace_in_event() || --travel_hold > 0);  // (the map closes some frames before the travel starts)
}

// Skipping a scene, by hand or with Options > Gameplay > Skip cutscenes: the waits that Hestu's dance (Demo707_0) and the
// Great Fairies' upgrade (Demo029_0) still make once they are skipped (#610), up to two seconds of black screen. What
// they wait for is over by then: the new clothes have an event of their own that ends when they are on, and the game's
// own scene for the third upgrade has no such wait. Only while a scene is being skipped; the numbers come back when its
// event ends.
#define WAIT_SHORT 1
typedef struct { uint16_t event, frames; } Wait;
static const Wait fairy_waits[] = {{45, 60}, {89, 20}, {88, 16}, {50, 60}, {41, 30}};  // (upgrades 1, 2, 3, 4 and 4)
static const Wait hestu_waits[] = {{59, 20}, {69, 23}, {60, 55}};
static struct Waits {
    const char *name;
    const Wait *waits;
    int count;
    _Atomic uint64_t file;  // as last loaded
    atomic_bool shortened;
} waits[2] = {{"Demo029_0", fairy_waits, sizeof fairy_waits / sizeof *fairy_waits},
              {"Demo707_0", hestu_waits, sizeof hestu_waits / sizeof *hestu_waits}};

// Every wait as expected, or nothing is changed (another version's flow, a mod's, or the file is gone)
static bool waits_set(const struct Waits *w, bool shorter) {
    const uint64_t file = atomic_load(&w->file), chart = file ? flow_chart_of(file) : 0;
    uint64_t at[8];
    if (!chart) return false;
    for (int i = 0; i < w->count; i++)
        if (!flow_is_action(chart, w->waits[i].event, "Demo_WaitFrame") ||
            !(at[i] = flow_int(chart, w->waits[i].event, w->waits[i].frames, WAIT_SHORT))) return false;
    for (int i = 0; i < w->count; i++) ST32(at[i], shorter ? WAIT_SHORT : w->waits[i].frames);
    return true;
}

void event_waits_skipped(void) {
    for (int i = 0; i < 2; i++)
        if (!atomic_load(&waits[i].shortened) && waits_set(&waits[i], true)) {
            atomic_store(&waits[i].shortened, true);
            LOG("[skip] %s: its waits are shortened\n", waits[i].name);
        }
}

static void waits_back(void) {
    if (framepace_in_event()) return;
    for (int i = 0; i < 2; i++)
        if (atomic_exchange(&waits[i].shortened, false)) waits_set(&waits[i], false);
}

void fast_travel_frame(void) {
    waits_back();
    const bool leaving = travel_leaving();
    for (int i = 0; i < 2; i++) {
        struct Travel *t = &travel[i];
        // (the second is loaded for each arrival, and its memory is another file's after it: changed once, at its load)
        const bool skip = g_settings.skip_travel_anim && (i == 1 || leaving);
        if (!atomic_load(&t->file) || skip == t->skipping) continue;
        if (travel_set(t, skip)) {
            t->skipping = skip;
            if (skip) LOG("[travel] %s shortened\n", t->name);
        } else if (++t->frames > 600) {
            LOG("[travel] %s is not the flow expected: left as it is\n", t->name);
            atomic_store(&t->file, 0);
            continue;
        } else continue;
        t->frames = 0;
        if (i == 1) atomic_store(&t->file, 0);
    }
}

// Every event flow file, before its offsets become addresses (tools/patches.py _event_flow)
void rt_event_flow(Cpu *c) {
    const uint64_t file = c->x[0];
    if (!flow_range(file, 0x40) || LD32(file) != 0x56454642) return;  // BFEV
    const uint64_t at = file + LD32(file + 0x10);
    if (!flow_range(at, 64)) return;
    char name[64];
    snprintf(name, sizeof name, "%s", (const char *)(uintptr_t)at);
    for (int i = 0; i < 2; i++)
        if (!strcmp(name, travel[i].name)) {
            travel[i].skipping = false;
            travel[i].frames = 0;
            atomic_store(&travel[i].file, file);
        }
    for (int i = 0; i < 2; i++)
        if (!strcmp(name, waits[i].name)) {
            atomic_store(&waits[i].shortened, false);
            atomic_store(&waits[i].file, file);
        }
    quick_replace_flow(file, name);
}

RT_ON_RESET(event_flow_reset) {
    travel_hold = 0;
    for (int i = 0; i < 2; i++) atomic_store(&travel[i].file, 0), travel[i].skipping = false;
    for (int i = 0; i < 2; i++) atomic_store(&waits[i].file, 0), atomic_store(&waits[i].shortened, false);
}
