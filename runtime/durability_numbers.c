// The durability numbers the gear icons show, read from the game as it draws them (runtime/durability_numbers.h,
// runtime/ui/durability_numbers.mm). The pouch's grid is read through the game's own per-pane draws
// (runtime/ui_layout.c's hook) and the quick selector's row at the UI draw chain; every other screen is left alone, and
// nothing in the game is written.
//
// What is shown: each visible pouch item's remaining durability, its +0x20, in hundredths of a point (940: 9.4, 1700:
// 17), which the game's own setter keeps current on every hit (tools/patches.py _no_wear). A weapon's modifier and the
// Master Sword's awakening change the value itself, so the number needs no maximum to be right: an awake Master Sword
// reads up to 188 where ActorInfo has 40, and nothing has to be looked up or remembered.
//
// Where the cells are: the pouch is 20 fixed part instances (PaPage20_00's Pa_Btn_00.._19, each PaIconBtn_00 with its
// Pa_Icon_00), and the quick selector builds its row of PaShortCutIcon_00 instances at run time, which its own list
// object hands out by index (the accessor in tools/game_sites.py's quick_cell, already used by
// runtime/pc_cursor.c's dump). Both are read at their live geometry, so a cell's opening animation, page slide or
// focus scaling is in the numbers as it is in the icons.
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include "durability_numbers.h"
#include "game_sites.h"
#include "hle.h"
#include "nvn/output_scale.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

// The two screens this draws in (1.9.0, as runtime/pc_cursor.c and runtime/quick_replace.c identify them).
#define DURA_POUCH_VTABLE    0x7001cf9ad8ull  // the pause menu's inventory page, screen 0x2e
#define DURA_SELECTOR_VTABLE 0x7001cf51d8ull  // MainShortCut_00, screen 0x2d
#define DURA_STALE_NS 200000000ull            // (a screen drawing at 30 fps refreshes well inside this)

typedef struct {
    uint64_t icons[3];  // the cell's Pa_IconNow_00 as findable at read time (3 layout candidates)
    int points;
    bool collected;     // its live rect was seen in a pane draw this frame
} SelectorCellInfo;

static DurabilitySnapshot g_snapshot;
static _Atomic unsigned g_seq;     // (odd while the game thread writes)
static _Atomic uint64_t g_published_ns;
static uint64_t g_done_selector = UINT64_MAX;       // (the frame the selector's items were read)
static uint64_t g_selector_pane_frame = UINT64_MAX; // (the frame the selector's panes started drawing)
static uint64_t g_entry_frame = UINT64_MAX;         // (the frame whose first UI draw has passed)
static uint64_t g_page_frame = UINT64_MAX;          // (the frame the pouch page's items were read for)
static int g_page_points[20];                       // (the page's items: the hook only takes geometry, never a guest call)
static float g_page_occlude[DURA_OCCLUDE_MAX][4];
static int g_page_occlude_count;
static uint8_t g_page_text_alpha = 255;
static _Thread_local bool g_drawing_pouch;
static _Thread_local bool g_drawing_selector;
static SelectorCellInfo g_selector_cells[DURA_CELLS_MAX];
static int g_selector_count;
static float g_selector_clip[4];
static bool g_selector_has_clip;
static DurabilitySnapshot g_cells;          // (the pouch/selector cells of the frame being drawn)
static uint64_t g_cells_frame = UINT64_MAX;

RT_ON_RESET(durability_numbers_reset) {
    g_published_ns = 0;
    g_seq = 0;
    g_done_selector = UINT64_MAX;
    g_selector_pane_frame = UINT64_MAX;
    g_drawing_selector = false;
    g_selector_count = 0;
    memset(g_selector_cells, 0, sizeof g_selector_cells);
    memset(g_selector_clip, 0, sizeof g_selector_clip);
    g_selector_has_clip = false;
    g_entry_frame = UINT64_MAX;
    g_page_frame = UINT64_MAX;
    for (int i = 0; i < 20; i++) g_page_points[i] = -1;
    g_page_occlude_count = 0;
    g_page_text_alpha = 255;
    g_drawing_pouch = false;
    g_cells_frame = UINT64_MAX;
    memset(&g_cells, 0, sizeof g_cells);
}

static bool range(uint64_t p, uint64_t n) {
    return p >= GUEST_LO && p < GUEST_HI && n <= GUEST_HI - p;
}

