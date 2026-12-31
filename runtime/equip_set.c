// Equip the owned pieces of an armor series through the native pouch and inventory menu, or go round the owned series
// with a key while playing (Controls: Next / Previous armor set).
#include <stdatomic.h>
#include <string.h>
#include "hle.h"
#include "game_sites.h"
#include "platform.h"
#include "settings.h"

enum {
    ARMOR_FIRST = 4,
    ARMOR_SLOTS = 3,
    ARMOR_EQUIP_MENU = 4,
    ARMOR_REMOVE_MENU = 5,
    INVENTORY_SCREEN = 0x2e,
    SET_BUTTON = 0x5d,
    ANSWER_CANCEL = 3,
    ANSWER_EQUIP = 8,
};

typedef struct {
    uint64_t item;
    int page, slot;
} ArmorPiece;

static uint64_t menu, owner;
static bool chosen;
static struct {
    uint64_t screen, mgr;
    ArmorPiece pieces[ARMOR_SLOTS - 1];
    unsigned count;
} preview;

// Presses of the armor sets' keys not acted on yet (next: +1, previous: -1), and when the last one was
static _Atomic int steps;
static _Atomic uint64_t step_ns;
static enum { WORN, LOADING, PUTTING_ON } models;  // (the game thread's) how far the last set asked for has got

RT_ON_RESET(equip_set_reset) {
    memset(&preview, 0, sizeof preview);
    menu = owner = 0;
    chosen = false;
    atomic_store(&steps, 0);
    models = WORN;
}

static bool guest_range(uint64_t p, uint64_t size) {
    return p >= GUEST_LO && p < GUEST_HI && size <= GUEST_HI - p;
}

static uint64_t call(Cpu *cpu, uint64_t entry, uint64_t a, uint64_t b, uint64_t c) {
    Cpu scratch = *cpu;
    scratch.sp -= 0x100;
    scratch.x[0] = a;
    scratch.x[1] = b;
    scratch.x[2] = c;
    scratch.x[3] = 0;
    guest_call(&scratch, entry);
    return scratch.x[0];
}

static int armor_slot(uint64_t item) {
    if (!guest_range(item, 0x38) || !LD8(item + 0x25)) return -1;
    unsigned slot = LD32(item + 0x18) - ARMOR_FIRST;
    return slot < ARMOR_SLOTS ? (int)slot : -1;
}

static const char *armor_series(Cpu *cpu, uint64_t info, uint64_t item) {
    uint64_t name = LD64(item + 0x30);
    if (!guest_range(name, 97) || !LD8(name) || strnlen((const char *)(uintptr_t)name, 97) == 97)
        return NULL;
    uint64_t series = call(cpu, g_site.armor_series, info, name, 0);
    if (!guest_range(series, 64) || !LD8(series) || strnlen((const char *)(uintptr_t)series, 64) == 64)
        return NULL;
    return (const char *)(uintptr_t)series;
}

static uint32_t armor_dye(uint64_t item) { return LD32(item + 0x20); }  // (0: its own colours)

// How well a piece goes with the chosen one. swap: Link wears the chosen one's double, so the other outfit is meant
static int piece_match(uint64_t item, uint64_t selected, bool swap) {
    return (armor_dye(item) == armor_dye(selected)) * 2 + (!!LD8(item + 0x24) != swap);
}

// Whether Link wears another piece of the chosen one's series, slot and dye. The pouch mutex is held.
static bool wears_double(Cpu *cpu, uint64_t mgr, int pages, uint64_t info, uint64_t selected, const char *series) {
    for (int page = 0; page < pages; page++) {
        int slots = (int32_t)call(cpu, g_site.pouch_page_count, mgr, page, 0);
        for (int slot = 0; slot < slots && slot < 20; slot++) {
            uint64_t item = call(cpu, g_site.pouch_page_item, mgr, page, slot);
            if (item == selected || armor_slot(item) != armor_slot(selected) || !LD8(item + 0x24)) continue;
            const char *other = armor_series(cpu, info, item);  // (one piece a slot is worn)
            return other && !strcmp(series, other) && armor_dye(item) == armor_dye(selected);
        }
    }
    return false;
}

