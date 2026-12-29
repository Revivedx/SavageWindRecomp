// Korok target for the native Sheikah Sensor (Switch 1.9.0).
#include "achievements.h"
#include "collectibles.h"
#include "game_sites.h"
#include "hle.h"
#include "input_bind.h"
#include "korok_sensor.h"
#include "platform.h"
#include "settings.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local uint64_t active_search;
static uint64_t next_scan;
static float target[3];
static bool found;
static uint64_t picker_panel;
static bool picker_y_released;
static unsigned picker_wait;
static uint64_t guide_opening;  // the picker whose open handler is setting AppHome's sensor guides
static uint64_t guide_panel;    // the picker whose guide bar has the Koroks prompt
static bool guide_forced;       // rt_korok_picker_tick is setting the sensor guides itself
static uint64_t overridden_radar;
static bool shrine_nearer;       // rt_shrines_too aims the radar at a shrine
static uint8_t native_found, native_reset;
static float native_target[3];

void rt_korok_label(uint64_t out);
uint64_t input_buttons_now(void);

// AppHome_00's guide bar entry (FUN_7000d63aa0's id and button): any id the native guide sets leave free. Button 9
// is the game's Y (glyph U+E043, FUN_7000e854b0), the button the picker shortcut reads; the bar orders its prompts
// by button, so Y sits beside Back and Select.
#define KOROK_GUIDE_ID 0x40
#define KOROK_GUIDE_BUTTON 9

static bool sensor_flag(uint32_t hash) {
    uint64_t flag;
    bool s32;
    return ach_live_flag(hash, &flag, &s32) && !s32 && (LD8(flag + 0xb) & 1);
}

// Only the dedicated sensor accessor uses this override. Event queries still read the actual upgrade flag.
bool rt_sensor_plus_early(void) {
    return g_site.sensor_plus_get && g_settings.sensor_plus_early &&
           sensor_flag(0xca483dd7);  // IsGet_Obj_SheikSensor
}

static bool korok_option_available(void) {
    return g_settings.korok_sensor &&
           (rt_sensor_plus_early() || sensor_flag(0xad5a8025));  // IsGet_Obj_SheikSensorLv2
}

static bool korok_actor_selected(Cpu *cpu) {
    const char *actor = NULL;
    Cpu call = *cpu;
    call.x[0] = (uintptr_t)&actor;
    call.x[1] = 0;
    guest_call(&call, g_site.korok_actor_get);
    return actor && !strcmp(actor, KOROK_SENSOR_ACTOR);
}

bool rt_korok_selected(Cpu *cpu) {
    if (!g_site.korok_search) return false;
    if (ENV("SAVAGEWIND_TEST_KOROK_SENSOR")) return true;
    if (!korok_option_available()) return false;
    uint64_t slate = LD64(g_site.korok_slate_state);
    return slate && LD32(slate + 0x38a8) == 1 && korok_actor_selected(cpu);
}

static void layout_label(Cpu *cpu, uint64_t layout, const char *pane) {
    if (!layout) return;
    Cpu saved = *cpu;
    uint64_t message[2] = {0};
    uint64_t safe_vtable = LD64(g_site.replace_safe_string_vtable_slot) + 0x10;
    uint64_t pane_key[2] = {safe_vtable, (uintptr_t)pane};
    rt_korok_label((uintptr_t)message);
    if (message[0]) {
        cpu->x[0] = layout;
        cpu->x[1] = (uintptr_t)pane_key;
        cpu->x[2] = (uintptr_t)message;
        guest_call(cpu, g_site.korok_panel_set_text);
    }
    cpu_put_back(cpu, &saved);
}

static uint32_t map_sensor_panel(uint64_t panel) {
    uint64_t screen = LD64(panel + 0x128);
    if (!screen) return false;
    uint32_t screen_id = LD32(screen + 0xc0);
    return screen_id == 0x2a || screen_id == 0x22 ? screen_id : 0;
}

