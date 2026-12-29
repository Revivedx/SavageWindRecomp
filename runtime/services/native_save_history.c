
#include "save_convert.h"
#include "save_history_play.h"
#include "save_profiles.h"
#include "../framepace.h"
#include "../game_sites.h"
#include "../hle.h"
#include "../imageload.h"
#include "../nvn/save_preview.h"
#include "../settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The game allocates six File buttons and their preview layouts. A window into the catalogue binds those six
// buttons to logical rows. Only the native confirmation callback can arm the corresponding payload.
enum { ROWS = 6, FIRST_BUTTON = 0x63, CANCEL_BUTTON = 0x61, START_BUTTON = 0x62 };
static struct {
    uint64_t screen;
    ScLoadEntry *entries;
    int count, first;
    uint64_t row_panes[ROWS][4], confirm_panes[4];
    unsigned slots[ROWS];
    uint64_t pictures[8], picture_template;
    bool initialized, active, master, pinned;
    int pinned_row;
    ScLoadEntry checkpoint;
} view;

// Guest TextureInfo objects need stable addresses even when the catalogue is rebuilt.
// Twelve entries let us retain both the six visible images and recent neighbours.
static struct {
    char id[65];
    uint64_t texture_info, last_use;
    bool loaded;
} archive_pictures[NVN_SAVE_PREVIEW_COUNT];
static uint64_t picture_clock;

extern bool menu_input_captured(void);
extern bool rt_native_history_panes(uint64_t, bool, uint64_t[4]);
extern void rt_native_history_draw(Cpu *, const uint64_t[4], const ScLoadEntry *);
extern void rt_native_history_bad_checkpoint(void);
extern void save_unreadable_notice(void);
extern bool fs_slot_readable(unsigned slot);
extern bool fs_save_refused(void);

static bool native_history_enabled(void) {
    return g_settings.native_save_history && g_site.native_history_button &&
           g_site.ui_control_layer && fs_history_play_available();
}

RT_ON_RESET(native_history_pictures_reset) {
    memset(archive_pictures, 0, sizeof archive_pictures);
    picture_clock = 0;
}

RT_ON_RESET(native_history_reset) {
    free(view.entries);
    memset(&view, 0, sizeof view);
}

void rt_native_history_open(uint64_t screen) {
    native_history_reset();
    if (native_history_enabled()) view.screen = screen;
}

static uint64_t slot_record(Cpu *cpu, uint64_t manager, unsigned row) {
    Cpu call = *cpu;
    call.x[0] = manager;
    call.x[1] = row;
    call.x[2] = 0;
    guest_call(&call, g_site.history_slot_info);
    return call.x[0];
}

static bool initialize(Cpu *cpu, uint64_t screen) {
    // All six native buttons must be valid in this prototype, including the slot anchors the loader owns.
    if (LD32(screen + 0x4b30) < ROWS || !g_site.history_save_manager) return false;
    uint64_t manager = LD64(g_site.history_save_manager);
    if (!manager) return false;
    for (unsigned i = 0; i < ROWS; i++) {
        uint64_t record = slot_record(cpu, manager, i);
        if (!record || !LD8(record + 0x300)) return false;
        view.slots[i] = LD32(record + 0x2fc);
        if (view.slots[i] >= 8) return false;
        if (!i) view.master = LD8(record + 0x304) != 0;
        else if (view.master != (LD8(record + 0x304) != 0)) return false;

        uint64_t layout = LD64(screen + 0x3668 + 8ull * i);
        if (!rt_native_history_panes(layout, false, view.row_panes[i])) {
            LOG("[native-history] unavailable row layout %u\n", i);
            return false;
        }
    }
    if (!rt_native_history_panes(LD64(screen + 0x3698), true, view.confirm_panes)) {
        LOG("[native-history] unavailable confirmation layout\n");
        return false;
    }
    view.count = sc_load_list(sp_session_save_dir(), view.master, &view.entries);
    if (view.count <= ROWS) return false;
    LOG("[native-history] showing %d checkpoints through %u native rows\n", view.count, ROWS);
    return true;
}

// The native resource loader owns each TextureInfo for the lifetime of the screen.
static uint64_t picture_resource(unsigned row) {
    return view.screen + 0x3760 + 0x2e8ull * row;
}

static bool picture_ptr(uint64_t ptr) {
    return ptr >= 0x7000000000ull && ptr < 0x7320000000ull;
}

static uint64_t picture_map(uint64_t picture) {
    if (!picture_ptr(picture)) return 0;
    uint64_t map = LD64(picture + 0x18);
    return picture_ptr(map) ? map : 0;
}

