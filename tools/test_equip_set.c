// The next / previous armor set (runtime/equip_set.c, #643) over a made-up pouch: which set comes next, what is put on,
// that nothing else in the pouch changes, and when a press does nothing. No game files.
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include "../runtime/equip_set.c"
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

Settings g_settings;
GameSites g_site;
enum { F_SERIES = 1, F_COUNT, F_ITEM, F_LOCK, F_UNLOCK, F_EQUIP, F_APPLY, F_READY, F_EVENT, F_MODAL, F_BUSY, F_PLAYER };
static const uint64_t base = GUEST_LO + 0x2000000, pouch = GUEST_LO + 0x2100000, stack = GUEST_LO + 0x2300000;
static const uint64_t player = GUEST_LO + 0x2200000;
static const uint64_t names = GUEST_LO + 0x2400000, items = GUEST_LO + 0x2500000;
static uint64_t now_ns = 1000000000;
static bool ready = true, event, modal, busy, missing;
static int depth, applied, changed_slots, nitems;
static uint64_t applied_item[3];

uint64_t plat_now_ns(void) { return now_ns; }
static void nothing(Cpu *c) { (void)c; }
GuestFn dispatch_lookup(uint64_t a) { return missing && a == F_APPLY ? NULL : nothing; }

static uint64_t item(int i) { return items + (uint64_t)i * 0x40; }
static bool worn(int i) { return LD8(item(i) + 0x24); }
// kind: 4 head, 5 body, 6 legs. The series is the name up to its first digit.
static void add(const char *name, int kind) {
    uint64_t p = item(nitems), s = names + (uint64_t)nitems++ * 0x80;
    memset((void *)(uintptr_t)p, 0, 0x40);
    strcpy((char *)(uintptr_t)s, name);
    ST32(p + 0x18, kind), ST8(p + 0x25, 1), ST64(p + 0x30, s);
}

// Two pages: the first with 3 items, the rest on the second
static uint64_t at(uint64_t page, uint64_t slot) { return item((int)(page * 3 + slot)); }

void guest_call(Cpu *c, uint64_t fn) {
    if (fn == F_LOCK) assert(c->x[0] == pouch + 0x28 || c->x[0] == player + 0xc58), depth++;
    else if (fn == F_UNLOCK) assert(depth-- > 0);
    else if (fn == F_COUNT) c->x[0] = c->x[1] ? (nitems > 3 ? nitems - 3 : 0) : (nitems < 3 ? nitems : 3);
    else if (fn == F_ITEM) c->x[0] = at(c->x[1], c->x[2]);
    else if (fn == F_SERIES) {
        const char *name = (const char *)(uintptr_t)c->x[1];
        char *s = (char *)(uintptr_t)(names + 0x10000 + (uint64_t)(name[0] ^ name[1]) * 0x40);  // (each series' stays, as the game's does)
        strcpy(s, name);
        s[strcspn(s, "0123456789")] = 0;
        c->x[0] = (uint64_t)(uintptr_t)s;
    } else if (fn == F_EQUIP) {
        assert(depth == 1 && c->x[0] == pouch);
        uint64_t p = at(c->x[1], c->x[2]);
        for (int i = 0; i < nitems; i++) if (LD32(item(i) + 0x18) == LD32(p + 0x18)) ST8(item(i) + 0x24, 0);
        ST8(p + 0x24, 1);
    } else if (fn == F_APPLY) {
        uint64_t screen = c->x[0], list = LD64(screen + 0x3bf8);
        assert(LD64(screen + 0x3628) == pouch && LD32(screen + 0x3bf0) == 6);
        assert(LD32(player + 0xc98) == 0x100);  // (Link has put the last ones on)
        applied++, changed_slots = 0;
        for (int i = 0; i < 6; i++) {
            uint64_t p = LD64(list + i * 16);
            assert(LD8(list + i * 16 + 8) == 0 && (i >= 3 || !p));  // (nothing taken off, no weapon touched)
            if (i >= 3) applied_item[i - 3] = p, changed_slots += p != 0;
            if (p) assert(LD32(p + 0x18) == (uint32_t)i + 1 && LD8(p + 0x24));
        }
    } else if (fn == F_PLAYER) c->x[0] = player;
    else if (fn == F_READY) c->x[0] = ready;
    else if (fn == F_EVENT) c->x[0] = event;
    else if (fn == F_MODAL) c->x[0] = modal;
    else if (fn == F_BUSY) c->x[0] = busy;
    else assert(!"unexpected call");
}