void rt_korok_panel_focus(Cpu *cpu) {
    uint64_t panel = cpu->x[0];
    if (!map_sensor_panel(panel) || !korok_option_available() || !korok_actor_selected(cpu)) return;
    uint64_t compendium = LD64(panel + 0x178);
    if (compendium) layout_label(cpu, LD64(compendium + 0x20), "T_Btn_00");
}

static bool register_koroks(Cpu *cpu) {
    uint64_t safe_vtable = LD64(g_site.replace_safe_string_vtable_slot) + 0x10;
    uint64_t actor[2] = {safe_vtable, (uintptr_t)KOROK_SENSOR_ACTOR};
    Cpu call = *cpu;
    call.x[0] = (uintptr_t)actor;
    call.x[1] = 0;
    guest_call(&call, g_site.korok_actor_set);
    return (call.x[0] & 1) != 0;
}

static uint64_t app_home(void) {
    uint64_t mgr = g_site.screen_mgr ? LD64(g_site.screen_mgr) : 0;
    if (!mgr || LD32(mgr + 0x28) <= 0x2c) return 0;
    uint64_t screens = LD64(mgr + 0x30);
    uint64_t home = screens ? LD64(screens + 8 * 0x2c) : 0;
    const char *name = home ? (const char *)(uintptr_t)LD64(home + 0xd0) : NULL;
    return name && !strcmp(name, "AppHome_00") ? home : 0;  // i18n-skip: native layout name.
}

// The picker's open handler (vtable +0xd8) sets AppHome's sensor guides (Select, Back) next.
void rt_korok_picker_open(uint64_t panel) {
    guide_opening = panel;
}

// AppHome's sensor guide case, before it adds Select and Back to the bar at `guides`.
void rt_korok_guides(Cpu *cpu, uint64_t guides) {
    uint64_t panel = guide_opening;
    guide_opening = 0;
    if (!g_site.korok_guide_add) return;
    if (!guide_forced) {
        if (!panel || !map_sensor_panel(panel) || !korok_option_available()) return;
        guide_panel = panel;
    }
    uint64_t safe_vtable = LD64(g_site.replace_safe_string_vtable_slot) + 0x10;
    uint64_t key[2] = {safe_vtable, (uintptr_t)KOROK_SENSOR_ACTOR};  // rt_korok_message gives its text
    Cpu call = *cpu;
    call.x[0] = guides;
    call.x[1] = KOROK_GUIDE_ID;
    call.x[2] = (uintptr_t)key;
    call.x[3] = KOROK_GUIDE_BUTTON;
    guest_call(&call, g_site.korok_guide_add);
    LOG("[korok-sensor] Koroks prompt added to the guide bar\n");
}

// Sets the sensor guides again, with or without Koroks, when the option changes with the picker open.
static void refresh_guides(Cpu *cpu, uint64_t panel, bool koroks) {
    uint64_t home = app_home();
    if (!home || !g_site.korok_guide_sensor) return;
    Cpu call = *cpu;
    call.x[0] = home;
    guide_forced = koroks;
    guest_call(&call, g_site.korok_guide_sensor);
    guide_forced = false;
    guide_panel = koroks ? panel : 0;
}

