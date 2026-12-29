#include <stdbool.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include "ui_layout.h"
#include "platform.h"
#include "nvn/output_scale.h"
#include "game_sites.h"
#include "hle.h"
#include "kernel.h"
#include "korok_sensor.h"
#include "settings.h"
#include "framepace.h"
#include "nvn/nvn.h"
#include "nvn/hud_scale.h"
#include "pc_cursor.h"

static bool ui_range(uint64_t p, uint64_t n) {
    return p >= GUEST_LO && p < GUEST_HI && n <= GUEST_HI - p;
}

// MiniMap's native animation chooses the map presentation before pause state catches up.
// Frame zero is the full map; its end frame is the minimap, also while opening the inventory.
int ui_layout_map_mode(uint64_t screen) {
    if (strcmp(g_game_version, "1.9.0") || !ui_range(screen, 0x3648)) return -1;
    uint64_t animation = *(uint64_t *)(uintptr_t)(screen + 0x3640);
    if (!ui_range(animation, 0x24)) return -1;
    uint64_t resource = *(uint64_t *)(uintptr_t)(animation + 0x18);
    if (!ui_range(resource, 0xa)) return -1;
    unsigned end = *(uint16_t *)(uintptr_t)(resource + 8);
    float frame = *(float *)(uintptr_t)(animation + 0x20);
    if (!end || !isfinite(frame)) return -1;
    return frame == 0 ? 1 : frame == end ? 0 : -1;
}

static _Thread_local unsigned pane_draw_depth, layout_kind;  // (the scope of the layout being drawn, and its screen:)
static _Thread_local uint64_t layout_screen;
static _Thread_local bool layout_is_minimap, layout_bubbles;  // (layout_bubbles: MainScreen3D_00 or Message3D_00)
static _Thread_local bool in_screen_pane;  // (drawing Pa_GanbariEx_00's subtree: rt_ui_layout_pane_draw)
// (drawing Pa_Ganbari_00's subtree, the stamina wheel over Link, and its offset off Link's point: #1552)
static _Thread_local float wheel_x;
static _Thread_local bool in_wheel;
static _Thread_local unsigned layout_scope;     // (the screen's own scope kind, ui_layout_begin)
static _Thread_local uint64_t layout_mirror;    // (MainScreen3D_00's root pane with Mirrored world: ui_mirror_marker)
static _Thread_local uint64_t mirror_level;     // (the pane whose children are the markers: the root, or a group in it)
static _Thread_local uint64_t mirror_entry;     // (the marker ui_mirror_marker is drawing: the gate's re-entry for it)
static _Thread_local bool mirror_inside;
static _Thread_local uint64_t korok_legend_root[2];
RT_ON_RESET(ui_layout_reset) {
    memset(korok_legend_root, 0, sizeof korok_legend_root);
    pane_draw_depth = 0; layout_kind = UI_LAYOUT_NONE; layout_screen = 0; layout_is_minimap = false; layout_bubbles = false;
    in_screen_pane = false; wheel_x = 0; in_wheel = false;
    layout_scope = 0; layout_mirror = 0; mirror_level = 0; mirror_entry = 0; mirror_inside = false;
}

static bool screen_is_named(uint64_t screen, const char *want) {
    if (!ui_range(screen, 0xd8)) return false;
    uint64_t name = *(uint64_t *)(uintptr_t)(screen + 0xd0);
    return ui_range(name, 32) && !strcmp((const char *)(uintptr_t)name, want);
}

static bool any_hud_hidden(void) {
    return g_settings.hud_hide_hearts || g_settings.hud_hide_stamina || g_settings.hud_hide_abilities ||
           g_settings.hud_hide_minimap || g_settings.hud_hide_sensors || g_settings.hud_hide_enemy_bars ||
           g_settings.hud_hide_awareness || g_settings.hud_hide_prompts || g_settings.hud_hide_master_mode;
}

static bool ui_pane_is(const char *name, const char *exact) {
    return !strncmp(name, exact, 24) && strlen(exact) < 24;
}

static bool hud_pane_hidden(const char *name) {
    if (g_settings.hud_hide_hearts && ui_pane_is(name, "Pa_HeartGauge_00")) return true;
    if (g_settings.hud_hide_stamina &&
        (ui_pane_is(name, "Pa_Ganbari_00") || ui_pane_is(name, "Pa_GanbariEx_00"))) return true;
    if (g_settings.hud_hide_abilities &&
        !memcmp(name, "Pa_SinJu_0", 10) && name[10] >= '0' && name[10] <= '3' && !name[11]) return true;
    if (g_settings.hud_hide_sensors &&
        (ui_pane_is(name, "Pa_Sensor_00") || ui_pane_is(name, "Pa_SoundGauge_00") ||
         ui_pane_is(name, "Pa_TempMeter_00") || ui_pane_is(name, "Pa_Weather_00") ||
         ui_pane_is(name, "Pa_Time_00"))) return true;
    if (g_settings.hud_hide_enemy_bars &&
        (ui_pane_is(name, "N_EnemyGauge_00") || ui_pane_is(name, "Pa_EnemyGauge_00"))) return true;
    // (Master Mode's mark under the hearts, MainScreen_00: #1391; its emblem is a layout of its own, rt_ui_layout_draw)
    if (g_settings.hud_hide_master_mode && ui_pane_is(name, "N_ProMode_00")) return true;
    // (the enemies' ? and ! awareness marks: #1500)
    if (g_settings.hud_hide_awareness &&
        (ui_pane_is(name, "N_EnemyMark_00") || ui_pane_is(name, "Pa_EnemyMark_00"))) return true;
    return false;
}

static bool hud_screen_hidden(void) {
    if (layout_kind == UI_LAYOUT_HUD && layout_is_minimap && g_settings.hud_hide_minimap) return true;
    if (layout_kind == UI_LAYOUT_CONTEXT && g_settings.hud_hide_prompts) return true;
    return false;
}