// Called with the recursive pouch mutex held. Match by actor metadata so dye
// variants and Great Fairy upgrades stay in their series. Keep the chosen
// piece. When a slot has multiple matches, prefer its dye, then what Link
// wears: with two outfits of one series, the chosen one's pieces go on. When
// the two are alike and Link wears the other one, what he doesn't wear goes
// on instead (#1988).
static bool collect_set(Cpu *cpu, uint64_t mgr, uint64_t selected, ArmorPiece pieces[ARMOR_SLOTS]) {
    int selected_slot = armor_slot(selected);
    if (selected_slot < 0) return false;
    int pages = (int32_t)LD32(mgr + 0x44498);
    uint64_t info = LD64(g_site.actor_info);
    if (pages < 1 || pages > 50 || !guest_range(info, 8)) return false;
    const char *series = armor_series(cpu, info, selected);
    if (!series) return false;
    const bool swap = wears_double(cpu, mgr, pages, info, selected, series);
    int count = 0;
    for (int page = 0; page < pages; page++) {
        int slots = (int32_t)call(cpu, g_site.pouch_page_count, mgr, page, 0);
        if (slots < 0 || slots > 20) return false;
        for (int slot = 0; slot < slots; slot++) {
            uint64_t item = call(cpu, g_site.pouch_page_item, mgr, page, slot);
            int kind = armor_slot(item);
            if (kind < 0 || (kind == selected_slot && item != selected)) continue;
            uint64_t prior = pieces[kind].item;
            if (prior && piece_match(item, selected, swap) <= piece_match(prior, selected, swap)) continue;
            const char *other = item == selected ? series : armor_series(cpu, info, item);
            if (!other || strcmp(series, other)) continue;
            count += !prior;
            pieces[kind] = (ArmorPiece){item, page, slot};
        }
    }
    bool missing = false;  // (a set that is all on already has nothing to equip)
    for (int i = 0; i < ARMOR_SLOTS; i++) missing |= pieces[i].item && !LD8(pieces[i].item + 0x24);
    return count >= 2 && missing && pieces[selected_slot].item == selected;
}

static bool equip_set(Cpu *cpu, uint64_t screen, uint64_t selected, bool apply) {
    if (!guest_range(screen, 0x3650) || !guest_range(g_site.actor_info, 8) ||
        !guest_range(g_site.inventory_preview_owner, 8) ||
        (cpu->sp & 15) || cpu->sp < GUEST_LO + 0x2000 || cpu->sp >= GUEST_HI) return false;
    uint64_t mgr = LD64(screen + 0x3628);
    if (!guest_range(mgr, 0x4449c)) return false;
    const uint64_t entries[] = {g_site.armor_series, g_site.pouch_page_count, g_site.pouch_page_item,
        g_site.pouch_lock, g_site.pouch_unlock, g_site.pouch_equip_armor, g_site.inventory_equip_preview};
    for (size_t i = 0; i < sizeof entries / sizeof *entries; i++)
        if (!entries[i] || !dispatch_lookup(entries[i])) return false;

    ArmorPiece pieces[ARMOR_SLOTS] = {0};
    call(cpu, g_site.pouch_lock, mgr + 0x28, 0, 0);
    bool eligible = collect_set(cpu, mgr, selected, pieces);
    if (eligible && apply) {
        preview.screen = screen;
        preview.mgr = mgr;
        preview.count = 0;
        for (int i = 0; i < ARMOR_SLOTS; i++) {
            ArmorPiece p = pieces[i];
            if (p.item && p.item != selected && !LD8(p.item + 0x24)) {
                call(cpu, g_site.pouch_equip_armor, mgr, p.page, p.slot);
                preview.pieces[preview.count++] = p;
            }
        }
        // The inventory's ordinary Equip action handles the selected piece,
        // refreshes the visible pages and plays the equipment sound.
    }
    call(cpu, g_site.pouch_unlock, mgr + 0x28, 0, 0);
    return eligible;
}

void rt_equip_set_open(Cpu *cpu, uint64_t screen) {
    menu = owner = 0;
    chosen = false;
    if (!g_settings.equip_armor_sets) return;
    uint64_t dialog = cpu->x[0], mode = cpu->x[1];
    if ((mode == ARMOR_EQUIP_MENU || mode == ARMOR_REMOVE_MENU) &&
        guest_range(dialog, 0x36c8) && equip_set(cpu, screen, cpu->x[3], false)) {
        menu = dialog;
        owner = screen;
    }
}

int rt_equip_set_menu(uint64_t dialog) {
    return menu && dialog == menu;
}