bool rt_korok_picker_tick(Cpu *cpu) {
    uint64_t panel = cpu->x[0];
    uint32_t state = LD32(panel + 0x104);
    guide_opening = 0;
    if (state > 7 || !(state & 1) || !map_sensor_panel(panel)) {
        if (panel == picker_panel) guide_panel = 0;  // closing: the map puts its own guides back
        picker_panel = 0;
        picker_wait = 0;
        picker_y_released = false;
        return false;
    }

    bool available = korok_option_available();
    if (picker_panel != panel) {
        picker_panel = panel;
        picker_wait = 0;
        picker_y_released = false;
    }
    if (available != (guide_panel == panel)) refresh_guides(cpu, panel, available);
    if (!available) {
        picker_wait = 0;
        return false;
    }

    bool y_down = (input_buttons_now() & (1ull << BIND_Y)) != 0;
    bool select = y_down && picker_y_released;
    picker_y_released = !y_down;
    if (select && register_koroks(cpu)) picker_wait = 16;
    if (!picker_wait) return false;

    // GameData publishes the new string to its reader on a later update. The
    // native confirmation opens the Compendium browser if its target is empty.
    picker_wait--;
    if (!korok_actor_selected(cpu)) return true;

    picker_wait = 0;
    uint64_t compendium = LD64(panel + 0x178);
    if (!compendium) return false;
    Cpu call = *cpu;
    call.x[1] = compendium;
    next_scan = 0;
    guest_call(&call, g_site.korok_panel_select);
    LOG("[korok-sensor] registered as the Sensor+ target through the picker shortcut\n");
    return true;
}

void rt_korok_radar_restore(uint64_t radar) {
    if (radar != overridden_radar) return;
    ST8(radar + 0x51, native_found);
    ST8(radar + 0x5a, native_reset);
    memcpy((void *)(uintptr_t)(radar + 0x6c), native_target, sizeof native_target);
    overridden_radar = 0;
}

static float read_float(uint64_t address) {
    float value;
    memcpy(&value, (const void *)(uintptr_t)address, sizeof value);
    return value;
}

static void write_float(uint64_t address, float value) {
    memcpy((void *)(uintptr_t)address, &value, sizeof value);
}

void rt_korok_search_found(uint64_t search, uint64_t actor) {
    if (search != active_search) return;
    write_float(search + 0x50, read_float(actor + 0x3a4));
    write_float(search + 0x54, read_float(actor + 0x3b4));
    write_float(search + 0x58, read_float(actor + 0x3c4));
}

static bool scan(Cpu *cpu, float out[3]) {
    Cpu saved = *cpu;
    // The search reads only the owner's translation and the range from its AI
    // context. Both are temporary guest-stack objects for this synchronous call.
    uint64_t search = cpu->sp - 0x440;
    uint64_t origin = search + 0x70;
    memset((void *)(uintptr_t)search, 0, 0x440);
    ST64(search + 8, origin);
    ST64(search + 0x38, search + 0x60);
    write_float(search + 0x60, 50.0f);
    write_float(origin + 0x3a4, read_float(saved.sp + 0x34));
    write_float(origin + 0x3b4, read_float(saved.sp + 0x38));
    write_float(origin + 0x3c4, read_float(saved.sp + 0x3c));
    cpu->sp = search;
    cpu->x[0] = search;
    active_search = search;
    guest_call(cpu, g_site.korok_search);
    active_search = 0;
    cpu_put_back(cpu, &saved);
    if (!LD8(search + 0x48)) return false;
    memcpy(out, (const void *)(uintptr_t)(search + 0x50), sizeof target);
    return isfinite(out[0]) && isfinite(out[1]) && isfinite(out[2]);
}

// With Korok Sensor off, a save made with Koroks selected (or the option turned off in play) would leave the sensor
// on a target nothing looks for: back to Shrine, through the call the picker's Shrine button makes.
static void leave_koroks(Cpu *cpu) {
    if (g_settings.korok_sensor || !g_site.korok_shrine_mode) return;
    uint64_t slate = LD64(g_site.korok_slate_state);
    if (!slate || LD32(slate + 0x38a8) != 1 || !korok_actor_selected(cpu)) return;
    Cpu call = *cpu;
    call.x[0] = slate;
    call.x[1] = 1;
    guest_call(&call, g_site.korok_shrine_mode);
    LOG("[korok-sensor] Korok Sensor is off: the target is Shrine again\n");
}