// A guest call on an owned Cpu copy, as runtime/quick_inventory_sort.c does it.
static uint64_t call(Cpu *c, uint64_t fn, uint64_t a, uint64_t b, uint64_t d) {
    Cpu t = *c;
    t.x[0] = a, t.x[1] = b, t.x[2] = d, t.x[3] = 0;
    guest_call(&t, fn);
    return t.x[0];
}

// nn::ui2d::Pane: its children's list head at +0x20 (a link is 8 bytes into each child, the next link at +0), its name
// at +0xb8 (runtime/hle/framepace.c's shop_walk documents the same layout).
static bool pane_is(uint64_t pane, const char *name) {
    return !strncmp((const char *)(uintptr_t)(pane + 0xb8), name, 24) && strlen(name) < 24;
}

static uint64_t find_pane(uint64_t pane, const char *name, unsigned depth, unsigned *budget) {
    if (!depth || !*budget || !range(pane, 0xd1)) return 0;
    --*budget;
    if (pane_is(pane, name)) return pane;
    uint64_t end = pane + 0x20, link = LD64(end);
    while (link != end && *budget && range(link, 0x10)) {
        uint64_t found = find_pane(link - 8, name, depth - 1, budget);
        if (found) return found;
        uint64_t next = LD64(link);
        if (next == link) break;
        link = next;
    }
    return 0;
}

// A pane's drawn rect, in layout units: its centre (+0x7c/+0x8c), size (+0x50/+0x54) and the basis of its global
// matrix (+0x70..+0x84), as runtime/pc_cursor.c's options_box does it. Rotation is not expected in these layouts.
static bool pane_rect(uint64_t pane, float out[4]) {
    if (!range(pane, 0xf8)) return false;
    float w = *(const float *)(uintptr_t)(pane + 0x50), h = *(const float *)(uintptr_t)(pane + 0x54);
    float cx = *(const float *)(uintptr_t)(pane + 0x7c), cy = *(const float *)(uintptr_t)(pane + 0x8c);
    float m00 = fabsf(*(const float *)(uintptr_t)(pane + 0x70)), m01 = fabsf(*(const float *)(uintptr_t)(pane + 0x74));
    float m10 = fabsf(*(const float *)(uintptr_t)(pane + 0x80)), m11 = fabsf(*(const float *)(uintptr_t)(pane + 0x84));
    if (!isfinite(w) || !isfinite(h) || !isfinite(cx) || !isfinite(cy) || !isfinite(m00) || !isfinite(m01) ||
        !isfinite(m10) || !isfinite(m11))
        return false;
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || fabsf(cx) > 4096 || fabsf(cy) > 4096) return false;
    float hw = (m00 * w + m01 * h) * .5f, hh = (m10 * w + m11 * h) * .5f;
    if (!isfinite(hw) || !isfinite(hh) || hw <= 0 || hh <= 0) return false;
    out[0] = cx - hw, out[1] = cy - hh, out[2] = cx + hw, out[3] = cy + hh;
    return true;
}

static bool rect_ok(const float r[4]) {
    return isfinite(r[0]) && isfinite(r[1]) && isfinite(r[2]) && isfinite(r[3]) && r[2] > r[0] && r[3] > r[1];
}

// The screen's own layout: the wrapper at +0x30, whose layout's root pane is at +0x18 (runtime/pc_cursor.c).
static uint64_t screen_root(uint64_t screen) {
    uint64_t layout = range(screen, 0x38) ? LD64(screen + 0x30) : 0;
    return range(layout, 0x20) ? LD64(layout + 0x18) : 0;
}

// The clip the screen draws its cells in (N_Cut_00 in both layouts). The pause menu's tree holds other panes of the
// same name (its off-screen pages are copies at +-1400), so only a cut that is on screen will do. Without it nothing is
// shown: a number outside the screen's own cut would sit over the frame, which is the one thing this must never do.
static uint64_t find_cut(uint64_t pane, unsigned depth, unsigned *budget, float out[4]) {
    if (!depth || !*budget || !range(pane, 0xd1)) return 0;
    --*budget;
    if (pane_is(pane, "N_Cut_00")) {
        float r[4];
        if (pane_rect(pane, r) && rect_ok(r) && fabsf(r[0]) < 1000.f && fabsf(r[2]) < 1000.f) {
            memcpy(out, r, sizeof r);
            return pane;
        }
    }
    uint64_t end = pane + 0x20, link = LD64(end);
    while (link != end && *budget && range(link, 0x10)) {
        uint64_t found = find_cut(link - 8, depth - 1, budget, out);
        if (found) return found;
        uint64_t next = LD64(link);
        if (next == link) break;
        link = next;
    }
    return 0;
}