static uint64_t archive_picture(const ScLoadEntry *entry) {
    if (!view.picture_template) return 0;
    unsigned oldest = 0;
    for (unsigned i = 0; i < NVN_SAVE_PREVIEW_COUNT; i++) {
        if (!strcmp(archive_pictures[i].id, entry->save.id)) {
            archive_pictures[i].last_use = ++picture_clock;
            return archive_pictures[i].loaded ? archive_pictures[i].texture_info : 0;
        }
        if (archive_pictures[i].last_use < archive_pictures[oldest].last_use) oldest = i;
    }
    archive_pictures[oldest].last_use = ++picture_clock;
    archive_pictures[oldest].loaded = false;
    strcpy(archive_pictures[oldest].id, entry->save.id);
    char path[1024];
    int w, h;
    if (!sc_history_picture_path(sp_session_save_dir(), entry->save.id, path, sizeof path) ||
        !rt_image_info(path, &w, &h) || w != NVN_SAVE_PREVIEW_WIDTH || h != NVN_SAVE_PREVIEW_HEIGHT)
        return 0;
    uint8_t *rgba = rt_image_rgba(path, &w, &h);
    uint32_t id = rgba && w == NVN_SAVE_PREVIEW_WIDTH && h == NVN_SAVE_PREVIEW_HEIGHT ?
                  nvn_save_preview_upload(oldest, rgba) : 0;
    rt_image_free(rgba);
    if (!id) return 0;

    // Keep the native TextureInfo type and dimensions. Point its material at the decoded image.
    uint64_t info = archive_pictures[oldest].texture_info;
    if (!info) archive_pictures[oldest].texture_info = info = (uintptr_t)hle_alloc(0x18);
    memcpy((void *)(uintptr_t)info, (const void *)(uintptr_t)view.picture_template, 0x18);
    ST64(info + 8, id);
    archive_pictures[oldest].loaded = true;
    return info;
}

static void bind_picture(uint64_t pane, uint64_t map, const ScLoadEntry *entry, unsigned original_slot) {
    uint64_t texture = entry->slot < 0 && map ? archive_picture(entry) :
                       entry->slot >= 0 && entry->slot < 8 ? view.pictures[entry->slot] : 0;
    // Keep an unrecognized native picture at its original row rather than relabelling it.
    bool shown = map ? texture != 0 : entry->slot == (int)original_slot;
    if (texture && map && LD64(map + 8) != texture) ST64(map + 8, texture);
    uint8_t flags = LD8(pane + 0x58);
    if ((flags & 1u) != shown) ST8(pane + 0x58, (flags & ~1u) | 0x10u | shown);
}

static void refresh_pictures(void) {
    // Capture every native source before replacing any of the destinations.
    for (unsigned i = 0; i < ROWS; i++) {
        uint64_t resource = picture_resource(i);
        unsigned slot = view.slots[i];
        if (!view.pictures[slot] && LD8(resource + 8)) {
            uint64_t map = picture_map(LD64(resource + 0x18));
            if (map) view.pictures[slot] = LD64(map + 8);
            if (!view.picture_template && view.pictures[slot]) view.picture_template = view.pictures[slot];
        }
    }
    for (unsigned i = 0; i < ROWS; i++) {
        uint64_t pane = view.row_panes[i][2];
        uint64_t map = picture_map(LD64(picture_resource(i) + 0x18));
        bind_picture(pane, map, &view.entries[view.first + i], view.slots[i]);
    }
    if (view.pinned) {
        uint64_t pane = view.confirm_panes[2];
        uint64_t map = picture_map(LD64(view.screen + 0x3740));
        bind_picture(pane, map, &view.checkpoint, view.slots[view.pinned_row]);
    }
}

static void bind_rows(Cpu *cpu) {
    for (int i = 0; i < ROWS; i++) {
        const ScLoadEntry *item = &view.entries[view.first + i];
        rt_native_history_draw(cpu, view.row_panes[i], item);
    }
    refresh_pictures();
}

static bool native_history_load_mode(void) {
    unsigned mode = LD32(g_site.native_history_mode);
    return mode == 1 || mode == 2;
}