// Shrines with any target (#1669): with the sensor on something of the Compendium, or on Koroks, the radar is aimed at the
// nearest shrine not found yet instead whenever that is the nearer of the two. The radar's own target comes back at its next
// update (rt_korok_radar_restore), so its search goes on as it was. The shrines are those of the collectible hints.
#define SHRINE_RANGE 200.0f  // (m: past it the radar gives no signal)
static void shrines_too(Cpu *cpu) {
    uint64_t slate = g_settings.sensor_shrines_too ? LD64(g_site.korok_slate_state) : 0;
    bool was = shrine_nearer;
    shrine_nearer = false;
    if (!slate || LD32(slate + 0x38a8) != 1 || collectibles_poll() != COLLECT_READY) return;
    uint64_t radar = cpu->x[0];
    float link[3] = {read_float(cpu->sp + 0x34), read_float(cpu->sp + 0x38), read_float(cpu->sp + 0x3c)}, shrine[3];
    if (!collectibles_nearest_shrine(link, shrine)) return;
    float d2 = 0, own2 = 0;
    bool own = LD8(radar + 0x51) && !LD8(radar + 0x5a);
    for (int i = 0; i < 3; i++) {
        float t = read_float(radar + 0x6c + 4 * i) - link[i], s = shrine[i] - link[i];
        d2 += s * s, own2 += t * t;
    }
    if (d2 > SHRINE_RANGE * SHRINE_RANGE || (own && own2 <= d2)) return;
    if (overridden_radar != radar) {
        overridden_radar = radar;
        native_found = LD8(radar + 0x51);
        native_reset = LD8(radar + 0x5a);
        memcpy(native_target, (const void *)(uintptr_t)(radar + 0x6c), sizeof native_target);
    }
    ST8(radar + 0x51, 1);
    ST8(radar + 0x5a, 0);
    memcpy((void *)(uintptr_t)(radar + 0x6c), shrine, sizeof shrine);
    shrine_nearer = true;
    if (!was) LOG("[sensor] a shrine %.0f m away is nearer than the target (%.0f m)\n", sqrtf(d2), own ? sqrtf(own2) : -1.0f);
}

void rt_korok_radar_update(Cpu *cpu, uint64_t native_update) {
    leave_koroks(cpu);
    if (!rt_korok_selected(cpu)) {
        shrines_too(cpu);
        guest_call(cpu, native_update);
        return;
    }

    uint64_t now = plat_now_ns();
    bool report = false;
    if (now >= next_scan) {
        bool was_found = found;
        float old[3];
        memcpy(old, target, sizeof old);
        found = scan(cpu, target);
        report = next_scan == 0 || was_found != found ||
                 (found && memcmp(old, target, sizeof old) != 0);
        next_scan = now + 250000000;
    }

    // The radar calculates distance here. AppMap also reads the chosen
    // position later in the frame to decide whether Link is moving toward it.
    uint64_t radar = cpu->x[0];
    overridden_radar = radar;
    native_found = LD8(radar + 0x51);
    native_reset = LD8(radar + 0x5a);
    memcpy(native_target, (const void *)(uintptr_t)(radar + 0x6c), sizeof native_target);
    ST8(radar + 0x51, found);
    // The Compendium actor search may reset while our own target is ready.
    ST8(radar + 0x5a, 0);
    if (found) memcpy((void *)(uintptr_t)(radar + 0x6c), target, sizeof target);
    shrines_too(cpu);
    guest_call(cpu, native_update);
    if (report) {
        if (found)
            LOG("[korok-sensor] target %.1f %.1f %.1f, native radar distance %.1f\n",
                target[0], target[1], target[2], read_float(radar + 0x9c));
        else
            LOG("[korok-sensor] no target\n");
    }
}

RT_ON_RESET(korok_sensor_reset) {
    next_scan = 0;
    found = false;
    picker_panel = 0;
    picker_wait = 0;
    picker_y_released = false;
    guide_opening = 0;
    guide_panel = 0;
    guide_forced = false;
    shrine_nearer = false;
    overridden_radar = 0;
}