// The static on the minimap in a sandstorm: three panes of 2280 x 2280, cut to the minimap's circle by their texture. By
// their size they looked like a fade over the whole screen, which HUD at edges and HUD size leave alone, and the static
// stayed where the minimap is at 16:9 (#1839). A HUD part kept whole, at the minimap's corner. (Its own middle is the
// minimap's, so Mirrored world has nothing to move in it.)
static bool ui_minimap_static(uint64_t pane) {
    return layout_kind == UI_LAYOUT_HUD && layout_is_minimap &&
           (g_settings.hud_edges || g_settings.hud_size != 100 || g_settings.dynamic_hud) &&
           !memcmp((const void *)(uintptr_t)(pane + 0xb8), "N_Sunaarashi_00", sizeof "N_Sunaarashi_00");
}

// The champions' abilities in MainScreen: a row each (Pa_SinJu_00 to _03: the icon, its count and their glows), in a
// column under the hearts from the top-left zone into the middle one (layout y 170 to 20, the zones' border at 120)
static bool ui_champion_row(const char *name) {
    return !memcmp(name, "Pa_SinJu_0", 10) && name[10] >= '0' && name[10] <= '3' && !name[11];
}

// The quick selectors' screen (slot 0x2d) keeps the game's geometry for its bar and its backdrop, but its D-pad guide
// (N_MainAll_00: the rune, shield, weapon and bow in use and the arrow count) sits under the hearts all the time, part
// of the HUD. Kept as it was, on a taller window the champions' abilities went up to the window's top under it (#903).
static bool ui_dpad_guide(const char *name) {
    if (memcmp(name, "N_MainAll_00", sizeof "N_MainAll_00")) return false;
    uint64_t manager = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!ui_range(manager, 0x38)) return false;
    uint32_t count = *(uint32_t *)(uintptr_t)(manager + 0x28);
    uint64_t screens = *(uint64_t *)(uintptr_t)(manager + 0x30);
    return count > 0x2d && count <= 256 && ui_range(screens, count * 8) && layout_screen &&
           layout_screen == *(uint64_t *)(uintptr_t)(screens + 8 * 0x2d);
}

// A part drawn in a scope of its own, such as a HUD part whose panes all take one anchor (hud_group_kind, #913)
static bool ui_pane_scope(Cpu *c, void (*native)(Cpu *), unsigned scope) {
    uint64_t wrapper = c->x[2];
    if (!ui_range(wrapper, 0xb8)) return false;
    uint64_t commands = *(uint64_t *)(uintptr_t)(wrapper + 0xb0);
    if (!nvn_ui_scope(commands, scope)) return false;
    pane_draw_depth++;
    GUEST_CALL(native, c);  // (as below: the entry gate re-enters once, then draws the part's subtree normally)
    pane_draw_depth--;
    nvn_ui_scope(commands, UI_LAYOUT_NONE);
    return true;
}

// Two parts of a shop's screens that don't go with the rest of the screen:
// - The list to sell from, the dyes' and the materials' (ShopBtnList20_00), is drawn wider than its place, and a capture
//   of what was behind it, a band 1280 wide and 400 high (P_CaptureMask_00), is then drawn over its ends to fade them
//   out. The capture holds the middle 16:9 part of a wider window (hud_scale.h hud_capture_crop), so its band has to stay
//   there: stretched over the window as a full-width pane, it put the background 1/3 larger at both sides on a 21:9
//   window, with an edge above and below it, and left the list's end cut instead of faded (#1552).
//   The list to buy from has its own two, a band 480 wide over the screen's height: on a taller window they were
//   stretched to the window's height, a strip of enlarged background behind the list (#1551).
// - The row of buttons at the bottom (N_Align_00) sits under the shopkeeper's words. On a taller window HUD at edges
//   takes the conversation to the window's bottom, and it covered the row: the row goes with it.
static unsigned ui_shop_part(uint64_t pane) {
    if (layout_kind != UI_LAYOUT_DIALOGUE) return 0;
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    bool mask = ui_pane_is(name, "P_CaptureMask_00") || ui_pane_is(name, "P_CaptureMask_01"), row = ui_pane_is(name, "N_Align_00");
    if (!mask && !row) return 0;
    if (!screen_is_named(layout_screen, "ShopBtnList5_00") && !screen_is_named(layout_screen, "ShopBtnList15_00") &&
        !screen_is_named(layout_screen, "ShopBtnList20_00") && !screen_is_named(layout_screen, "ShopHorse_00")) return 0;
    if (mask) return UI_LAYOUT_DIALOGUE | HUD_LIST_MASK;
    // (the price in each row of the list to buy from has the same name: the buttons' row is the one at the bottom)
    return ((const float *)(uintptr_t)(pane + 0x70))[7] < -240 ? UI_LAYOUT_TALK : 0;
}

// The scope's frame (#1189): MainScreen_00's walls above and below it (P_WallU_00, P_WallD_00, drawn only while the
// scope is up) cover the 16:9 band, so on a taller window the world showed above and below them, and on a wider one
// beside them, with HUD at edges pulling the frame's corners out to the window's (#1355). While they're drawn the
// picture stays at 16:9 with bars (runtime/nvn/output_scale.c), as with Video > Cutscenes at 16:9.
// Up for 150 ms after the walls were last drawn, or while they were drawn in one of the game's last few frames: a
// frame can take longer than the 150 ms. With DLSS frame generation the 16:9 box changed the frame's size, and
// remaking the feature for it took ~330 ms; the stamp had run out by the next frame, the picture went back to the
// window's shape, the feature was made again, and the scope flickered between 21:9 and 16:9 at 4.5 fps (#1572).
static _Atomic uint64_t scope_wall_ns, scope_wall_frame;
static _Atomic uint64_t scope_wall_menu;  // (the last of the game's frames they were drawn in under the pause menu, + 1)
// ui_scope_up: the scope is up, whatever the window's shape (its buttons, runtime/hle/input.c fill_state, #1829).
bool ui_scope_up(void) {
    uint64_t t = atomic_load_explicit(&scope_wall_ns, memory_order_relaxed);
    if (!t) return false;
    extern uint64_t framepace_game_frame(void);
    return plat_now_ns() - t < 150000000ull ||
           framepace_game_frame() - atomic_load_explicit(&scope_wall_frame, memory_order_relaxed) <= 2;
}
// (a 16:9 window has nothing to cover)
bool ui_scope_frame_up(void) { return fabsf(output_window_shape() - 1) > 0.005f && ui_scope_up(); }