void rt_native_history_tick(Cpu *cpu) {
    uint64_t screen = cpu->x[19];
    if (screen != view.screen || !screen || !framepace_save_load_ui()) return;
    if (!native_history_load_mode() || LD8(g_site.history_dialog_done)) return;

    if (!view.initialized) {
        view.initialized = true;
        view.active = initialize(cpu, screen);
        if (view.active) bind_rows(cpu);
    }
    if (!view.active) return;
    refresh_pictures();
    if (menu_input_captured()) return;
    int focus = (int32_t)LD32(g_site.native_history_focus);
    if (view.pinned) {
        uint64_t animation = LD64(screen + 0x36a8);
        if (focus < 0 || !animation || LD32(animation + 0x20)) return;
        view.pinned = false;
        bind_rows(cpu);
    }
}

// The move search has reached the edge of the six physical rows. Scroll the catalogue while
// leaving the native focus on that same row, including when its last checkpoint is reached.
bool rt_native_history_edge(Cpu *cpu, uint64_t control, uint32_t dir) {
    if (!view.active || view.pinned || dir > 1 || !framepace_save_load_ui() ||
        !native_history_load_mode() || LD8(g_site.history_dialog_done) || menu_input_captured()) return false;
    int row = dir ? ROWS - 1 : 0;
    Cpu call = *cpu;
    call.x[0] = view.screen;
    call.x[1] = FIRST_BUTTON + row;
    guest_call(&call, g_site.native_history_button);
    if (!call.x[0] || LD64(control + 0x48) != call.x[0]) return false;

    int next = view.first + (dir ? 1 : -1);
    if (next >= 0 && next <= view.count - ROWS) {
        view.first = next;
        bind_rows(cpu);
        LOG("[native-history] first visible %d, selected %d of %d\n",
            next + 1, next + row + 1, view.count);
    }
    return true;
}

void rt_native_history_pick(Cpu *cpu, uint64_t screen, uint32_t row) {
    if (!view.active || view.screen != screen || !native_history_load_mode() || row >= ROWS) return;
    view.checkpoint = view.entries[view.first + row];
    view.pinned_row = (int)row;
    view.pinned = true;
    rt_native_history_draw(cpu, view.confirm_panes, &view.checkpoint);
    refresh_pictures();
    LOG("[native-history] selected %d of %d, checkpoint %.64s\n",
        view.first + (int)row + 1, view.count, view.checkpoint.save.id);
}

// The save about to load is one the disk doesn't read: said on screen.
static bool row_unreadable(Cpu *cpu) {
    uint64_t manager = g_site.history_save_manager ? LD64(g_site.history_save_manager) : 0;
    unsigned row = g_site.history_dialog_row ? LD32(g_site.history_dialog_row) : ROWS;
    if (!manager || row >= ROWS || (view.active && view.pinned && view.checkpoint.slot < 0)) return false;
    uint64_t record = slot_record(cpu, manager, row);
    unsigned slot = view.active && view.pinned ? (unsigned)view.checkpoint.slot
                  : record && LD8(record + 0x300) ? LD32(record + 0x2fc) : 8;
    if (slot >= 8 || fs_slot_readable(slot)) return false;
    LOG("[fs] save slot %u can't be read: not loaded\n", slot);
    save_unreadable_notice();
    return true;
}

bool rt_native_history_accept(Cpu *cpu) {
    // (taken for Cancel: back to the list, with the other saves. A start only refused leaves the dialog dead. The game reads
    // no more of the button than its number, and keeps the button: it gets another one here, its own stays a start)
    static const uint32_t cancel[0x48 / 4] = {[0x44 / 4] = CANCEL_BUTTON};
    if (cpu->x[1] && g_site.native_history_mode && native_history_load_mode() && LD32(cpu->x[1] + 0x44) == START_BUTTON &&
        row_unreadable(cpu)) cpu->x[1] = (uint64_t)(uintptr_t)cancel;
#ifdef __linux__
    if (cpu->x[1] && g_site.native_history_mode && !native_history_load_mode() && LD32(cpu->x[1] + 0x44) == START_BUTTON &&
        fs_save_refused()) cpu->x[1] = (uint64_t)(uintptr_t)cancel;
#endif
    if (!view.active || view.screen != cpu->x[0] || !cpu->x[1] || !native_history_load_mode()) return true;
    unsigned button = LD32(cpu->x[1] + 0x44);
    if (button == CANCEL_BUTTON) view.pinned = false;
    if (button != START_BUTTON) return true;
    int row = (int32_t)LD32(g_site.history_dialog_row);
    if (view.pinned && row == view.pinned_row &&
        fs_history_play_native(view.checkpoint.save.id, view.checkpoint.slot, view.slots[row], view.master)) return true;
    LOG("[native-history] checkpoint could not be armed for native confirmation\n");
    rt_native_history_bad_checkpoint();
    return false;
}