static bool screen_clip(uint64_t screen, float out[4]) {
    uint64_t root = screen_root(screen);
    if (!root) return false;
    unsigned budget = 8192;
    return find_cut(root, 24, &budget, out) != 0;
}

// A gear item's remaining durability, in hundredths (940: 9.4, 1700: 17): -1 when it has none to show (not gear, no
// value, or the One-Hit Obliterator). The exact value needs no maximum: the item itself holds it (+0x20), so an awake
// Master Sword (188), its plain one (40) and every modifier are right without anything to look up or remember.
static int item_points(uint64_t item) {
    if (!range(item, 0x90)) return -1;
    int type = (int32_t)LD32(item + 0x18);
    if (type != 0 && type != 1 && type != 3) return -1;
    int value = (int32_t)LD32(item + 0x20);
    if (value < 0) return -1;
    const char *actor = (const char *)(uintptr_t)LD64(item + 0x30);
    if (range((uint64_t)(uintptr_t)actor, 17) && !strncmp(actor, "Weapon_Sword_502", 16)) return -1;  // (the One-Hit Obliterator)
    return value;
}

static void add_cell(DurabilitySnapshot *s, const float rect[4], int points) {
    if (s->count >= DURA_CELLS_MAX || points < 0 || !rect_ok(rect)) return;
    DurabilityCell *cell = &s->cells[s->count++];
    cell->x0 = rect[0], cell->y0 = rect[1], cell->x1 = rect[2], cell->y1 = rect[3];
    cell->points = points;
}


static void selector_cell_candidates(uint64_t cell, SelectorCellInfo *out) {
    memset(out->icons, 0, sizeof out->icons);
    if (!range(cell, 0x60)) return;
    uint64_t roots[3] = {0, 0, 0};
    // MainShortCut_00 leaves cell + 0x10 null (Pa_ShortCutNow_00 has no AnimButton) and stores the row's
    // PaShortCutIcon_00 Layout* directly at cell + 0x08; lists with AnimButtons populate cell + 0x10 as well.
    uint64_t cell_layout = LD64(cell + 0x08);
    if (range(cell_layout, 0x20) && range(LD64(cell_layout + 0x18), 0x20)) roots[0] = LD64(cell_layout + 0x18);
    uint64_t p = LD64(cell + 0x10);
    if (range(p, 0x28)) {
        if (range(LD64(p + 0x18), 0x20)) roots[1] = LD64(p + 0x18);
        uint64_t layout = LD64(p + 0x20);
        if (range(layout, 0x20) && range(LD64(layout + 0x18), 0x20)) roots[2] = LD64(layout + 0x18);
    }
    for (unsigned i = 0; i < 3; i++) {
        if (!roots[i]) continue;
        unsigned budget = 128;
        uint64_t icon = find_pane(roots[i], "Pa_IconNow_00", 12, &budget);
        if (icon) out->icons[i] = icon;
    }
}

static bool selector_cell_rect(const SelectorCellInfo *info, float out[4]) {
    for (unsigned i = 0; i < 3; i++) {
        if (info->icons[i] && pane_rect(info->icons[i], out) && rect_ok(out)) return true;
    }
    return false;
}

// Is that screen manager slot up and drawing? Matches the game's layout draw gate (0x7000f6f690 / runtime/ui_layout.c):
// +0x100 set, +0x102 clear, +0xfe non-zero (opening, open, or closing), and +0xff != 2.
static uint64_t screen_at(uint32_t id) {
    if (!g_site.screen_mgr) return 0;
    uint64_t mgr = LD64(g_site.screen_mgr);
    if (!range(mgr, 0x38)) return 0;
    uint32_t count = LD32(mgr + 0x28);
    uint64_t screens = LD64(mgr + 0x30);
    if (id >= count || count > 256 || !screens || !range(screens, (uint64_t)count * 8)) return 0;
    uint64_t screen = LD64(screens + (uint64_t)id * 8);
    return range(screen, 0x104) ? screen : 0;
}