// A pane (nn::ui2d::Pane, runtime/hle/framepace.c shop_walk): +0x20 its children's list head, linked 8 bytes into each
// child (+0x28 the first link, +8 in a link the next), +0x58 bit 0 visible, +0x70 its global matrix (3 x 4 rows: x in
// layout units at +0x7c), +0xb8 its name
static bool ui_pane_child(uint64_t parent, uint64_t pane) {
    if (!ui_range(parent, 0x30)) return false;
    uint64_t head = parent + 0x20, link = *(uint64_t *)(uintptr_t)(parent + 0x28);
    for (int k = 0; k < 256 && link != head && ui_range(link, 16); k++) {
        if (link - 8 == pane) return true;
        link = *(uint64_t *)(uintptr_t)(link + 8);
    }
    return false;
}

// SAVAGEWIND_LOG_MIRROR=1: the panes of a layout whose markers are mirrored (name, x and y in layout units, hidden),
// MainScreen3D_00's (which 0), the full world map's (AppMap, 1) or the minimap's (AppMap in play, 2), each time its
// visible top-level panes change, to see which of them are the markers
static void ui_mirror_log_tree(uint64_t pane, int depth, int *budget) {
    if (!ui_range(pane, 0xd0) || depth > 8 || --*budget < 0) return;
    LOG("[mirror] %*s%.24s x %.1f y %.1f%s\n", 2 * depth, "", (const char *)(uintptr_t)(pane + 0xb8),
        *(float *)(uintptr_t)(pane + 0x7c), *(float *)(uintptr_t)(pane + 0x8c),
        *(uint8_t *)(uintptr_t)(pane + 0x58) & 1 ? "" : " (hidden)");
    uint64_t head = pane + 0x20, link = *(uint64_t *)(uintptr_t)(pane + 0x28);
    for (int k = 0; k < 256 && link != head && ui_range(link, 16) && *budget > 0; k++) {
        ui_mirror_log_tree(link - 8, depth + 1, budget);
        link = *(uint64_t *)(uintptr_t)(link + 8);
    }
}
static void ui_mirror_log(uint64_t root, int which) {
    static int log = -1;
    if (log < 0) log = getenv("SAVAGEWIND_LOG_MIRROR") != NULL;
    if (!log || !ui_range(root, 0x30)) return;
    static uint64_t last[3];
    static unsigned dumps[3];
    uint64_t h = 1469598103934665603ull, head = root + 0x20, link = *(uint64_t *)(uintptr_t)(root + 0x28);
    for (int k = 0; k < 256 && link != head && ui_range(link, 16); k++) {
        if (ui_range(link - 8, 0x60) && *(uint8_t *)(uintptr_t)(link - 8 + 0x58) & 1) h = (h ^ link) * 1099511628211ull;
        link = *(uint64_t *)(uintptr_t)(link + 8);
    }
    if (h == last[which] || dumps[which] >= 64) return;
    last[which] = h, dumps[which]++;
    LOG("[mirror] %s:\n", which == 2 ? "AppMap (minimap)" : which ? "AppMap (world map)" : "MainScreen3D_00");
    int budget = which ? 1024 : 256;  // (the map: every icon in view)
    ui_mirror_log_tree(root, 0, &budget);
}

// The north mark on the minimap's rim: it goes round with the map, so it goes to the mirrored side and turns the other way
static bool ui_mirror_north(const char *name) { return (layout_scope & HUD_MINIMAP) && ui_pane_is(name, "Pa_North_00"); }

// A group of markers rather than one: a pane with children, at its parent's place (no translation of its own copies
// the parent's global x and y exactly). The enemies' gauges and the NPCs' names are such groups, one child for each
// enemy or NPC on screen; a lone marker (an item's name) is moved to where the game projected it. On the world map
// (HUD_MAP, and the minimap: HUD_MINIMAP) any null pane (N_) with children is one too: a container there may carry the
// map's scroll, so its own place says nothing about where its icons are, and moved whole it would keep them in their
// unmirrored order.
static bool ui_mirror_group(uint64_t parent, uint64_t pane) {
    if (!ui_range(parent, 0x90) || !ui_range(pane, 0xc0)) return false;
    if (*(uint64_t *)(uintptr_t)(pane + 0x28) == pane + 0x20) return false;  // (no children)
    // The cursor with its label and Link's arrow are one marker each, also in the middle of the screen, at their parent's
    // place (taken for a group, the label's text, its key and its glow each went to a place of their own).
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    if (layout_scope & (HUD_MAP | HUD_MINIMAP)) {
        if (ui_mirror_north(name) || ui_pane_is(name, "N_IconPlayer_00") || ui_pane_is(name, "N_PlayerRotate_00")) return false;
        // (the bubble at the edge for Link off the map's picture: its place is a pane's inside it, ui_mirror_link_bubble)
        if (ui_pane_is(name, "Pa_PlayerNavi_00")) return true;
        if (!memcmp(name, "N_", 2)) return true;
        if (ui_pane_is(name, "Pa_Cursor_00") || ui_pane_is(name, "Pa_CursorDLC_00") ||
            ui_pane_is(name, "Pa_MapIconPlayer_00") || ui_pane_is(name, "Pa_MapIconPlayerDLC_00") ||
            !strncmp(name, "Pa_MapIconDeadDLC_", 18)) return false;
    }
    return *(float *)(uintptr_t)(pane + 0x7c) == *(float *)(uintptr_t)(parent + 0x7c) &&
           *(float *)(uintptr_t)(pane + 0x8c) == *(float *)(uintptr_t)(parent + 0x8c);
}

