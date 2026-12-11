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
#include "settings.h"
#include "framepace.h"
#include "nvn/nvn.h"
#include "nvn/hud_scale.h"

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
static _Thread_local bool layout_is_minimap, layout_bubbles, layout_is_hardmode;  // (layout_bubbles: MainScreen3D_00 or Message3D_00)
static _Thread_local bool in_screen_pane;  // (drawing Pa_GanbariEx_00's subtree: rt_ui_layout_pane_draw)
// (drawing Pa_Ganbari_00's subtree, the stamina wheel over Link, and its offset off Link's point: #1552)
static _Thread_local float wheel_x;
static _Thread_local bool in_wheel;
RT_ON_RESET(ui_layout_reset) {
    pane_draw_depth = 0; layout_kind = UI_LAYOUT_NONE; layout_screen = 0; layout_is_minimap = false; layout_bubbles = false;
    layout_is_hardmode = false;
    in_screen_pane = false; wheel_x = 0; in_wheel = false;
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
    // (the enemies' ? and ! awareness marks: #1500)
    if (g_settings.hud_hide_awareness &&
        (ui_pane_is(name, "N_EnemyMark_00") || ui_pane_is(name, "Pa_EnemyMark_00"))) return true;
    return false;
}

static bool hud_screen_hidden(void) {
    if (layout_kind == UI_LAYOUT_HUD && layout_is_minimap && g_settings.hud_hide_minimap) return true;
    if (layout_kind == UI_LAYOUT_HUD && layout_is_hardmode && g_settings.hud_hide_master_mode) return true;
    if (layout_kind == UI_LAYOUT_CONTEXT && g_settings.hud_hide_prompts) return true;
    return false;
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

// A HUD part whose panes all take one anchor (hud_group_kind, #913)
static bool ui_pane_group(Cpu *c, void (*native)(Cpu *), int ax, int ay) {
    uint64_t wrapper = c->x[2];
    if (!ui_range(wrapper, 0xb8)) return false;
    uint64_t commands = *(uint64_t *)(uintptr_t)(wrapper + 0xb0);
    if (!nvn_ui_scope(commands, hud_group_kind(UI_LAYOUT_HUD, ax, ay))) return false;
    pane_draw_depth++;
    native(c);  // (as below: the entry gate re-enters once, then draws the part's subtree normally)
    pane_draw_depth--;
    nvn_ui_scope(commands, UI_LAYOUT_NONE);
    return true;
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
bool ui_scope_frame_up(void) {
    uint64_t t = atomic_load_explicit(&scope_wall_ns, memory_order_relaxed);
    if (!t) return false;
    extern uint64_t framepace_game_frame(void);
    return plat_now_ns() - t < 150000000ull ||
           framepace_game_frame() - atomic_load_explicit(&scope_wall_frame, memory_order_relaxed) <= 2;
}

bool rt_ui_layout_pane_draw(Cpu *c, void (*native)(Cpu *)) {
#ifdef SW_METAL
    return false;
#else
    uint64_t pane = c->x[0];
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
            native(c);  // (the entry gate re-enters once for this pane, then draws its subtree, each pane marked)
            in_screen_pane = false;
            if (sx > 1e-4f) nvn_ui_pane_x(commands, global[3] / sx, false);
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
            native(c);  // (as for Pa_GanbariEx_00 above: its subtree, each pane marked)
            in_wheel = false;
            if (sx > 1e-4f) nvn_ui_pane_x(commands, wheel_x / sx, false);
            return true;
        }
        if (sx > 1e-4f) nvn_ui_pane_x(commands, (in_wheel ? wheel_x : global[3]) / sx, in_screen_pane || in_wheel);
    }
    // (the game draws the walls under the pause menu and the map too: stamped there, the stamp outlived the map's closing
    // and its last frame went 16:9 with bars, #1551)
    if (fabsf(output_window_shape() - 1) > 0.005f && ui_range(pane, 0xf8) && !strcmp(g_game_version, "1.9.0") &&
        !memcmp((const void *)(uintptr_t)(pane + 0xb8), "P_WallU_00", sizeof "P_WallU_00") &&
        !framepace_menu_ui() && !framepace_map_ui())
    {
        extern uint64_t framepace_game_frame(void);
        atomic_store_explicit(&scope_wall_frame, framepace_game_frame(), memory_order_relaxed);
        atomic_store_explicit(&scope_wall_ns, plat_now_ns(), memory_order_relaxed);
    }
    bool scope_needed = g_settings.hud_edges || g_settings.hud_size != 100 || g_settings.dynamic_hud ||
                        (g_settings.text_size >= 85 && g_settings.text_size <= 150 && g_settings.text_size != 100);
    if (pane_draw_depth || !native || (!scope_needed && !any_hud_hidden()) ||
        strcmp(g_game_version, "1.9.0") || !g_site.screen_mgr || !ui_range(pane, 0xf8)) return false;
    const char *name = (const char *)(uintptr_t)(pane + 0xb8);
    if (layout_kind == UI_LAYOUT_HUD && hud_pane_hidden(name)) return true;
    if (!scope_needed) return false;
    if ((layout_kind == UI_LAYOUT_HUD && ui_champion_row(name)) || (layout_kind == UI_LAYOUT_DIALOGUE && ui_dpad_guide(name)))
        return ui_pane_group(c, native, -1, 1);  // (both under the hearts, in their corner)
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
    native(c);  // the entry gate re-enters once, then draws the original subtree normally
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

static bool screen_is_named(uint64_t screen, const char *want) {
    if (!ui_range(screen, 0xd8)) return false;
    uint64_t name = *(uint64_t *)(uintptr_t)(screen + 0xd0);
    return ui_range(name, 32) && !strcmp((const char *)(uintptr_t)name, want);
}

uint64_t ui_layout_begin(Cpu *c) {
#ifdef SW_METAL
    return 0;
#else
    bool scope_needed = g_settings.hud_edges || g_settings.hud_size != 100 || g_settings.dynamic_hud || g_settings.wide_view ||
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
    // Master Mode's triforce emblem is drawn by its own screen MainHardMode_00 (#1606).
    bool is_hardmode = !kind && screen_is_named(screen, "MainHardMode_00");
    if (is_hardmode) kind = UI_LAYOUT_HUD;
    if (!kind || !ui_range(screen, 0x103)) return 0;
    const uint8_t *state = (const uint8_t *)(uintptr_t)screen;
    // The native draw returns here before the render context is required to be initialized.
    if (!state[0x100] || state[0x102] || !state[0xfe] || state[0xff] == 2) return 0;
    if (!scope_needed) {  // (Hide HUD elements alone: the layout's kind for its panes, no scope of its own)
        layout_kind = kind; layout_screen = screen; layout_is_minimap = is_minimap; layout_bubbles = false;
        layout_is_hardmode = is_hardmode;
        return 0;
    }
    uint64_t context = c->x[1];
    if (!kind || !ui_range(context, 0x28)) return 0;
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
    if (!nvn_ui_scope(commands, scope)) return 0;
    layout_kind = kind; layout_screen = screen; layout_is_minimap = is_minimap;
    layout_is_hardmode = is_hardmode;
    layout_bubbles = (scope & HUD_MARKERS) != 0;
    return commands;
#endif
}

void ui_layout_end(Cpu *c, uint64_t commands) {
    (void)c;
    if (commands) nvn_ui_scope(commands, UI_LAYOUT_NONE);
}

void rt_ui_layout_draw(Cpu *c, void (*native)(Cpu *)) {
    unsigned outer = layout_kind;
    uint64_t outer_screen = layout_screen;
    bool outer_minimap = layout_is_minimap, outer_bubbles = layout_bubbles, outer_hardmode = layout_is_hardmode;
    uint64_t commands = ui_layout_begin(c);
    if (!hud_screen_hidden()) native(c);
    ui_layout_end(c, commands);
    layout_kind = outer; layout_screen = outer_screen; layout_is_minimap = outer_minimap; layout_bubbles = outer_bubbles;
    layout_is_hardmode = outer_hardmode;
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