static bool screen_obj_drawing(uint64_t screen) {
    return screen && LD8(screen + 0x100) && !LD8(screen + 0x102) && LD8(screen + 0xfe) && LD8(screen + 0xff) != 2;
}

static bool screen_drawing(uint32_t id) {
    return screen_obj_drawing(screen_at(id));
}

// Full-screen or non-grid modals over the pause menu (0x30..0x38, 0x3a, 0x3e, 0x3f): hide all pouch numbers while
// they are up. In-place pouch popups (0x39 SystemWindow, 0x3b recipe, 0x3c warning, 0x3d champion) leave the outer
// grid visible, so only numbers overlapping their live popup boxes are occluded.
static bool pouch_full_modal_drawing(void) {
    for (uint32_t id = 0x30; id <= 0x3f; id++) {
        if (id == 0x39 || id == 0x3b || id == 0x3c || id == 0x3d) continue;
        if (screen_drawing(id)) return true;
    }
    return false;
}

static bool pane_visible(uint64_t pane) {
    return range(pane, 0xd1) && (LD8(pane + 0x58) & 1);
}

static bool is_popup_occluder(uint64_t pane, const char *name) {
    if (!strncmp(name, "W_Base_", 7) || !strncmp(name, "W_Decide_", 9) || !strncmp(name, "W_Pict_", 7) ||
        !strncmp(name, "W_Shadow_", 9) || !strncmp(name, "N_Adjust_", 9) || !strncmp(name, "Pa_RecipeIcon_", 14))
        return true;
    if (!strncmp(name, "T_Text_", 7)) {
        uint64_t text = range(pane, 0xe8) ? LD64(pane + 0xe0) : 0;
        return range(text, 2) && LD16(text) != 0;
    }
    return false;
}

static void walk_popup_occlusions(uint64_t pane, unsigned depth, unsigned *budget, uint8_t *capture_alpha) {
    if (!depth || !*budget || !pane_visible(pane)) return;
    --*budget;
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    if (!strncmp(name, "P_Capture_00", 13)) {
        uint8_t a = LD8(pane + 0x5a);
        if (a > *capture_alpha) *capture_alpha = a;
    } else if (g_page_occlude_count < DURA_OCCLUDE_MAX && is_popup_occluder(pane, name)) {
        float rect[4];
        if (pane_rect(pane, rect) && rect_ok(rect)) {
            memcpy(g_page_occlude[g_page_occlude_count], rect, sizeof rect);
            g_page_occlude_count++;
        }
    }
    uint64_t end = pane + 0x20, link = LD64(end);
    while (link != end && *budget && range(link, 0x10)) {
        walk_popup_occlusions(link - 8, depth - 1, budget, capture_alpha);
        uint64_t next = LD64(link);
        if (next == link) break;
        link = next;
    }
}

static void update_pouch_overlays(void) {
    static const uint32_t popups[] = {0x39, 0x3b, 0x3c, 0x3d};
    g_page_occlude_count = 0;
    uint8_t capture_alpha = 0;
    for (unsigned i = 0; i < sizeof popups / sizeof *popups; i++) {
        uint64_t s = screen_at(popups[i]);
        if (!screen_obj_drawing(s)) continue;
        uint64_t root = screen_root(s);
        if (!root) continue;
        unsigned budget = 512;
        walk_popup_occlusions(root, 12, &budget, &capture_alpha);
    }
    uint32_t dim = capture_alpha >= 128 ? 115u : ((uint32_t)capture_alpha * 115u) / 128u;
    g_page_text_alpha = (uint8_t)(255u - dim);
}