// The full world map's own panels, which stay where the game puts them: not markers (the Sheikah Sensor's settings; what
// is in N_AllMapTime_00: the completion rate, time and temperature at the left with the sensor's label at the right and
// Hero's Path's bar, all but the path's own marks, Link's figure on it in N_MapSR_02 and where he fell, #1936)
static bool ui_map_panel(uint64_t parent, const char *name) {
    if (ui_pane_is((const char *)(uintptr_t)(parent + 0xb8), "N_AllMapTime_00"))
        return !ui_pane_is(name, "N_MapSR_02") && strncmp(name, "Pa_MapIconDeadDLC_", 18);
    return ui_pane_is(name, "Pa_SensorBox_00") || ui_pane_is(name, "Pa_MapDLCGaugeL_00");
}

// A pane's child by its name (0: none)
static uint64_t ui_child_named(uint64_t pane, const char *name) {
    if (!ui_range(pane, 0xf8)) return 0;
    uint64_t head = pane + 0x20, link = *(uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 64 && link != head && ui_range(link, 0x100); i++, link = *(uint64_t *)(uintptr_t)(link + 8))
        if (ui_pane_is((const char *)(uintptr_t)(link - 8 + 0xb8), name)) return link - 8;
    return 0;
}

// The icon the map's cursor is on, drawn larger in its place (Pa_MapIconBtn_00, with a pane for each kind of icon and
// only that one's shown): Link's arrow. At its parent's place, the middle of the canvas, it is a group and its arrow
// comes as a marker of its own; with the map moved it is one marker, #1936.
static bool ui_mirror_link_button(uint64_t pane) {
    if (!ui_pane_is((const char *)(uintptr_t)(pane + 0xb8), "Pa_MapIconBtn_00")) return false;
    uint64_t arrow = ui_child_named(ui_child_named(ui_child_named(pane, "N_InOut_00"), "N_Btn_00"), "N_IconPlayer_00");
    return arrow && (*(uint8_t *)(uintptr_t)(arrow + 0x58) & 1);
}

// The bubble at the edge of the map for Link off its picture (Pa_PlayerNavi_00): its back, a drop that points at him
// (P_Base_00, beside N_PlayerRotate_00, his arrow and the button that goes to him, which stay unflipped)
static bool ui_mirror_link_bubble(uint64_t parent, const char *name) {
    return ui_pane_is(name, "P_Base_00") && ui_child_named(parent, "N_PlayerRotate_00");
}

// Gameplay > Mirrored world: MainScreen3D_00's markers over the world (an enemy's gauge, an item's name) are the root
// pane's children, or the children of a group among them (ui_mirror_group); each is drawn in a HUD_MIRROR scope
// carrying its x (its global matrix's, in layout units: the place the game projected it to), for exec.c hud_patch to
// move it to the mirrored side whole (hud_scale.h hud_mirror_dx). The panes under it still come through the gate
// (mirror_inside), for Hide HUD elements. The full world map's markers (AppMap: its icons, labels and cursor) the same,
// in a HUD_MAP scope, which exec.c moves only over the terrain it flipped; its panels (ui_map_panel) are left alone.
// The HUD minimap's (the same AppMap in play) in a HUD_MINIMAP scope, about the minimap's centre over its flipped capture.
// 0: the root, the game draws it; 1: drawn (or hidden) here; -1: not a marker.
static int ui_mirror_marker(Cpu *c, void (*native)(Cpu *)) {
    uint64_t pane = c->x[0];
    if (pane == layout_mirror) return 0;
    if (!ui_pane_child(mirror_level, pane)) return -1;
    if ((layout_scope & (HUD_MAP | HUD_MINIMAP)) && ui_map_panel(mirror_level, (const char *)(uintptr_t)(pane + 0xb8))) return -1;
    // (the stamina wheels: the renderer mirrors the point they are drawn at, exec.c hud_patch mirror_point)
    if (in_wheel || in_screen_pane) return -1;
    if (hud_pane_hidden((const char *)(uintptr_t)(pane + 0xb8))) return 1;
    if (!(*(uint8_t *)(uintptr_t)(pane + 0x58) & 1)) return -1;  // (drawn as nothing: no scope)
    if (ui_mirror_group(mirror_level, pane)) {  // (the game draws the group; its children come back here as markers)
        uint64_t outer = mirror_level;
        mirror_level = pane, mirror_entry = pane;
        GUEST_CALL(native, c);
        mirror_level = outer, mirror_entry = 0;
        return 1;
    }
    float ax = *(float *)(uintptr_t)(pane + 0x7c);
    uint64_t wrapper = c->x[2];
    if (!isfinite(ax) || !ui_range(wrapper, 0xb8)) return -1;
    uint64_t commands = *(uint64_t *)(uintptr_t)(wrapper + 0xb0);
    // (Link's arrow turns with him: flipped, it points the way he faces on the flipped map. With the map's cursor on it
    // the game draws another pane in its place, N_IconPlayer_00.)
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    unsigned flip = !(layout_scope & (HUD_MAP | HUD_MINIMAP)) ? 0 : ui_mirror_north(name) ? HUD_TURN :
                    ui_pane_is(name, "Pa_MapIconPlayer_00") || ui_pane_is(name, "N_IconPlayer_00") ||
                    ui_mirror_link_button(pane) || ui_mirror_link_bubble(mirror_level, name) ? HUD_FLIP : 0;
    if (!nvn_ui_scope_at(commands, layout_scope | HUD_MIRROR | flip, hud_anchor_bits(ax))) return -1;
    mirror_inside = true, mirror_entry = pane;
    GUEST_CALL(native, c);  // (the gate re-enters once for this pane: the game draws it, and its children come back to the gate)
    mirror_inside = false, mirror_entry = 0;
    nvn_ui_scope(commands, UI_LAYOUT_NONE);
    return 1;
}