void rt_equip_set_enable(Cpu *cpu) {
    if (!menu) return;
    uint64_t top = LD64(menu + 0x36b8), middle = LD64(menu + 0x36b0);
    if (!guest_range(top, 0x58) || !guest_range(middle, 0x46) || LD32(middle + 0x44) != SET_BUTTON)
        return;
    uint64_t animation = LD64(top + 0x50), vt = LD64(middle);
    if (!guest_range(vt, 0x128) || !guest_range(animation, 0x54)) return;
    uint64_t set_disabled = LD64(vt + 0x120);
    // The native setter plays the disabled animation forwards, or reverses
    // it for an enabled row. Match the stock action's requested direction.
    float speed;
    uint32_t bits = LD32(animation + 0x50);
    memcpy(&speed, &bits, sizeof speed);
    if (dispatch_lookup(set_disabled))
        call(cpu, set_disabled, middle, speed > 0, 0);
}

void rt_equip_set_choose(uint64_t dialog, uint32_t button) {
    if (rt_equip_set_menu(dialog)) chosen = button == SET_BUTTON;
}

void rt_equip_set_answer(Cpu *cpu, uint64_t screen) {
    if (screen != owner) return;
    bool equip = chosen;
    menu = owner = 0;
    chosen = false;
    if (equip) {
        uint64_t selected = LD64(screen + 0x3648);
        cpu->x[0] = equip_set(cpu, screen, selected, true) ? ANSWER_EQUIP : ANSWER_CANCEL;
    }
}

// The preview actor accepts one armor model request at a time. Let the
// stock Equip action start the selected piece, then wait for its request
// to clear before sending each companion piece from the UI update.
void rt_equip_set_preview_tick(Cpu *cpu) {
    if (!preview.count) return;
    if (!g_site.pause_state || LD32(g_site.pause_state) != 2) {
        preview.count = 0;
        return;
    }

    uint64_t mgr = g_site.screen_mgr ? LD64(g_site.screen_mgr) : 0;
    uint64_t screens = guest_range(mgr, 0x38) && LD32(mgr + 0x28) > INVENTORY_SCREEN
        ? LD64(mgr + 0x30) : 0;
    if (!guest_range(screens, 8 * (INVENTORY_SCREEN + 1)) ||
        LD64(screens + 8 * INVENTORY_SCREEN) != preview.screen) {
        preview.count = 0;
        return;
    }
    uint64_t screen = preview.screen;
    if (LD8(screen + 0xfe) != 2 || LD32(screen + 0x3a48) != 0) return;
    uint64_t model = LD64(g_site.inventory_preview_owner);
    if (!guest_range(model, 0x1f5) || (LD8(model + 0x1f4) & 4)) return;

    uint64_t pouch = preview.mgr;
    if (LD64(screen + 0x3628) != pouch) {
        preview.count = 0;
        return;
    }
    ArmorPiece p = preview.pieces[--preview.count];
    call(cpu, g_site.pouch_lock, pouch + 0x28, 0, 0);
    uint64_t item = call(cpu, g_site.pouch_page_item, pouch, p.page, p.slot);
    if (item == p.item && LD8(item + 0x24))
        call(cpu, g_site.inventory_equip_preview, screen, item, 0);
    call(cpu, g_site.pouch_unlock, pouch + 0x28, 0, 0);
}

// ---- The next / previous set while playing (#643)

enum { MAX_SETS = 100, SERIES_NAME = 64, STALE_NS = 500000000 };

typedef struct {
    char series[SERIES_NAME];
    uint32_t dye;
    ArmorPiece pieces[ARMOR_SLOTS];
} ArmorSet;

void equip_set_step(int by) {
    atomic_store(&step_ns, plat_now_ns());
    atomic_fetch_add(&steps, by);
}

static int set_pieces(const ArmorSet *s, bool worn_only) {
    int n = 0;
    for (int i = 0; i < ARMOR_SLOTS; i++)
        n += s->pieces[i].item && (!worn_only || LD8(s->pieces[i].item + 0x24));
    return n;
}

// The piece of a series for a slot, of any dye: the worn one, or the first in the inventory
static ArmorPiece series_piece(const ArmorSet *found, int n, const char *series, int kind) {
    ArmorPiece best = {0};
    for (int i = 0; i < n; i++) {
        const ArmorPiece p = found[i].pieces[kind];
        if (!p.item || strcmp(found[i].series, series)) continue;
        if (LD8(p.item + 0x24)) return p;
        if (!best.item || p.page < best.page || (p.page == best.page && p.slot < best.slot)) best = p;
    }
    return best;
}

