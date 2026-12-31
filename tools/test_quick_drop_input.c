// Real HID fill pipeline and equipped action gate, without game/renderer.
#include <assert.h>
#include "../runtime/hle.h"
#undef HLE_FUNC
#define HLE_FUNC(sym, fn) static void fn(Cpu *c)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/hle/input.c"
#include "../runtime/map_strip.c"
#include "test_freecam_disabled.h"
#include "../runtime/quick_drop_action.c"

Settings g_settings;
uint64_t act_poll(bool live, uint64_t buttons, int crouch_mode, int scope_mode) {
    (void)live; (void)crouch_mode; (void)scope_mode; return buttons;
}
uint64_t g_watch_lo, g_watch_hi;
GameSites g_site;
const char *g_game_version = "";  // (no game version: quick_drop_action.c compares it without a NULL check)
uint64_t g_heap_max;
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
int game_opt_get(int id) { (void)id; return 0; }  // (the game's defaults: no jump swap)
bool game_opt_live(int id) { (void)id; return false; }
bool game_options_hold_a(void) { return false; }  // (runtime/ui/game_options.mm)
bool ui_layout_mirror_rotate(void) { return false; }
bool act_sprint_custom(void) { return false; }
int16_t g_bind_key[BIND_KEY_COUNT], g_bind_key2[BIND_KEY_COUNT];  // (nothing bound)
int bind_host(int dev, int slot, bool alt) { (void)dev; (void)slot; (void)alt; abort(); }
int16_t g_bind_pad[BIND_KEY_COUNT] = {[0 ... BIND_KEY_COUNT - 1] = -1}, g_bind_pad2[BIND_KEY_COUNT] = {[0 ... BIND_KEY_COUNT - 1] = -1};
void act_jump_swap(bool on) { (void)on; }
void act_moving(bool on) { (void)on; }
void act_added(uint64_t set) { (void)set; }
bool act_window_confirm(bool talk, int (*held)(int), uint32_t host) { (void)talk; (void)held; (void)host; return false; }  // (hle/bindings.c)
static uint64_t test_frame = 100, pointer_injection, control_injection, replacement_retry;
static bool game_menu = true;
bool menu_input_captured(void) { return false; }
void equip_set_step(int by) { (void)by; }
bool menu_cursor_free(void) { return false; }
bool framepace_title_ui(void) { return false; }
bool framepace_loading_ui(void) { return false; }
void prompt_text_poll(void) {}
bool framepace_game_over_ui(void) { return false; }
bool framepace_game_over_quit_ui(void) { return false; }
bool bench_active(void) { return false; }
bool game_over_step(GameOver *g, uint64_t now, bool on, bool menu, bool modal, bool loading, bool player) {
    (void)g, (void)now, (void)on, (void)menu, (void)modal, (void)loading, (void)player;
    return false;
}
bool framepace_menu_ui(void) { return game_menu; }
bool framepace_quick_ui(void) { return false; }
bool framepace_map_ui(void) { return false; }
bool pc_cursor_map_navigation(void) { return false; }
bool pc_cursor_rotate_drag(void) { return false; }
uint64_t pc_cursor_buttons(uint64_t buttons) { return buttons | pointer_injection; }
int pc_cursor_page_stick(void) { return 0; }
bool pc_gyro_keyboard_active(void) { return false; }
bool motion_has_sensors(void) { return false; }
uint64_t renderer_present_count(void) { return test_frame; }
uint64_t plat_now_ns(void) { return test_frame * 16666667; }
void control_input_apply(uint64_t *buttons, int32_t *lx, int32_t *ly, int32_t *rx, int32_t *ry) {
    (void)lx; (void)ly; (void)rx; (void)ry; *buttons |= control_injection;
}
static uint64_t sample(void) {
    uint64_t state[5]; uint32_t id = 0; Cpu cpu = {0};
    cpu.x[0] = (uintptr_t)state; cpu.x[1] = (uintptr_t)&id;
    fill_state(&cpu);
    assert(*(int32_t *)((uint8_t *)state + 16) == 22000);
    assert(*(int32_t *)((uint8_t *)state + 24) == -22000);
    return state[1];
}
int main(void) {
    uint64_t back = 1ull << BTN_B, right = 1ull << BTN_RIGHT, attack = 1ull << BTN_Y;
    assert(unconsumed_buttons(right | attack) == (right | attack));
    input_consume_buttons(right | back);
    assert(unconsumed_buttons(right | back | attack) == attack);
    assert(unconsumed_buttons(right | back) == 0);
    assert(unconsumed_buttons(right) == 0);
    assert(unconsumed_buttons(back | right) == back);
    assert(unconsumed_buttons(0) == 0);
    assert(unconsumed_buttons(right | back) == (right | back));
    unconsumed_buttons(0);

    script_lx = 22000; script_rx = -22000;
    const uint64_t directions = (1ull << 18) | (1ull << 20);
    script_buttons = attack; key_buttons = 1ull << BTN_MINUS; pad_buttons = 1ull << BTN_ZR;
    pointer_injection = 1ull << BTN_A;
    control_injection = (1ull << BTN_L) | right;
    menu_confirm = true; g_inject_plus = 1;
    const uint64_t actions = attack | (1ull << BTN_MINUS) | (1ull << BTN_ZR) |
        (1ull << BTN_A) | (1ull << BTN_PLUS) | control_injection;
    assert(sample() == (actions | directions)); // baseline exercises all injection stages

    atomic_store(&equipped_drop.active, true);
    g_settings.quick_drop = false; // admitted cleanup/gate survives settings changes
    for (int frame = 0; frame < 5; frame++, test_frame++)
        for (int poll = 0; poll < 7; poll++) assert(sample() == directions);
    for (unsigned bit = 0; bit < 32; bit++) {
        control_injection = 1ull << bit;
        uint64_t expected = directions | (control_injection & UINT64_C(0xff0000));
        assert(sample() == expected);
    }
    // New injections arriving after admission are not in the original raw
    // snapshot. Exercise each late producer while the real gate stays active.
    script_buttons = key_buttons = pad_buttons = pointer_injection = control_injection = 0;
    menu_confirm = false; test_frame += 20; assert(sample() == directions);
    replacement_retry = 1ull << BTN_A; assert(sample() == directions);
    replacement_retry = 0;
    pointer_injection = 1ull << BTN_A; assert(sample() == directions);
    pointer_injection = 0; assert(sample() == directions);
    menu_confirm = true; assert(sample() == directions);
    menu_confirm = false; assert(sample() == directions);
    g_inject_plus = 1; assert(sample() == directions); assert(sample() == directions);
    control_injection = (1ull << BTN_MINUS) | (1ull << BTN_R); assert(sample() == directions);
    script_buttons = attack; key_buttons = 1ull << BTN_MINUS; pad_buttons = 1ull << BTN_ZR;
    pointer_injection = 1ull << BTN_A; menu_confirm = true;
    control_injection = (1ull << BTN_L) | right;
    assert(sample() == directions);
    atomic_store(&equipped_drop.active, false);
    // Inputs observed while busy remain consumed until released, including
    // pointer/Enter/latched Plus/control inputs absent from the raw snapshot.
    assert(sample() == directions);
    script_buttons = key_buttons = pad_buttons = pointer_injection = control_injection = 0;
    menu_confirm = false; test_frame += 20; assert(sample() == directions);
    script_buttons = actions;
    assert(sample() == (actions | directions)); // release allows a genuinely new press
    atomic_store(&equipped_drop.active, true);
    assert(quick_drop_action_filter_buttons(UINT64_MAX) == UINT64_C(0xff0000));
    atomic_store(&equipped_drop.active, false);
    puts("input consumption and equipped HID gate tests passed");
    return 0;
}

// These standalone tests do not own a replacement selector.
bool quick_replace_enabled(void) { return false; }
bool quick_replace_active(void) { return false; }
bool quick_replace_card_drop_allowed(void) { return false; }
bool quick_replace_card_sort_allowed(uint64_t screen) { (void)screen; return false; }
uint64_t quick_replace_buttons(uint64_t b) { return b | replacement_retry; }
void tilinkbeats_input(uint64_t *b, int32_t *rx, int32_t *ry, bool p, uint64_t r, uint64_t l, uint64_t rt) { (void)b, (void)rx, (void)ry, (void)p, (void)r, (void)l, (void)rt; }
bool tilinkbeats_wheel(float notches) { (void)notches; return false; }
bool tilinkbeats_key(int key) { (void)key; return false; }