// Gameplay > Mirrored world: whether the inventory's Rotate mode is on, told by its own Back prompt being shown as it is
// drawn (Pa_RotateGuide_00, its N_InOut_00 faded in: runtime/pc_cursor.c rotate_mode, which needs the pointer on). Link's
// model is flipped there (exec.c pause_link_mirror), so the sticks turn him the other way (runtime/hle/input.c).
static _Atomic uint64_t mirror_rotate_at;  // (the frame it was last drawn in, plus one)
bool ui_layout_mirror_rotate(void) {
    extern uint64_t renderer_present_count(void);
    uint64_t at = atomic_load_explicit(&mirror_rotate_at, memory_order_relaxed);
    bool on = at && renderer_present_count() + 1 - at <= 8;
    static int log = -1;
    static bool was;
    if (log < 0) log = getenv("SAVAGEWIND_LOG_MIRROR") != NULL;
    if (log && on != was) LOG("[mirror] Rotate mode %s\n", on ? "on" : "off");
    was = on;
    return on;
}
static void ui_mirror_rotate_note(uint64_t pane) {
    if (!ui_range(pane, 0xf8) || !ui_pane_is((const char *)(uintptr_t)(pane + 0xb8), "Pa_RotateGuide_00")) return;
    uint64_t head = pane + 0x20, link = *(uint64_t *)(uintptr_t)(pane + 0x28);
    for (int i = 0; i < 16 && link != head && ui_range(link, 0x100); i++, link = *(uint64_t *)(uintptr_t)(link + 8)) {
        uint64_t child = link - 8;
        if (!ui_pane_is((const char *)(uintptr_t)(child + 0xb8), "N_InOut_00")) continue;
        if ((*(uint8_t *)(uintptr_t)(child + 0x58) & 1) && *(uint8_t *)(uintptr_t)(child + 0x5a) >= 0x80) {
            extern uint64_t renderer_present_count(void);
            atomic_store_explicit(&mirror_rotate_at, renderer_present_count() + 1, memory_order_relaxed);
        }
        return;
    }
}

// A speech bubble's pane (Message3D_00): its offset off the point the game projects its speaker to. The game writes that
// point into the bubble's own pane (1.9.0 0x70013f08e8: translation = the point's place on the screen in layout units, plus
// up to 20 to the right by how near the speaker is), so every pane of the bubble has the point in its global translation.
// Passed whole as the offset, nothing of it was widened: the bubble kept its 16:9 place, 1/shape of the speaker's, and
// slid away from the head as the camera turned (#1479, #1552). The bubble's pane is the topmost one that is moved; its
// scale, 0.75 to 0.95 by the same nearness, tells the part of its place that isn't the point.
// (+0x18 the parent, +0x30 the translation, +0x48 the x scale)
static void ui_bubble_offset(uint64_t pane, float *x, float *y) {
    uint64_t bubble = 0;
    for (int k = 0; k < 16 && ui_range(pane, 0xd0); k++, pane = *(uint64_t *)(uintptr_t)(pane + 0x18)) {
        const float *t = (const float *)(uintptr_t)(pane + 0x30);
        if (t[0] != 0 || t[1] != 0) bubble = pane;
    }
    if (!bubble) return;
    const float *global = (const float *)(uintptr_t)(bubble + 0x70);
    float by = (*(const float *)(uintptr_t)(bubble + 0x48) - 0.75f) / 0.2f;
    *x -= global[3] - 20 * fminf(fmaxf(by, 0), 1);
    *y -= global[7];
}