// The series with two owned pieces or more, in the inventory's order. The pouch mutex is held. One is a set, with the
// worn piece preferred when a slot has several, unless Link owns two outfits of it: two dyes or more with two pieces
// each are a set each, and a slot a dye has no piece for takes the series' (#1988).
static int collect_sets(Cpu *cpu, uint64_t mgr, ArmorSet *sets) {
    static ArmorSet found[MAX_SETS];  // by series and dye (only the game thread comes here)
    int pages = (int32_t)LD32(mgr + 0x44498), n = 0;
    uint64_t info = LD64(g_site.actor_info);
    if (pages < 1 || pages > 50 || !guest_range(info, 8)) return 0;
    for (int page = 0; page < pages; page++) {
        int slots = (int32_t)call(cpu, g_site.pouch_page_count, mgr, page, 0);
        if (slots < 0 || slots > 20) return 0;
        for (int slot = 0; slot < slots; slot++) {
            uint64_t item = call(cpu, g_site.pouch_page_item, mgr, page, slot);
            int kind = armor_slot(item);
            const char *series = kind < 0 ? NULL : armor_series(cpu, info, item);
            if (!series) continue;
            const uint32_t dye = armor_dye(item);
            int i = 0;
            while (i < n && (found[i].dye != dye || strcmp(found[i].series, series))) i++;
            if (i == MAX_SETS) continue;
            if (i == n) {
                memset(&found[n], 0, sizeof *found);
                found[n].dye = dye;
                strcpy(found[n++].series, series);  // (armor_series: shorter than SERIES_NAME)
            }
            uint64_t prior = found[i].pieces[kind].item;
            if (!prior || (!LD8(prior + 0x24) && LD8(item + 0x24))) found[i].pieces[kind] = (ArmorPiece){item, page, slot};
        }
    }
    int kept = 0;
    for (int i = 0; i < n; i++) {
        int outfits = 0;
        bool first = true;
        for (int j = 0; j < n; j++) {
            if (strcmp(found[j].series, found[i].series)) continue;
            first = first && j >= i;
            outfits += set_pieces(&found[j], false) >= 2;
        }
        const bool own = outfits >= 2;
        if (own ? set_pieces(&found[i], false) < 2 : !first) continue;
        ArmorSet s = found[i];
        for (int k = 0; k < ARMOR_SLOTS; k++)
            if (!own || !s.pieces[k].item) s.pieces[k] = series_piece(found, n, s.series, k);
        if (set_pieces(&s, false) >= 2) sets[kept++] = s;
    }
    return kept;
}

// `by` sets on from the one that is all on. With none, forwards starts at the first and backwards at the last.
static int set_after(const ArmorSet *sets, int n, int by) {
    int at = by > 0 ? -1 : n;
    for (int i = 0; i < n; i++)
        if (set_pieces(&sets[i], true) == set_pieces(&sets[i], false)) at = i;
    return ((at + by) % n + n) % n;
}

// The game's code that asks for the models when the inventory closes reads three fields of its screen: the pouch, and
// the slots changed (weapon, bow, shield, head, body, legs), each with its new item or a flag for "taken off".
static void apply_models(Cpu *cpu, uint64_t mgr, const ArmorPiece *put_on[ARMOR_SLOTS]) {
    enum { MGR = 0x3628, COUNT = 0x3bf0, LIST = 0x3bf8, SLOTS = 6, FIRST_ARMOR = 3 };
    static uint64_t fields[(LIST + 8 - MGR) / 8], list[SLOTS * 2];
    memset(fields, 0, sizeof fields);
    memset(list, 0, sizeof list);
    for (int i = 0; i < ARMOR_SLOTS; i++)
        if (put_on[i]) list[(FIRST_ARMOR + i) * 2] = put_on[i]->item;
    fields[0] = mgr;
    fields[(COUNT - MGR) / 8] = SLOTS;
    fields[(LIST - MGR) / 8] = (uint64_t)(uintptr_t)list;
    call(cpu, g_site.inventory_apply_equip, (uint64_t)(uintptr_t)fields - MGR, 0, 0);
}