// The inventory's Equip Set on item i: whether it is offered, and with it chosen what goes on besides that item
static bool menu_set(int i, bool apply) {
    static Cpu c;
    const uint64_t screen = base + 0x1000;
    c.sp = stack;
    ST64(screen + 0x3628, pouch);
    bool offered = equip_set(&c, screen, item(i), apply);
    assert(!depth);
    if (offered && apply) {  // (the game's own Equip puts the chosen one on)
        for (int k = 0; k < nitems; k++) if (LD32(item(k) + 0x18) == LD32(item(i) + 0x18)) ST8(item(k) + 0x24, k == i);
    }
    return offered;
}
static void dye(int i, int colour) { ST32(item(i) + 0x20, colour); }
static void wear_none(void) { for (int i = 0; i < nitems; i++) ST8(item(i) + 0x24, 0); }

static void tick(void) {
    static Cpu c;
    c.sp = stack;
    now_ns += 16000000;
    rt_equip_set_tick(&c, pouch);
    assert(!depth);
}
// Link's own update: takes what has loaded when told to
static int put_on_times;
static void link_update(void) {
    if (LD32(player + 0xc98) & 0x20) assert(ready), put_on_times++, ST32(player + 0xc98, LD32(player + 0xc98) & ~0x20u);
}
static void settle(void) { for (int i = 0; i < 3; i++) tick(), link_update(); }
static void press(int by) { equip_set_step(by); tick(); settle(); }
static void wearing(int head, int body, int legs) {  // (item numbers, -1: nothing in that slot)
    int want[3] = {head, body, legs}, n = 0;
    for (int i = 0; i < nitems; i++) {
        bool w = false;
        for (int k = 0; k < 3; k++) w |= want[k] == i;
        assert(worn(i) == w), n += w;
    }
    (void)n;
}