bool rt_ui_layout_pane_draw(Cpu *c, void (*native)(Cpu *)) {
#ifdef SW_METAL
    return false;
#else
    uint64_t pane = c->x[0];
    if (g_settings.mirrored_world) ui_mirror_rotate_note(pane);
    // (a speech bubble's pane: its offset off the speaker's point, which the renderer keeps out of Wide view's widening, #1479)
    if (layout_bubbles && ui_range(pane, 0xf8) && ui_range(c->x[2], 0xb8)) {
        const float *global = (const float *)(uintptr_t)(pane + 0x70);  // (nn::ui2d::Pane's global matrix, 3x4)
        uint64_t commands = *(uint64_t *)(uintptr_t)(c->x[2] + 0xb0);
        // (its x scale with any turn taken out: an extra wheel's red piece turns about the ring, and over its cosine it
        // went stale or huge past a quarter turn, the piece left the ring on a wider window, #1479)
        float sx = hypotf(global[0], global[4]);
        // (Pa_GanbariEx_00: the extra stamina wheels beside the sword icon, the one part of MainScreen3D_00 placed on the
        // screen. Its subtree is marked so that the renderer takes it with the HUD, #1479; the other panes are on the world.)
        if (!in_screen_pane && native && !memcmp((const void *)(uintptr_t)(pane + 0xb8), "Pa_GanbariEx_00", sizeof "Pa_GanbariEx_00")) {
            if (layout_kind == UI_LAYOUT_HUD && hud_pane_hidden("Pa_GanbariEx_00")) return true;
            in_screen_pane = true;
            GUEST_CALL(native, c);  // (the entry gate re-enters once for this pane, then draws its subtree, each pane marked)
            in_screen_pane = false;
            if (sx > 1e-4f) nvn_ui_pane_x(commands, global[3] / sx, 0, false);
            return true;
        }
        // (Pa_Ganbari_00: the stamina wheel over Link. The game draws it at the point it projects Link to plus the wheel's
        // own offset, the pane's x (-51 at 16:9); Wide view widened both, and on a wider window the wheel went off to the
        // left of Link's head, #1552. Its pieces, the rings and the red piece, all keep that offset whole, so they move as
        // one and stay together, #1479. The extra wheels keep all of their place whole: beside the sword icon on the
        // screen, next to the wheel while Link sprints its offset plus their gap, both off the point the game projects.)
        if (!in_screen_pane && !in_wheel && native &&
            !memcmp((const void *)(uintptr_t)(pane + 0xb8), "Pa_Ganbari_00", sizeof "Pa_Ganbari_00")) {
            if (layout_kind == UI_LAYOUT_HUD && hud_pane_hidden("Pa_Ganbari_00")) return true;
            wheel_x = global[3];
            in_wheel = true;
            GUEST_CALL(native, c);  // (as for Pa_GanbariEx_00 above: its subtree, each pane marked)
            in_wheel = false;
            if (sx > 1e-4f) nvn_ui_pane_x(commands, wheel_x / sx, 0, false);
            return true;
        }
        float px = in_wheel ? wheel_x : global[3], py = 0;
        if (layout_scope & HUD_BUBBLES) py = global[7], ui_bubble_offset(pane, &px, &py);
        if (sx > 1e-4f) nvn_ui_pane_x(commands, px / sx, py / sx, in_screen_pane || in_wheel);
    }
    // (the game draws the walls under the pause menu and the map too: stamped there, the stamp outlived the map's closing
    // and its last frame went 16:9 with bars, #1551. They are still drawn in the first frame after the menu is gone too:
    // stamped there, the game came back from the inventory, the runes and the album at 16:9 for those 150 ms)
    if (ui_range(pane, 0xf8) && !strcmp(g_game_version, "1.9.0") &&
        !memcmp((const void *)(uintptr_t)(pane + 0xb8), "P_WallU_00", sizeof "P_WallU_00")) {
        extern uint64_t framepace_game_frame(void);
        uint64_t frame = framepace_game_frame(), menu = atomic_load_explicit(&scope_wall_menu, memory_order_relaxed);
        if (framepace_menu_ui() || framepace_map_ui()) {
            atomic_store_explicit(&scope_wall_menu, frame + 1, memory_order_relaxed);
        } else if (!menu || frame - (menu - 1) > 3) {
            atomic_store_explicit(&scope_wall_frame, frame, memory_order_relaxed);
            atomic_store_explicit(&scope_wall_ns, plat_now_ns(), memory_order_relaxed);
        }
    }
    if (pane && pane == mirror_entry) {  // (ui_mirror_marker's own native call)
        mirror_entry = 0;
        return false;
    }
    if (!pane_draw_depth && native && ui_range(pane, 0xf8) && ui_minimap_static(pane) &&
        ui_pane_scope(c, native, hud_group_kind(UI_LAYOUT_HUD, 1, -1))) return true;
    if (layout_mirror && !mirror_inside && !pane_draw_depth && native && ui_range(pane, 0xf8)) {
        int drawn = ui_mirror_marker(c, native);
        if (drawn >= 0) return drawn;
    }
    if (!pane_draw_depth && native && ui_range(pane, 0xf8)) {
        unsigned part = ui_shop_part(pane);
        if (part && ui_pane_scope(c, native, part)) return true;
    }
    bool scope_needed = g_settings.hud_edges || g_settings.hud_size != 100 || g_settings.dynamic_hud ||
                        (g_settings.text_size >= 85 && g_settings.text_size <= 150 && g_settings.text_size != 100);
    if (pane_draw_depth || !native || (!scope_needed && !any_hud_hidden()) ||
        strcmp(g_game_version, "1.9.0") || !g_site.screen_mgr || !ui_range(pane, 0xf8)) return false;
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    if (layout_kind == UI_LAYOUT_HUD && hud_pane_hidden(name)) return true;
    if (!scope_needed) return false;
    if ((layout_kind == UI_LAYOUT_HUD && ui_champion_row(name)) || (layout_kind == UI_LAYOUT_DIALOGUE && ui_dpad_guide(name)))
        return ui_pane_scope(c, native, hud_group_kind(UI_LAYOUT_HUD, -1, 1));  // (both under the hearts, in their corner)
    if (memcmp((const void *)(uintptr_t)(pane + 0xb8), "Pa_QuestName_00", sizeof "Pa_QuestName_00")) return false;
    uint64_t manager = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!ui_range(manager, 0x38)) return false;
    uint32_t count = *(uint32_t *)(uintptr_t)(manager + 0x28);
    uint64_t screens = *(uint64_t *)(uintptr_t)(manager + 0x30);
    if (count <= 0x25 || count > 256 || !ui_range(screens, count * 8)) return false;
    uint64_t hud = *(uint64_t *)(uintptr_t)(screens + 8 * 0x25);
    if (!ui_range(hud, 0x3cc8)) return false;
    uint64_t quest = *(uint64_t *)(uintptr_t)(hud + 0x3cc0);
    if (!quest || *(uint64_t *)(uintptr_t)(pane + 0xf0) != quest) return false;
    // MainScreen embeds this notification part: its glyph origins and window centers fall
    // into different HUD anchor zones. Keep the complete subtree in its native layout.
    uint64_t wrapper = c->x[2];
    if (!ui_range(wrapper, 0xb8)) return false;
    uint64_t commands = *(uint64_t *)(uintptr_t)(wrapper + 0xb0);
    if (!nvn_ui_scope(commands, UI_LAYOUT_DIALOGUE)) return false;
    pane_draw_depth++;
    GUEST_CALL(native, c);  // the entry gate re-enters once, then draws the original subtree normally
    pane_draw_depth--;
    nvn_ui_scope(commands, UI_LAYOUT_NONE);
    return true;
#endif
}

uint32_t rt_cjk_font_scale(void) {
    const char *env = getenv("SAVAGEWIND_CJK_SCALE");
    if (env && *env) {
        int v = atoi(env);
        if (v >= 1 && v <= 4) return (uint32_t)v;
    }
    return (g_settings.sharper_text >= 2) ? 2 : 1;
}

// The other screens, the ones ui_layout_begin gives no layout kind of their own. HUD at edges and HUD size take a pane
// by the zone of the screen it is in, which is right for the HUD, small parts each in its corner, and tears any other
// screen: a panel over the middle has panes in several zones. So only these go by zones: the wolf's hearts, a
// minigame's counters, the keys, the rupees and the other counters, the hearts of the trials and of the one-hit
// obliterator, a dungeon's names, the notes at the right (an item picked up, a tip), Master Mode's emblem, the save icon.
static bool ui_zone_screen(uint32_t slot) {
    switch (slot) {
    case 0x05: case 0x08: case 0x0a: case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x23: case 0x24: case 0x26:
    case 0x28: case 0x29: case 0x49: case 0x53: case 0x54: return true;
    default: return false;
    }
}
// The pause menu's pages and the Sheikah Slate's, the title screen: the renderer lays these out itself while they are up
// (exec.c hud_patch: pause_edges, tall_map), and the map's a few frames longer.
static bool ui_page_screen(uint32_t slot) {
    switch (slot) {
    case 0x01: case 0x1d: case 0x1e: case 0x20: case 0x21: case 0x22: case 0x2a: case 0x2c: case 0x2e: case 0x2f:
    case 0x3a: case 0x3b: case 0x3c: case 0x3d: return true;
    default: return framepace_menu_ui() || framepace_map_ui() || framepace_title_ui();
    }
}
// Every other one is a panel or a picture, laid out whole for 16:9: the shops' (ShopBG_00, ShopBtnList5_00, _20_00,
// _15_00, ShopInfo_00, ShopHorse_00 and the list's BoxCursorTV), the windows, the tips, Game Over, the Camera rune's frame.
// The shops were told by their panes' places, up to 512 of them (exec.c hud_shop_pane): the list to sell from alone
// has over 800, so the item's panel and the list's own tabs were never among them and went off to the window's side
// by pieces (3440x1440, #1552).
static bool ui_whole_screen(const uint64_t *slots, uint32_t count, uint64_t screen) {
    for (uint32_t i = 0; i < count; i++)
        if (slots[i] == screen) return !ui_zone_screen(i) && !ui_page_screen(i);
    return false;
}