// The snapshot the overlay reads (one for both screens; see durability_numbers_read).
static void publish_snapshot(const DurabilitySnapshot *s) {
    unsigned seq = atomic_load_explicit(&g_seq, memory_order_relaxed);
    atomic_store_explicit(&g_seq, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    g_snapshot = *s;
    atomic_store_explicit(&g_published_ns, plat_now_ns(), memory_order_relaxed);
    atomic_store_explicit(&g_seq, seq + 2, memory_order_release);
}

static void clear_pouch_snapshot(void) {
    for (int i = 0; i < 20; i++) g_page_points[i] = -1;
    g_page_occlude_count = 0;
    g_page_text_alpha = 255;
    DurabilitySnapshot empty;
    memset(&empty, 0, sizeof empty);
    empty.kind = DURA_KIND_POUCH;
    publish_snapshot(&empty);
}


static bool game_190(void) {  // (once: the version does not change while the game runs)
    static int ok = -1;
    if (ok < 0) ok = !strcmp(g_game_version, "1.9.0");
    return ok != 0;
}

// The cells as the game draws them (runtime/ui_layout.c's per-pane hook, every pane of every layout). The pane
// being drawn is the one on screen, so the page ring and the cut do not have to be guessed: for the pouch each
// Pa_Btn_XX is a cell whose item comes from +0x3628; for the quick selector each N_Cut_00 and Pa_IconNow_00 supplies
// its live rect after CalculateMtx. The cells of the frame are collected and published as they come.

// The page's percentages, read once per frame from the same place the quick selector's are (the UI draw chain runs
// before the frame's layouts). The pane hook below then only adds the geometry of the cells the game draws: calling
// into the game from inside its own pane draw, once per cell, is what made the pouch crash.
static void pouch_page_read(Cpu *c, uint64_t screen) {
    extern uint64_t renderer_present_count(void);
    uint64_t frame = renderer_present_count();
    if (frame == g_page_frame) return;
    g_page_frame = frame;
    for (int i = 0; i < 20; i++) g_page_points[i] = -1;
    // Only the inventory tab (+0x3a48 == 0) shows the pouch grid; system and adventure log clear the numbers at once.
    if ((int32_t)LD32(screen + 0x3a48) != 0) {
        clear_pouch_snapshot();
        return;
    }
    if (!g_site.pouch_page_count || !g_site.pouch_page_item) return;
    uint64_t data = LD64(screen + 0x3628);
    if (!range(data, 0x4449c)) return;
    int tab = (int32_t)LD32(screen + 0x365c), tabs = (int32_t)LD32(data + 0x44498);
    if (tabs < 1 || tabs > 50 || tab < 0 || tab >= tabs) return;
    int count = (int32_t)call(c, g_site.pouch_page_count, data, (uint64_t)tab, 0);
    if (count < 0 || count > 20) return;
    for (int slot = 0; slot < count; slot++) {
        uint64_t item = call(c, g_site.pouch_page_item, data, (uint64_t)tab, (uint64_t)slot);
        g_page_points[slot] = item_points(item);

    }
    update_pouch_overlays();
}

static void pouch_pane_draw(Cpu *c) {
    uint64_t pane = c->x[0];
    if (!range(pane, 0xd1)) return;
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    if (memcmp(name, "Pa_Btn_", 7) || name[7] < '0' || name[7] > '9' || name[8] < '0' || name[8] > '9' || name[9])
        return;
    if ((int32_t)LD32(g_site.pause_state) != 2 || pouch_full_modal_drawing()) return;
    // The cells are named down the columns (PaPage20_00: index = column * 4 + row) while the pouch's items come row
    // by row, five to a row: a cell's name has to be turned into the item slot that way round.
    int cell = (name[7] - '0') * 10 + (name[8] - '0');
    int slot = (cell % 4) * 5 + (cell / 4);
    if (slot < 0 || slot >= 20) return;
    int points = g_page_points[slot];
    if (points < 0) return;
    float rect[4];
    unsigned budget = 32;
    uint64_t icon = find_pane(pane, "Pa_Icon_00", 4, &budget);
    if (!icon || !pane_rect(icon, rect) || !rect_ok(rect)) return;
    // The pause menu draws the page twice: the grid on the left, and a second copy shifted into the preview area on the
    // right (same cells, same names, no icons). Only the grid's own cells are wanted.
    float cx = (rect[0] + rect[2]) * .5f, cy = (rect[1] + rect[3]) * .5f;
    if (!(cx > -560.f && cx < -20.f && fabsf(cy) < 420.f)) return;
    extern uint64_t renderer_present_count(void);
    uint64_t frame = renderer_present_count();

    if (frame != g_cells_frame) {  // (a new frame: start its cells from nothing)
        g_cells_frame = frame;
        memset(&g_cells, 0, sizeof g_cells);  // (no clip: the overlay clips to the window, and these are drawn cells)
        g_cells.kind = DURA_KIND_POUCH;
        g_cells.extra_y = output_ui_extra_y();
        g_cells.occlude_count = g_page_occlude_count;
        if (g_page_occlude_count > 0)
            memcpy(g_cells.occlude, g_page_occlude, (size_t)g_page_occlude_count * sizeof g_page_occlude[0]);
        g_cells.text_alpha = g_page_text_alpha;
    }

    add_cell(&g_cells, rect, points);
    publish_snapshot(&g_cells);
}

static void clear_selector_snapshot(uint64_t frame) {
    g_selector_count = 0;
    g_selector_has_clip = false;
    g_done_selector = frame;
    g_selector_pane_frame = frame;
    g_cells_frame = frame;
    memset(&g_cells, 0, sizeof g_cells);
    g_cells.kind = DURA_KIND_SELECTOR;
    publish_snapshot(&g_cells);
}

static void selector_page_read(Cpu *c, uint64_t screen, uint64_t frame) {
    if (frame == g_done_selector) return;
    g_done_selector = frame;
    g_selector_count = 0;
    g_selector_has_clip = false;
    if (!g_site.quick_cell) return;
    uint64_t list = LD64(screen + 0x37a8);
    int count = (int32_t)LD32(screen + 0x3880);
    if (!range(list, 0x40) || count <= 0 || count > 20) return;
    int extra = (int32_t)LD32(screen + 0x3884) == -1 ? 1 : 0;  // (the unequip cell, when the category has one)
    int visual = count + extra;
    if (visual > DURA_CELLS_MAX) visual = DURA_CELLS_MAX;
    // The screen's cursor -> slot map. It must be a permutation of the visible slots (with -1 for the unequip cell):
    // until the game has filled it in, its entries are all equal and one item's number would land on every icon.
    int slots[DURA_CELLS_MAX];
    for (int i = 0; i < visual; i++) {
        slots[i] = (int32_t)LD32(screen + 0x3884 + i * 4);
        if (slots[i] < -1 || slots[i] >= count) return;
        for (int j = 0; j < i; j++)
            if (slots[j] == slots[i]) return;
    }
    g_selector_has_clip = screen_clip(screen, g_selector_clip);
    DurabilitySnapshot pre;
    memset(&pre, 0, sizeof pre);
    pre.kind = DURA_KIND_SELECTOR;
    pre.extra_y = 0;
    if (g_selector_has_clip) memcpy(pre.clip, g_selector_clip, sizeof pre.clip);
    for (int i = 0; i < visual && g_selector_count < DURA_CELLS_MAX; i++) {
        if (slots[i] < 0) continue;
        int points = item_points(LD64(screen + 0x37c8 + slots[i] * 8));
        if (points < 0) continue;
        uint64_t cell = call(c, g_site.quick_cell, list, (uint64_t)i, 0);
        SelectorCellInfo *info = &g_selector_cells[g_selector_count];
        selector_cell_candidates(cell, info);
        info->points = points;
        info->collected = false;
        g_selector_count++;
        float rect[4];
        if (g_selector_has_clip && selector_cell_rect(info, rect)) add_cell(&pre, rect, points);
    }
    if (pre.count > 0) {
        g_cells = pre;
        g_cells_frame = frame;
        publish_snapshot(&g_cells);
    }
}

static void selector_pane_draw(Cpu *c) {
    if ((int32_t)LD32(g_site.pause_state) != 4 || screen_drawing(0xb)) return;
    uint64_t pane = c->x[0];
    if (!range(pane, 0xd1) || !pane_visible(pane)) return;
    extern uint64_t renderer_present_count(void);
    uint64_t frame = renderer_present_count();
    if (pane_is(pane, "N_Cut_00")) {
        float r[4];
        if (pane_rect(pane, r) && rect_ok(r) && fabsf(r[0]) < 1000.f && fabsf(r[2]) < 1000.f) {
            memcpy(g_selector_clip, r, sizeof r);
            g_selector_has_clip = true;
            if (frame == g_selector_pane_frame && g_cells.kind == DURA_KIND_SELECTOR) {
                memcpy(g_cells.clip, r, sizeof r);
                publish_snapshot(&g_cells);
            }
        }
        return;
    }
    if (!pane_is(pane, "Pa_IconNow_00")) return;
    for (int k = 0; k < g_selector_count; k++) {
        SelectorCellInfo *info = &g_selector_cells[k];
        if (info->collected) continue;
        int matched = -1;
        for (unsigned r = 0; r < 3; r++) {
            if (info->icons[r] == pane) {
                matched = (int)r;
                break;
            }
        }
        if (matched < 0) continue;
        float rect[4];
        if (!pane_rect(pane, rect) || !rect_ok(rect)) return;
        info->collected = true;
        if (frame != g_selector_pane_frame) {
            g_selector_pane_frame = frame;
            g_cells_frame = frame;
            memset(&g_cells, 0, sizeof g_cells);
            g_cells.kind = DURA_KIND_SELECTOR;
            g_cells.extra_y = 0;
            if (g_selector_has_clip) memcpy(g_cells.clip, g_selector_clip, sizeof g_cells.clip);
        }
        add_cell(&g_cells, rect, info->points);
        publish_snapshot(&g_cells);
        return;
    }
}

void rt_durability_pane_draw(Cpu *c) {
    if (!g_settings.item_durability_pct || !game_190()) return;
    if (g_drawing_pouch) pouch_pane_draw(c);
    else if (g_drawing_selector) selector_pane_draw(c);
}

// The first draw of each frame clears the snapshot unless the current screen's pane draws already filled it; both
// the pouch and the quick selector collect live pane geometry through rt_durability_pane_draw after CalculateMtx.
void rt_durability_numbers_ui_draw(Cpu *c) {
    g_drawing_pouch = false;
    if (!g_settings.item_durability_pct) return;
    if (strcmp(g_game_version, "1.9.0")) return;
    extern uint64_t renderer_present_count(void);
    uint64_t frame = renderer_present_count();
    if (frame != g_entry_frame) {
        g_entry_frame = frame;
        if (frame != g_cells_frame) {  // (the pause state is already gone while the menu is still closing)
            clear_pouch_snapshot();
        }
    }
    uint64_t screen = c->x[0];
    if (!range(screen, 0x38e8)) return;
    // The pouch's page: read here, once a frame, before the layouts draw; the pane hook below only adds the geometry.
    // When the pouch is closing (+0xfe != 2) or a full modal (0x30..0x38, 0x3a, 0x3e, 0x3f) is drawing, clear
    // g_page_points too so the pane hook cannot republish stale cells. In-place popups (0x39, 0x3b, 0x3c, 0x3d)
    // keep the outer grid's numbers visible and supply occlusion bounds for the popup box.
    if (LD64(screen) == DURA_POUCH_VTABLE) {
        g_drawing_pouch = true;
        if (LD8(screen + 0xfe) == 2 && (int32_t)LD32(g_site.pause_state) == 2 && !pouch_full_modal_drawing())
            pouch_page_read(c, screen);
        else
            clear_pouch_snapshot();
        return;
    }
    if ((int32_t)LD32(g_site.pause_state) == 2 && g_cells_frame == frame && g_cells.count > 0 &&
        (screen == screen_at(0x39) || screen == screen_at(0x3b) || screen == screen_at(0x3c) ||
         screen == screen_at(0x3d))) {
        update_pouch_overlays();
        g_cells.occlude_count = g_page_occlude_count;
        if (g_page_occlude_count > 0)
            memcpy(g_cells.occlude, g_page_occlude, (size_t)g_page_occlude_count * sizeof g_page_occlude[0]);
        g_cells.text_alpha = g_page_text_alpha;
        publish_snapshot(&g_cells);
    }
    if (LD64(screen) != DURA_SELECTOR_VTABLE || (int32_t)LD32(g_site.pause_state) != 4) return;
    if (LD8(screen + 0x38e4) == 2 || screen_drawing(0xb)) {
        clear_selector_snapshot(frame);
        return;
    }
    g_drawing_selector = true;
    selector_page_read(c, screen, frame);
}

bool durability_numbers_read(DurabilitySnapshot *out) {
    if (!out || !g_settings.item_durability_pct) return false;
    uint64_t published = atomic_load_explicit(&g_published_ns, memory_order_relaxed);
    if (!published || plat_now_ns() - published > DURA_STALE_NS) return false;
    for (int attempt = 0; attempt < 8; attempt++) {
        unsigned before = atomic_load_explicit(&g_seq, memory_order_acquire);
        if (before & 1) continue;
        *out = g_snapshot;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&g_seq, memory_order_relaxed) == before) return out->count > 0;
    }
    return false;
}

bool durability_numbers_active(void) {
    DurabilitySnapshot snap;
    return durability_numbers_read(&snap);
}