int main(void) {
    assert(mmap((void *)(uintptr_t)base, 0x600000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) ==
           (void *)(uintptr_t)base);
    g_site.armor_series = F_SERIES, g_site.pouch_page_count = F_COUNT, g_site.pouch_page_item = F_ITEM;
    g_site.pouch_lock = F_LOCK, g_site.pouch_unlock = F_UNLOCK, g_site.pouch_equip_armor = F_EQUIP;
    g_site.inventory_apply_equip = F_APPLY, g_site.equip_models_ready = F_READY, g_site.quick_sort_event = F_EVENT;
    g_site.quick_sort_modal = F_MODAL, g_site.quick_sort_player_busy = F_BUSY;
    g_site.actor_info = base, g_site.pause_state = base + 0x10;
    g_site.player_info = base + 0x20, g_site.player_actor = F_PLAYER;
    ST64(base, base + 0x100), ST64(base + 0x20, base + 0x200), ST32(player + 0xc98, 0x100);
    ST32(pouch + 0x44498, 2);

    press(1);  // an empty pouch
    assert(!applied);

    add("Snow1", 4), add("Lone1", 4), add("Snow1", 5), add("Fire1", 5), add("Snow1", 6), add("Fire1", 6), add("Zora1", 4),
        add("Zora2", 5), add("Zora1", 6), add("Snow3", 4);
    ST8(item(1) + 0x24, 1);  // the lone helmet is on: no set is

    press(1);
    wearing(0, 2, 4);
    assert(put_on_times == 1 && LD32(player + 0xc98) == 0x100);  // told once, the other flags kept
    assert(applied == 1 && changed_slots == 3 && applied_item[0] == item(0) && applied_item[2] == item(4));
    press(1);  // two pieces: the head keeps what it had, and only the changed slots load
    wearing(0, 3, 5);
    assert(applied == 2 && changed_slots == 2 && !applied_item[0]);
    press(1);
    wearing(6, 7, 8);  // (upgrades are of the same series)
    press(1);
    wearing(0, 2, 4);  // round to the first
    press(-1);
    wearing(6, 7, 8);
    press(-1);
    wearing(6, 3, 5);
    // a worn duplicate stays the set's piece
    ST8(item(6) + 0x24, 0), ST8(item(9) + 0x24, 1);
    press(-1);
    wearing(9, 2, 4);
    assert(changed_slots == 2);

    // until Link has put the last one on, presses add up
    int before = applied, told = put_on_times;
    equip_set_step(-1);
    tick();
    assert(applied == before + 1);
    wearing(6, 7, 8);
    ready = false;
    equip_set_step(1);
    for (int i = 0; i < 200; i++) tick(), link_update();
    equip_set_step(1);
    tick();
    assert(applied == before + 1 && put_on_times == told);
    ready = true;
    for (int i = 0; i < 20; i++) tick();  // told, and Link hasn't yet
    assert(applied == before + 1 && LD32(player + 0xc98) == 0x120);
    link_update();
    settle();
    assert(applied == before + 2 && put_on_times == told + 2);
    wearing(6, 3, 5);  // two on from the one that was loading
    before = applied;

    // a press where Link can't change does nothing, then or later
    bool *no[] = {&event, &modal, &busy, &missing};
    for (int i = 0; i < 4; i++) {
        *no[i] = true;
        press(1);
        *no[i] = false;
        tick();
        assert(applied == before);
    }
    ST32(base + 0x10, 2);
    press(1);
    ST32(base + 0x10, 0);
    tick();
    equip_set_step(1);  // the game's update stopped meanwhile (loading): too old
    now_ns += 1000000000;
    tick();
    assert(applied == before);
    wearing(6, 3, 5);

    // one set, all on: nothing to do. No set at all: the same
    nitems = 0;
    add("Snow1", 4), add("Snow1", 5);
    press(1);
    wearing(0, 1, -1);
    before = applied;
    press(1), press(-1);
    assert(applied == before);
    nitems = 1;
    press(1);
    assert(applied == before);

    // two outfits of one series, the second dyed (#1988)
    g_site.inventory_preview_owner = base + 0x30, g_site.inventory_equip_preview = F_APPLY;
    nitems = 0;
    add("Silk1", 4), add("Silk1", 4), add("Silk1", 5), add("Silk1", 5), add("Silk1", 6), add("Silk1", 6), add("Snow1", 4),
        add("Snow1", 5);
    dye(1, 3), dye(3, 3), dye(5, 3);
    for (int chosen_one = 0; chosen_one < 6; chosen_one++) {  // none on, the other one on, and that one on
        const int o = chosen_one & 1;
        wear_none();
        assert(menu_set(chosen_one, true));
        wearing(o, 2 + o, 4 + o);
        assert(!menu_set(chosen_one, false));  // (nothing left to put on)
        assert(menu_set(chosen_one ^ 1, true));
        wearing(!o, 2 + !o, 4 + !o);
    }
    wear_none();
    press(1);
    wearing(0, 2, 4);
    press(1);
    wearing(1, 3, 5);
    press(1);
    wearing(6, 7, 4 + 1);  // (no legs of that series: Link keeps his)
    press(-1);
    wearing(1, 3, 5);
    press(-1);
    wearing(0, 2, 4);
    // the second without legs: the series' go with it
    nitems = 5;
    wear_none();
    assert(menu_set(3, true));
    wearing(1, 3, 4);
    press(1);
    wearing(0, 2, 4);
    press(1);
    wearing(1, 3, 4);
    // one outfit with a piece dyed, and a spare helmet: one set, and the worn helmet stays
    nitems = 0;
    add("Silk1", 4), add("Silk1", 4), add("Silk1", 5), add("Silk1", 6);
    dye(1, 3), dye(3, 3 + 1);
    ST8(item(1) + 0x24, 1);
    press(1);
    wearing(1, 2, 3);
    before = applied;
    press(1);
    assert(applied == before);
    // two outfits just alike: the one Link doesn't wear goes on whole
    nitems = 0;
    add("Silk1", 4), add("Silk1", 4), add("Silk1", 5), add("Silk1", 5), add("Snow1", 4);
    ST8(item(1) + 0x24, 1), ST8(item(3) + 0x24, 1);
    assert(!menu_set(1, false));
    assert(menu_set(0, true));
    wearing(0, 2, -1);
    assert(menu_set(3, true));
    wearing(1, 3, -1);
    // Link wears another helmet and one of the two alike: that one stays
    ST8(item(1) + 0x24, 0), ST8(item(4) + 0x24, 1);
    assert(menu_set(0, true));
    wearing(0, 3, -1);
    puts("test_equip_set: ok");
    return 0;
}