uint64_t ui_layout_begin(Cpu *c) {
#ifdef SW_METAL
    return 0;
#else
    bool scope_needed = g_settings.hud_edges || g_settings.hud_size != 100 || g_settings.dynamic_hud || g_settings.wide_view ||
                        g_settings.mirrored_world ||
                        (g_settings.text_size >= 85 && g_settings.text_size <= 150 && g_settings.text_size != 100);
    if ((!scope_needed && !any_hud_hidden()) || !g_site.screen_mgr || strcmp(g_game_version, "1.9.0")) return 0;
    uint64_t manager = *(uint64_t *)(uintptr_t)g_site.screen_mgr;
    if (!ui_range(manager, 0x38)) return 0;
    uint32_t count = *(uint32_t *)(uintptr_t)(manager + 0x28);
    uint64_t screens = *(uint64_t *)(uintptr_t)(manager + 0x30), screen = c->x[0];
    if (count <= 0x4c || count > 256 || !ui_range(screens, count * 8)) return 0;
    const uint64_t *slots = (const uint64_t *)(uintptr_t)screens;
    // (slot 0x1c, Time_00: the clock that runs while Link rests at a fire, under the choices. Its hour is drawn where the
    // game puts it, so as HUD its box alone went to the window's edge with HUD at edges, 3440x1440, #1552: it keeps the
    // game's place with the choices, a dialogue's layout.)
    // (slot 6, EnergyMeterDLC_00: the Master Cycle's fuel gauge, above the sensor by the minimap. As a dialogue's layout
    // it kept its 16:9 place while HUD at edges took the minimap to the window's side: at 5120x1440 it sat ~1400 px
    // away from it, #1479. It is HUD, moved with its corner.)
    // (slot 0xd, SousaGuide_00: the row of controls at the bottom while riding a horse or the Master Cycle. Without a
    // layout kind HUD at edges moved each button by the zone it was in, and the rightmost one went to the window's side,
    // 3440x1440, #1552: the row keeps the game's place, a dialogue's layout.)
    unsigned kind = screen == slots[0x25] || screen == slots[0x2] || screen == slots[0x3] || screen == slots[0x6] ? UI_LAYOUT_HUD :
                    screen == slots[0xc] ? UI_LAYOUT_CONTEXT :
                    screen == slots[0xb] || screen == slots[0xd] || screen == slots[0x1c] || screen == slots[0x11] || screen == slots[0x27] ||
                    screen == slots[0x2d] || screen == slots[0x4a] || screen == slots[0x4c] ? UI_LAYOUT_DIALOGUE : UI_LAYOUT_NONE;
    // AppMap renders the minimap in play and the full map in pause. Keep their policies separate.
    bool is_minimap = false;
    if (screen == slots[0x2a]) {
        int map = ui_layout_map_mode(screen);
        kind = (map < 0 ? framepace_menu_ui() : map) ? UI_LAYOUT_MENU : UI_LAYOUT_HUD;
        is_minimap = kind == UI_LAYOUT_HUD;
    }
    if (screen == slots[0x4a]) kind = UI_LAYOUT_TALK;
    // (MainHorse_00: the horse's spurs, a row about the middle at the bottom, 64 apart from x -224. Without a layout kind
    // HUD at edges moved each by the zone it was in: with five or more the first went to the window's side, #1585. The
    // row is HUD kept whole, at the bottom's middle.)
    bool horse_row = !kind && screen_is_named(screen, "MainHorse_00");
    if (horse_row) kind = UI_LAYOUT_HUD;
    // (BoxCursorTV over the map: the corners of the box around a choice, such as a pin's Delete. Drawn after the map's
    // frame, the ones low on the screen went to a taller window's bottom edge as parts of it, away from their box.)
    if (!kind && framepace_map_ui() && screen_is_named(screen, "BoxCursorTV")) kind = UI_LAYOUT_DIALOGUE;
    // (MainDungeon_00: a shrine's trial and name, after the monk's first words. The name sits on the border of the top and
    // middle zones and grows as it shows: at 1280x800 its glow went to the window's top edge and its text dropped back 40
    // pixels under it. Its panes share one anchor, the top's middle, with no layout kind: as HUD, Dynamic HUD and HUD size
    // Off would hide the monk's words, an event's.)
    bool dungeon_name = !kind && screen_is_named(screen, "MainDungeon_00");
    if (!kind && screen && ui_whole_screen(slots, count, screen)) kind = UI_LAYOUT_DIALOGUE;
    if ((!kind && !dungeon_name) || !ui_range(screen, 0x103)) return 0;
    const uint8_t *state = (const uint8_t *)(uintptr_t)screen;
    // The native draw returns here before the render context is required to be initialized.
    if (!state[0x100] || state[0x102] || !state[0xfe] || state[0xff] == 2) return 0;
    if (!scope_needed) {  // (Hide HUD elements alone: the layout's kind for its panes, no scope of its own)
        layout_kind = kind; layout_screen = screen; layout_is_minimap = is_minimap; layout_bubbles = false;
        layout_scope = 0; layout_mirror = 0; mirror_level = 0;
        return 0;
    }
    uint64_t context = c->x[1];
    if (!ui_range(context, 0x28)) return 0;
    uint64_t commands = *(uint64_t *)(uintptr_t)(context + 0x20);
    if (!ui_range(commands, 0xc0)) return 0;
    // Layout/pane draw receives nn::gfx's wrapper at +8; its NVN object is the pointer at wrapper+0xb0.
    commands = *(uint64_t *)(uintptr_t)(commands + 0xb8);
    if (!ui_range(commands, 8)) return 0;
    unsigned scope = kind;
    // MainScreen3D_00 and Message3D_00 (slot 3: what people say over their heads, "Hoah...") sit on the world, where the
    // game projects them. Message3D_00 had no layout kind, so HUD at edges moved each bubble by the zone it was in and
    // Wide view pulled it toward the middle: on a wider window it slid away from its speaker as the camera turned (#1479).
    if (kind == UI_LAYOUT_HUD && (screen == slots[0x3] || screen_is_named(screen, "MainScreen3D_00")))
        scope |= HUD_MARKERS | (g_settings.wide_view ? HUD_WORLD_3D : 0);
    if (scope & HUD_MARKERS && screen == slots[0x3]) scope |= HUD_BUBBLES;
    if (horse_row) scope = hud_group_kind(UI_LAYOUT_HUD, 0, -1);
    if (dungeon_name) scope = hud_group_kind(UI_LAYOUT_NONE, 0, 1);
    // (Mirrored world: MainScreen3D_00's markers, the full world map's, HUD_MAP, and the minimap's, HUD_MINIMAP; the
    // screen's layout at +0x30, its root pane at +0x18; ui_mirror_marker)
    bool world_3d = kind == UI_LAYOUT_HUD && screen_is_named(screen, "MainScreen3D_00");
    bool world_map = screen == slots[0x2a] && kind == UI_LAYOUT_MENU;
    uint64_t root = 0;
    if ((world_3d || world_map || is_minimap) && g_settings.mirrored_world && ui_range(screen, 0x38)) {
        uint64_t layout = *(uint64_t *)(uintptr_t)(screen + 0x30);
        if (ui_range(layout, 0x20)) root = *(uint64_t *)(uintptr_t)(layout + 0x18);
        if (!ui_range(root, 0xf8)) root = 0;
        if (root && world_map) scope |= HUD_MAP;
        if (root && is_minimap) scope |= HUD_MINIMAP;
        ui_mirror_log(root, is_minimap ? 2 : world_map);
    }
    if (!nvn_ui_scope(commands, scope)) return 0;
    layout_kind = kind; layout_screen = screen; layout_is_minimap = is_minimap;
    layout_bubbles = (scope & HUD_MARKERS) != 0;
    layout_scope = scope; layout_mirror = root; mirror_level = root;
    return commands;
#endif
}

