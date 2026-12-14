// Korok target for the native Sheikah Sensor (Switch 1.9.0).
#include "game_sites.h"
#include "hle.h"
#include "platform.h"
#include "settings.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local uint64_t active_search;
static uint64_t next_scan;
static float target[3];
static bool found;
static bool selected;
static uint64_t korok_button;
static uint64_t overridden_radar;
static uint8_t native_found;
static float native_target[3];

void rt_korok_label(uint64_t out);
bool rt_korok_panel_align(uint64_t layout, bool koroks);

bool rt_korok_selected(void) {
    if (!g_site.korok_search) return false;
    if (ENV("SAVAGEWIND_TEST_KOROK_SENSOR")) return true;
    if (!g_settings.korok_sensor) {
        selected = false;
        return false;
    }
    if (!selected) return false;
    uint64_t slate = LD64(g_site.korok_slate_state);
    // Koroks uses the game's Shrine signal path. Selecting a Compendium entry
    // elsewhere or turning the native Sensor off leaves Korok mode.
    return slate && LD32(slate + 0x38a8) == 0;
}

static void layout_label(Cpu *cpu, uint64_t layout, const char *pane, const char *native_key) {
    if (!layout) return;
    Cpu saved = *cpu;
    uint64_t message[2] = {0};
    uint64_t safe_vtable = LD64(g_site.replace_safe_string_vtable_slot) + 0x10;
    uint64_t message_key[2] = {safe_vtable, (uintptr_t)native_key};
    uint64_t pane_key[2] = {safe_vtable, (uintptr_t)pane};
    if (!native_key) {
        rt_korok_label((uintptr_t)message);
    } else {
        cpu->x[0] = g_site.korok_panel_messages;
        cpu->x[1] = (uintptr_t)message_key;
        cpu->x[2] = (uintptr_t)message;
        guest_call(cpu, g_site.msg_lookup);
    }
    if (message[0]) {
        cpu->x[0] = layout;
        cpu->x[1] = (uintptr_t)pane_key;
        cpu->x[2] = (uintptr_t)message;
        guest_call(cpu, g_site.korok_panel_set_text);
    }
    *cpu = saved;
}

// The native side button normally offers "Change" when a Compendium target
// is focused. Beside Shrine it offers Koroks.
bool rt_korok_panel_focus(Cpu *cpu) {
    if (!g_site.korok_panel_set_text || !g_site.replace_safe_string_vtable_slot || !g_site.msg_lookup)
        return false;
    uint64_t panel = cpu->x[0];
    uint64_t screen = LD64(panel + 0x128);
    uint64_t button = LD64(panel + 0x190);
    uint64_t arrows = LD64(panel + 0x138);
    if (!screen || LD32(screen + 0xc0) != 0x2a || !button || !arrows) return false;
    uint32_t state = LD32(panel + 0x104);
    if (state <= 6 && (0x54u & (1u << state))) return false;

    uint64_t hovered = cpu->x[1];
    if (hovered == button) return false;
    if (!g_settings.korok_sensor || hovered == LD64(panel + 0x178)) {
        if (korok_button == button) {
            rt_korok_panel_align(LD64(panel + 0x20), false);
            layout_label(cpu, LD64(button + 0x20), "T_Btn_00", "0031");
            korok_button = 0;
        }
        return false;
    }
    if (hovered != LD64(panel + 0x160) || !rt_korok_panel_align(LD64(panel + 0x20), true))
        return false;

    layout_label(cpu, LD64(button + 0x20), "T_Btn_00", NULL);
    korok_button = button;
    Cpu saved = *cpu;
    cpu->x[0] = button;
    cpu->x[1] = 1;
    guest_call(cpu, LD64(LD64(button) + 0x60));
    cpu->x[0] = arrows;
    cpu->x[1] = 0;
    cpu->v[0] = 0x3f800000u;  // 1.0f: play the side button's arrow animation forwards
    guest_call(cpu, LD64(LD64(arrows) + 0xb8));
    *cpu = saved;
    return true;
}

void rt_korok_panel_select(Cpu *cpu) {
    uint64_t panel = cpu->x[0];
    uint64_t button = cpu->x[1];
    uint64_t shrine = LD64(panel + 0x160);
    uint64_t off = LD64(panel + 0x148);
    if (button && button == korok_button && button == LD64(panel + 0x190) && shrine) {
        selected = g_settings.korok_sensor;
        next_scan = 0;
        if (selected) LOG("[korok-sensor] selected in the Slate\n");
        // Enter the native Shrine signal mode and close the picker as usual.
        cpu->x[1] = shrine;
    } else if (button == shrine || button == off) {
        selected = false;
    }

}

void rt_korok_radar_restore(uint64_t radar) {
    if (radar != overridden_radar) return;
    ST8(radar + 0x51, native_found);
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
    *cpu = saved;
    if (!LD8(search + 0x48)) return false;
    memcpy(out, (const void *)(uintptr_t)(search + 0x50), sizeof target);
    return isfinite(out[0]) && isfinite(out[1]) && isfinite(out[2]);
}

void rt_korok_radar_update(Cpu *cpu, uint64_t native_update) {
    if (!rt_korok_selected()) {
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
    memcpy(native_target, (const void *)(uintptr_t)(radar + 0x6c), sizeof native_target);
    ST8(radar + 0x51, found);
    if (found) memcpy((void *)(uintptr_t)(radar + 0x6c), target, sizeof target);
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
    selected = false;
    korok_button = 0;
    overridden_radar = 0;
}
