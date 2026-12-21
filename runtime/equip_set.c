// Equip the owned pieces of an armor series through the native pouch and inventory menu.
#include <string.h>
#include "hle.h"
#include "game_sites.h"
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

RT_ON_RESET(equip_set_reset) {
    memset(&preview, 0, sizeof preview);
    menu = owner = 0;
    chosen = false;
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

// Called with the recursive pouch mutex held. Match by actor metadata so dye
// variants and Great Fairy upgrades stay in their series. Keep the chosen
// piece and prefer already equipped pieces when a slot has multiple matches.
static bool collect_set(Cpu *cpu, uint64_t mgr, uint64_t selected, ArmorPiece pieces[ARMOR_SLOTS]) {
    int selected_slot = armor_slot(selected);
    if (selected_slot < 0) return false;
    int pages = (int32_t)LD32(mgr + 0x44498);
    uint64_t info = LD64(g_site.actor_info);
    if (pages < 1 || pages > 50 || !guest_range(info, 8)) return false;
    const char *series = armor_series(cpu, info, selected);
    if (!series) return false;
    int count = 0;
    for (int page = 0; page < pages; page++) {
        int slots = (int32_t)call(cpu, g_site.pouch_page_count, mgr, page, 0);
        if (slots < 0 || slots > 20) return false;
        for (int slot = 0; slot < slots; slot++) {
            uint64_t item = call(cpu, g_site.pouch_page_item, mgr, page, slot);
            int kind = armor_slot(item);
            if (kind < 0 || (kind == selected_slot && item != selected)) continue;
            uint64_t prior = pieces[kind].item;
            if (prior && (LD8(prior + 0x24) || !LD8(item + 0x24))) continue;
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
