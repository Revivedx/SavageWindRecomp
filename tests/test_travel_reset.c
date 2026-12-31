// The departure flow is loaded before the game binds its actors. Until a menu opens in this boot it must stay whole.
// And the waits of a scene that Skip cutscenes skips: short from the skip until its event ends, all of them or none.
#include "../runtime/hle.h"

static unsigned char arena[8192];
#undef GUEST_LO
#undef GUEST_HI
#define GUEST_LO ((uintptr_t)arena)
#define GUEST_HI (GUEST_LO + sizeof arena)
#include "../runtime/event_flow.c"

Settings g_settings = {.skip_travel_anim = true};
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
void quick_replace_flow(uint64_t file, const char *name) { (void)file; (void)name; }
static bool menu, loading, title, event;
bool framepace_menu_ui(void) { return menu; }
bool framepace_loading_ui(void) { return loading; }
bool framepace_title_ui(void) { return title; }
bool framepace_in_event(void) { return event; }

// Synthetic departure chart. Only the actions used by the skip option are present.
static uint64_t load_departure(void) {
    uint64_t file = GUEST_LO, list = file + 0x60, chart = file + 0x80;
    uint64_t actor = file + 0x100, names = file + 0x140, events = file + 0x300;
    memset(arena, 0, sizeof arena);
    ST32(file, 0x56454642);
    ST32(file + 0x10, 0x40);
    memcpy(arena + 0x40, "Demo005_0", sizeof "Demo005_0");
    ST64(file + 0x28, list);
    ST64(list, chart);
    ST32(chart, 0x4c465645);
    ST16(chart + 0x10, 1);
    ST16(chart + 0x16, 35);
    ST64(chart + 0x28, actor);
    ST64(chart + 0x30, events);
    ST64(actor + 0x18, names);
    if (travel[0].count > 4) abort();
    for (int i = 0; i < travel[0].count; i++) {
        const Step *s = &leave[i];
        uint64_t e = flow_event(chart, s->event), text = file + 0x200 + 0x40 * i;
        if (!e || !s->action || strlen(s->action) + 2 > 0x40) abort();
        ST16(e + 0xa, s->next);
        ST16(e + 0xe, i);
        ST64(names + 8 * i, text);
        ST16(text, strlen(s->action));
        memcpy((void *)(uintptr_t)(text + 2), s->action, strlen(s->action));
    }
    Cpu c = {0};
    c.x[0] = file;
    rt_event_flow(&c);
    return chart;
}

static void check(uint64_t chart, bool shortened, const char *phase) {
    fast_travel_frame();
    for (int i = 0; i < travel[0].count; i++) {
        const Step *s = &leave[i];
        if (flow_next(chart, s->event) != (shortened ? s->skip : s->next)) {
            fprintf(stderr, "%s: unexpected successor at step %d\n", phase, s->event);
            exit(1);
        }
    }
}

// Synthetic scene: a wait's parameters are one whole number and one yes / no, as in the game's files.
static uint64_t load_scene(const struct Waits *w) {
    uint64_t file = GUEST_LO, list = file + 0x60, chart = file + 0x80;
    uint64_t actor = file + 0x100, names = file + 0x140, text = file + 0x150, params = file + 0x180, events = file + 0x400;
    if (w->count > 8) abort();
    memset(arena, 0, sizeof arena);
    ST32(file, 0x56454642);
    ST32(file + 0x10, 0x40);
    memcpy(arena + 0x40, w->name, strlen(w->name));
    ST64(file + 0x28, list);
    ST64(list, chart);
    ST32(chart, 0x4c465645);
    ST16(chart + 0x10, 1);
    ST16(chart + 0x16, 90);
    ST64(chart + 0x28, actor);
    ST64(chart + 0x30, events);
    ST64(actor + 0x18, names);
    ST64(names, text);
    ST16(text, strlen("Demo_WaitFrame"));
    memcpy((void *)(uintptr_t)(text + 2), "Demo_WaitFrame", strlen("Demo_WaitFrame"));
    for (int i = 0; i < w->count; i++) {
        uint64_t p = params + 0x50 * i, yes = p + 0x20, number = p + 0x38;
        ST64(flow_event(chart, w->waits[i].event) + 0x10, p);
        ST16(p, 1), ST16(p + 2, 2);
        ST64(p + 0x10, yes), ST64(p + 0x18, number);
        ST16(yes, 3), ST32(yes + 0x10, 1);
        ST16(number, 2), ST32(number + 0x10, w->waits[i].frames);
    }
    Cpu c = {0};
    c.x[0] = file;
    rt_event_flow(&c);
    return chart;
}

static void check_waits(const struct Waits *w, uint64_t chart, bool shortened, const char *phase) {
    for (int i = 0; i < w->count; i++)
        if (!flow_int(chart, w->waits[i].event, shortened ? WAIT_SHORT : w->waits[i].frames, -1)) {
            fprintf(stderr, "%s, %s: unexpected wait at event %d\n", w->name, phase, w->waits[i].event);
            exit(1);
        }
}

static void test_waits(const struct Waits *w) {
    uint64_t chart = load_scene(w);
    event = true;
    fast_travel_frame();
    check_waits(w, chart, false, "playing");
    event_waits_skipped();
    check_waits(w, chart, true, "skipped");
    fast_travel_frame(), event_waits_skipped();
    check_waits(w, chart, true, "still skipped");
    chart = load_scene(w);  // (the same scene again in one talk)
    check_waits(w, chart, false, "loaded again");
    event_waits_skipped();
    check_waits(w, chart, true, "skipped again");
    event = false;
    fast_travel_frame();
    check_waits(w, chart, false, "after the event");
    // one wait that isn't the expected one (a mod's flow): none changes
    event = true;
    chart = load_scene(w);
    const int last = w->count - 1;
    const uint64_t number = flow_int(chart, w->waits[last].event, w->waits[last].frames, -1);
    ST32(number, 77);
    event_waits_skipped();
    ST32(number, w->waits[last].frames);
    check_waits(w, chart, false, "another flow");
    event_flow_reset();
    event = false;
}

int main(void) {
    uint64_t chart = load_departure();
    check(chart, false, "cold boot");
    menu = true;
    check(chart, true, "menu");
    menu = false;
    event = true;
    for (int i = 0; i < 150; i++) check(chart, true, "active event");
    event = false;
    loading = true;
    check(chart, false, "loading");
    loading = false;
    menu = true;
    check(chart, true, "second menu");
    menu = false;

    // No title or loading frame between the reset and the next flow registration.
    event_flow_reset();
    chart = load_departure();
    check(chart, false, "first frame after reboot");
    menu = true;
    check(chart, true, "menu after reboot");
    menu = false;
    title = true;
    check(chart, false, "title");
    puts("PASS: fast travel departure across an in-place reboot");
    title = false;
    for (int i = 0; i < 2; i++) test_waits(&waits[i]);
    puts("PASS: the waits of a skipped scene");
    return 0;
}