static void equip_other_set(Cpu *cpu, uint64_t mgr, int by) {
    static ArmorSet sets[MAX_SETS];  // (only the game thread comes here)
    call(cpu, g_site.pouch_lock, mgr + 0x28, 0, 0);
    int n = collect_sets(cpu, mgr, sets);
    if (n) {
        const ArmorSet *s = &sets[set_after(sets, n, by)];
        const ArmorPiece *put_on[ARMOR_SLOTS] = {0};
        int changed = 0;
        for (int i = 0; i < ARMOR_SLOTS; i++) {
            const ArmorPiece *p = &s->pieces[i];
            if (!p->item || LD8(p->item + 0x24)) continue;
            call(cpu, g_site.pouch_equip_armor, mgr, p->page, p->slot);
            if (LD8(p->item + 0x24)) put_on[i] = p, changed++;
        }
        if (changed) {
            apply_models(cpu, mgr, put_on);
            models = LOADING;
        }
        LOG("[equip-set] %s: %d of %d pieces put on (%d sets)\n", s->series, changed, set_pieces(s, false), n);
    }
    call(cpu, g_site.pouch_unlock, mgr + 0x28, 0, 0);
}

// Where the inventory would not let Link change: outside play, in a scene, with a message up, or where the game forbids it
static bool change_forbidden(Cpu *cpu) {
    return !g_site.pause_state || LD32(g_site.pause_state) != 0 || call(cpu, g_site.quick_sort_event, 0, 0, 0) & 1 ||
           call(cpu, g_site.quick_sort_modal, 0, 0, 0) & 1 || call(cpu, g_site.quick_sort_player_busy, 0, 0, 0) & 1;
}

// The models asked for stand by until Link is told to put them on: the game does it as play resumes after the inventory,
// and a scene that changes Link's clothes the way it is done here, with a flag of Link's once they have loaded. True
// when nothing is on its way.
static bool models_worn(Cpu *cpu) {
    enum { PLAYER_MUTEX = 0xc58, PLAYER_FLAGS = 0xc98, PUT_ON = 0x20 };
    if (models == LOADING && !(call(cpu, g_site.equip_models_ready, 0, 0, 0) & 1)) return false;
    uint64_t info = LD64(g_site.player_info);
    uint64_t player = guest_range(info, 0x68) ? call(cpu, g_site.player_actor, info, 0, 0) : 0;
    if (!guest_range(player, PLAYER_FLAGS + 4)) models = WORN;
    if (models == WORN) return true;
    call(cpu, g_site.pouch_lock, player + PLAYER_MUTEX, 0, 0);  // (the lock of any of the game's mutexes)
    uint32_t flags = LD32(player + PLAYER_FLAGS);
    if (models == LOADING) ST32(player + PLAYER_FLAGS, flags | PUT_ON);
    call(cpu, g_site.pouch_unlock, player + PLAYER_MUTEX, 0, 0);
    models = models == LOADING || flags & PUT_ON ? PUTTING_ON : WORN;
    return models == WORN;
}

// The game thread, every frame in play (rt_item_tick). A press that can't be acted on is dropped, never kept for later;
// one made while the last set is still on its way waits for it.
void rt_equip_set_tick(Cpu *cpu, uint64_t pouch) {
    const bool worn = models == WORN || models_worn(cpu);
    if (!atomic_load_explicit(&steps, memory_order_relaxed)) return;
    const uint64_t entries[] = {g_site.armor_series, g_site.pouch_page_count, g_site.pouch_page_item, g_site.pouch_lock,
        g_site.pouch_unlock, g_site.pouch_equip_armor, g_site.inventory_apply_equip, g_site.equip_models_ready,
        g_site.player_actor, g_site.quick_sort_event, g_site.quick_sort_modal, g_site.quick_sort_player_busy};
    bool can = guest_range(pouch, 0x4449c) && guest_range(g_site.actor_info, 8) && guest_range(g_site.player_info, 8);
    for (size_t i = 0; i < sizeof entries / sizeof *entries; i++) can = can && entries[i] && dispatch_lookup(entries[i]);
    const uint64_t now = plat_now_ns();
    if (!can || now - atomic_load(&step_ns) > STALE_NS || change_forbidden(cpu)) {
        atomic_store(&steps, 0);
        return;
    }
    if (!worn || !(call(cpu, g_site.equip_models_ready, 0, 0, 0) & 1)) {  // (the inventory's or a scene's may be loading too)
        atomic_store(&step_ns, now);
        return;
    }
    int by = atomic_exchange(&steps, 0);
    if (by) equip_other_set(cpu, pouch, by);
}