void ui_layout_end(Cpu *c, uint64_t commands) {
    (void)c;
    if (commands) nvn_ui_scope(commands, UI_LAYOUT_NONE);
}

static void ui_korok_map_legend(Cpu *c) {
    extern bool rt_korok_map_label(Cpu *, uint64_t, bool);
    uint64_t screen = c->x[0];
    if (!ui_range(screen, 0xc4)) return;
    uint32_t screen_id = LD32(screen + 0xc0);
    bool dungeon_map = screen_id == 0x22;
    if (dungeon_map ? !framepace_menu_ui() : (screen_id != 0x2a || !framepace_map_ui())) return;
    uint64_t *legend_root = &korok_legend_root[dungeon_map];
    bool koroks = rt_korok_selected(c);
    if (!koroks && !*legend_root) return;
    uint64_t layout = LD64(screen + 0x30);
    uint64_t root = ui_range(layout, 0x20) ? LD64(layout + 0x18) : 0;
    if (!ui_range(root, 0xf8) || koroks == (root == *legend_root)) return;
    if (rt_korok_map_label(c, root, koroks)) *legend_root = koroks ? root : 0;
}

void rt_ui_layout_draw(Cpu *c, void (*native)(Cpu *)) {
    unsigned outer = layout_kind, outer_scope = layout_scope;
    uint64_t outer_screen = layout_screen, outer_mirror = layout_mirror, outer_entry = mirror_entry;
    uint64_t outer_level = mirror_level;
    bool outer_minimap = layout_is_minimap, outer_bubbles = layout_bubbles, outer_inside = mirror_inside;
    mirror_entry = 0; mirror_inside = false;
    // (Master Mode's emblem at the bottom left, in play and on the title screen: a screen of its own, MainHardMode_00,
    // without a layout kind; Hide HUD elements only took the mark under the hearts, #1606)
    bool emblem = g_settings.hud_hide_master_mode && !strcmp(g_game_version, "1.9.0") &&
                  screen_is_named(c->x[0], "MainHardMode_00");
    uint64_t screen = c->x[0], commands = ui_layout_begin(c);
    ui_korok_map_legend(c);
    if (!hud_screen_hidden() && !emblem) GUEST_CALL(native, c);
    inventory_durability_drawn(c, screen);
    ui_layout_end(c, commands);
    layout_kind = outer; layout_screen = outer_screen; layout_is_minimap = outer_minimap; layout_bubbles = outer_bubbles;
    layout_scope = outer_scope; layout_mirror = outer_mirror; mirror_entry = outer_entry; mirror_inside = outer_inside;
    mirror_level = outer_level;
}

// The layout draw thunk is also the quick replacement's (runtime/quick_replace.c rt_quick_replace_ui_draw, the same
// site: tools/patches.py _ui_draw_chain): it goes first, and each native draw it makes (the screen's own, the item
// card's) is bracketed here, by the layout of the screen that draw is for. With one patch per address, the later of
// the two had silently replaced the other since 2026-11-12, and every layout here had never run.
static _Thread_local void (*chain_native)(Cpu *);
static void chain_layout_draw(Cpu *c) { rt_ui_layout_draw(c, chain_native); }
void rt_ui_draw_chain(Cpu *c, void (*native)(Cpu *)) {
    extern void rt_quick_replace_ui_draw(Cpu *, void (*)(Cpu *));
    void (*outer)(Cpu *) = chain_native;
    chain_native = native;
    rt_quick_replace_ui_draw(c, chain_layout_draw);
    chain_native = outer;
}
