#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define main unused_fs_main
#include "../runtime/settings.c"
#include "../runtime/looks.c"
#include "../runtime/hle/bindings.c"
// The HUD's panes, made up: glyphs.c moves them, and there is no game to have them
static uint64_t fake_slot_pane(int slot, const char *name) {
    static struct { int slot; _Alignas(8) char pane[0x100]; } panes[64];
    for (int i = 0; i < 64; i++) {
        char *own = panes[i].pane + 0xb8;
        if (!*own) panes[i].slot = slot, strcpy(own, name);
        if (panes[i].slot == slot && !strcmp(own, name)) return (uint64_t)(uintptr_t)panes[i].pane;
    }
    abort();
}
#define act_hud_slot_pane fake_slot_pane
#define act_a_slot_pane(name) fake_slot_pane(0, name)
#include "../runtime/nvn/glyphs.c"
#undef act_hud_slot_pane
#undef act_a_slot_pane
#include "../runtime/mods.c"
#ifdef IN
#undef IN
#endif
#ifdef OUT
#undef OUT
#endif
#include "../runtime/hle.h"
#include "../runtime/ipc.h"
#include "../runtime/language.h"
#include "../runtime/platform.h"
#include "../runtime/perfcount.h"
#undef SERVICE
#define SERVICE(name, fn) static void fn(Service *s, IpcReq *req, IpcResp *resp)
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#define rd32 fs_rd32  // (glyphs.c has its own)
#include "../runtime/services/fs.c"
#undef rd32
#undef main

const TextLanguage g_text_languages[] = {{"Auto", NULL, NULL}};
const VoiceLanguage g_voice_languages[] = {{"Auto", NULL}};
const int g_ntext_languages = 1, g_nvoice_languages = 1;
GameSites g_site;
uint64_t g_program_id;
const char *g_romfs_dir;
bool rt_resource(const char *name, const char *dev_rel, char *out, size_t n) {
    (void)name, (void)dev_rel, (void)out, (void)n;
    return false;
}
int input_pad_family(void) { return 0; }
static int device, device_flips;  // (flips: another device at every question, as with a mouse and a controller at once)
int input_last_device(void) { return device_flips ? device ^= 1 : device; }
bool input_menu_ab_swapped(void) { return false; }
bool pc_cursor_preview_active(void) { return false; }
bool pc_cursor_sensor_active(void) { return false; }
bool fsr3_upscaler_enabled(void) { return false; }
float winsize_refresh_rate(void) { return 0; }
void menu_tex_add(const uint8_t *b, uint64_t n) { (void)b, (void)n; }
int menu_tex_count(void) { return 0; }
void text_sheet_add(const uint8_t *b, size_t n, const TextSheetInfo *info) { (void)b, (void)n, (void)info; }
int text_sheet_count(void) { return 0; }
#include "../runtime/services/archive.c"
ssize_t romfs_image_pread(RomfsImage *img, void *buf, size_t n, uint64_t off) {
    (void)img, (void)buf, (void)n, (void)off;
    return -1;
}
RomfsImage *romfs_image_open(const char *dir, char *why, size_t why_size) {
    (void)dir, (void)why, (void)why_size;
    return NULL;
}
uint64_t plat_now_ns(void) { return 0; }
void kernel_watch_write(const char *what, uint64_t addr, uint64_t size) { (void)what, (void)addr, (void)size; }
const char *rt_version(void) { return "0.0"; }
uint64_t rt_log_bytes;
void rt_log_capped(void) {}
const int g_light_colour_count = 1;
int *light_colour_fields(int kind) { (void)kind; static int f[8]; return f; }
bool rtr_supported(void) { return false; }
uint64_t framepace_period_ns(void) { return 33333333; }
bool framepace_dialogue_ui(void) { return false; }
bool framepace_in_event(void) { return false; }
bool framepace_loading_ui(void) { return false; }
bool framepace_save_load_ui(void) { return false; }
bool framepace_title_ui(void) { return false; }
bool input_cam_live(void) { return false; }
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }
bool input_toggle_sprint_action(bool held) { return held; }
bool gf_is_dir(const char *path) { (void)path; return false; }
void guest_call(Cpu *c, uint64_t addr) { (void)c, (void)addr; }
RtDlcCheck rt_dlc_check(const char *root) { (void)root; return (RtDlcCheck){0}; }
const char *rt_dlc_state_name(RtDlcState state) { (void)state; return ""; }
ScCode sc_history_capture(const char *save_dir, ScReport *r) { (void)save_dir, (void)r; return (ScCode)0; }
uint8_t *sc_history_read(const char *save_dir, const char *id, size_t *size, bool *master) {
    (void)save_dir, (void)id, (void)size, (void)master;
    return NULL;
}
uint8_t *sc_load_entry_read(const char *save_dir, int slot, const char *id, size_t *size, bool *master) {
    (void)save_dir, (void)slot, (void)id, (void)size, (void)master;
    return NULL;
}
void sc_report_free(ScReport *r) { (void)r; }
const char *sp_session_save_dir(void) { return ""; }
bool text_upscale(const uint8_t *src, uint32_t w, uint32_t h, uint32_t scale, bool edges, uint32_t cell_w, uint32_t cell_h,
                  uint8_t *dst) {
    (void)src, (void)w, (void)h, (void)scale, (void)edges, (void)cell_w, (void)cell_h, (void)dst;
    return false;
}

static size_t append_sec(uint8_t *b, size_t o, const char tag[4], const void *body, uint32_t body_sz) {
    uint32_t sz = 8 + body_sz;
    memcpy(b + o, tag, 4);
    memcpy(b + o + 4, &sz, 4);
    memcpy(b + o + 8, body, body_sz);
    return o + sz;
}

static size_t append_pane(uint8_t *b, size_t o, const char tag[4], const char *name, float x, float y, float rz, float sx) {
    uint8_t body[96] = {0};
    strncpy((char *)body + 4, name, 24);
    float sy = 1.0f, w = 48.0f, h = 48.0f;
    memcpy(body + 36, &x, 4);
    memcpy(body + 40, &y, 4);
    memcpy(body + 56, &rz, 4);
    memcpy(body + 60, &sx, 4);
    memcpy(body + 64, &sy, 4);
    memcpy(body + 68, &w, 4);
    memcpy(body + 72, &h, 4);
    return append_sec(b, o, tag, body, sizeof body);
}

static size_t append_dim_txt(uint8_t *b, size_t o, const char *name, char letter, float x, float y) {
    uint8_t body[0x70] = {0};
    strncpy((char *)body + 4, name, 24);
    memcpy(body + 36, &x, 4);
    memcpy(body + 40, &y, 4);
    float one = 1.0f, fw = 20.4f, fh = 25.5f;
    memcpy(body + 60, &one, 4);
    memcpy(body + 64, &one, 4);
    uint32_t toff = 0x6C;
    memcpy(body + 0x5C, &toff, 4);
    memcpy(body + 0x68, &fw, 4);
    memcpy(body + 0x6C, &fh, 4);
    uint8_t full[0x78] = {0};
    memcpy(full, body, sizeof body);
    full[0x64] = (uint8_t)letter;
    return append_sec(b, o, "txt1", full, sizeof full);
}

static size_t build_synthetic_padocommand(uint8_t *b, int which) {
    memset(b, 0, 2048);
    memcpy(b, "FLYT\xFF\xFE\x14\x00\x00\x02\x08\x05", 12);
    size_t o = 0x14;
    uint8_t txl[40] = {0};
    txl[0] = 1;
    uint32_t toff = 8;
    memcpy(txl + 4, &toff, 4);
    strcpy((char *)txl + 8, (which == 0 || which == 3) ? "Nt_KeyBtnSubBaseAL_00^s" : "Nt_KeyBtnSubBaseBL_00^s");
    o = append_sec(b, o, "txl1", txl, sizeof txl);
    uint8_t fnl[28] = {0};
    fnl[0] = 1;
    uint32_t foff = 8;
    memcpy(fnl + 4, &foff, 4);
    strcpy((char *)fnl + 8, "Normal_00.bffnt");
    o = append_sec(b, o, "fnl1", fnl, sizeof fnl);
    o = append_pane(b, o, "pic1", "P_Base_00", 0.0f, 0.0f, (which == 2 || which == 3) ? 180.0f : 0.0f,
                    which == 2 ? -1.0f : 1.0f);
    static const char letters[4] = {'A', 'B', 'X', 'Y'};
    static const char *const tnames[4] = {"T_A_00", "T_B_00", "T_X_00", "T_Y_00"};
    static const float dim_xy[4][2] = {{26.2f, 0.8f}, {1.0f, -26.0f}, {0.8f, 26.0f}, {-25.5f, -0.2f}};
    for (int i = 0; i < 4; i++)
        if (i != which) o = append_dim_txt(b, o, tnames[i], letters[i], dim_xy[i][0], dim_xy[i][1]);
    static const float act_xy[4][2] = {{26.0f, 0.0f}, {0.0f, -26.0f}, {0.0f, 26.0f}, {-26.0f, 0.0f}};
    o = append_pane(b, o, "pan1", "N_BtnA_00", act_xy[which][0], act_xy[which][1], 0.0f, 1.0f);
    o = append_pane(b, o, "wnd1", "W_Base_00", which == 3 ? 33.0f : -33.0f, 0.0f, 0.0f, which == 3 ? -1.0f : 1.0f);
    o = append_pane(b, o, "txt1", "T_Guide_01", which == 3 ? -23.0f : 21.0f, 0.0f, 0.0f, 1.0f);
    o = append_pane(b, o, "pic1", "P_CaptureUse", which == 3 ? -60.0f : 60.0f, 0.0f, 0.0f, 1.0f);
    o = append_pane(b, o, "pan1", "N_Capture_00", act_xy[which][0] + (which == 3 ? -60.0f : 60.0f), act_xy[which][1], 0.0f, 1.0f);
    o = append_pane(b, o, "txt1", "T_Guide_00", which == 3 ? 37.0f : -39.0f, 0.0f, 0.0f, 1.0f);
    o = append_pane(b, o, "pic1", "Nt_KeyTexA_01", which == 3 ? 60.0f : -60.0f, 0.0f, 0.0f, 1.0f);
    o = append_pane(b, o, "pic1", "P_CaptureUse_01", act_xy[which][0] + (which == 3 ? -60.0f : 60.0f), act_xy[which][1], 0.0f, 1.0f);
    uint32_t total = (uint32_t)o;
    memcpy(b + 0xC, &total, 4);
    return o;
}

static const uint8_t *find_pane(const uint8_t *b, size_t n, const char *name) {
    size_t o = b[6] | b[7] << 8;
    while (o + 8 <= n) {
        uint32_t sz;
        memcpy(&sz, b + o + 4, 4);
        if (sz < 8 || o + sz > n) break;
        if (sz >= 84 && (!memcmp(b + o, "pan1", 4) || !memcmp(b + o, "pic1", 4) ||
                         !memcmp(b + o, "wnd1", 4) || !memcmp(b + o, "txt1", 4))) {
            if (!strncmp((const char *)b + o + 12, name, 24)) return b + o;
        }
        o += sz;
    }
    return NULL;
}

static bool nearf(float a, float b) { return fabsf(a - b) < 1e-4f; }

// A mod's Layout/Common.sblarc, made up: the four button layouts and the four letters' pictures
static size_t build_common(uint8_t *b, size_t cap, bool controls) {
    static const char *const names[5] = {"blyt/PaDoCommandA_00.bflyt", "blyt/PaDoCommandB_00.bflyt", "blyt/PaDoCommandX_00.bflyt",
                                         "blyt/PaDoCommandY_00.bflyt", "timg/__Combined.bntx"};
    enum { DATA = 0x200, EACH = 0x20 };
    memset(b, 0, cap);
    memcpy(b, "SARC\x14\0\xFF\xFE", 8);
    uint32_t v = DATA;
    memcpy(b + 0xC, &v, 4), memcpy(b + 0x14, "SFAT\x0C\0\x05\0", 8);
    size_t at = 0x20 + 5 * 16 + 8;
    for (uint32_t i = 0, name = 0; i < 5; i++) {
        uint32_t node[4] = {i, 1u << 24 | name / 4, i * EACH, i < 4 ? (i + 1) * EACH : (uint32_t)cap - DATA};
        const char *file = controls && i < 2 ? k_controls_layouts[i] : names[i];
        memcpy(b + 0x20 + i * 16, node, 16), strcpy((char *)b + at + name, file);
        name += (uint32_t)(strlen(file) + 4) & ~3u;
        if (i < 4) memset(b + DATA + i * EACH, 'a' + (int)i, EACH);
    }
    uint8_t *t = b + DATA + 4 * EACH;  // (the BNTX)
    for (uint32_t i = 0; i < (controls ? 6 : 4); i++) {
        uint8_t *brti = t + 0x20 + i * 0x100;
        uint64_t base = 0x20 + i * 0x100, name = base + 0x80, ptrs = base + 0xA0, data = base + 0xC0;
        uint32_t size = 0x20;
        memcpy(brti, "BRTI", 4), memcpy(brti + 0x50, &size, 4), memcpy(brti + 0x60, &name, 8), memcpy(brti + 0x70, &ptrs, 8);
        char *text = (char *)t + name + 2;
        if (!controls) t[name] = sprintf(text, "Nt_KeyTex%c_00^d", "ABXY"[i]);
        else if (i < 2) t[name] = sprintf(text, "Nt_NNillust_%02u^f", i);
        else t[name] = sprintf(text, "Nt_GamePadIllustSnn_%02u^f", i - 2);
        memcpy(t + ptrs, &data, 8), memset(t + data, '0' + (int)i, size);
    }
    return cap;
}

// The controller can still be original when the mod changes another file. Each drawing needs its own layout.
static void test_mod_controls(void) {
    static uint8_t game[0x900], mod[0x900];
    size_t n = build_common(game, sizeof game, true);
    memcpy(mod, game, n);
    mod[0x240] ^= 1;
    for (int layout = BUTTON_LAYOUT_AUTO; layout <= BUTTON_LAYOUT_XBOX; layout++) {
        g_settings.button_layout = layout;
        for (int i = 0; i < 2; i++) {
            assert(mod_uses_game_controls(game, n, mod, n, i));
            mod[0x200 + i * 0x20] ^= 1;
            assert(!mod_uses_game_controls(game, n, mod, n, i));
            assert(mod_uses_game_controls(game, n, mod, n, 1 - i));
            mod[0x200 + i * 0x20] ^= 1;
        }
        for (int i = 0; i < 6; i++) {
            uint8_t *picture = mod + 0x280 + 0x20 + i * 0x100 + 0xC0;
            *picture ^= 1;
            assert(!mod_uses_game_controls(game, n, mod, n, i >= 2));
            assert(mod_uses_game_controls(game, n, mod, n, i < 2));
            *picture ^= 1;
        }
    }
}

// A mod's own Pack/Bootup.pack: its buttons are moved only with a layout chosen by hand and the game's own letters (#1969)
static void test_mod_buttons(void) {
    static uint8_t game[0x900], mod[0x900];
    size_t n = build_common(game, sizeof game, false);
    memcpy(mod, game, n);
    g_settings.button_layout = BUTTON_LAYOUT_XBOX;
    assert(!hud_mod_keeps(game, n, mod, n));
    g_settings.button_layout = BUTTON_LAYOUT_AUTO;
    assert(hud_mod_keeps(game, n, mod, n));
    g_settings.button_layout = BUTTON_LAYOUT_XBOX;
    for (size_t i = 0; i < 4; i++) {
        uint8_t *picture = mod + 0x280 + 0x20 + i * 0x100 + 0xC0;
        picture[0x1F] ^= 1;  // (one byte of one letter's picture)
        assert(strstr(hud_mod_keeps(game, n, mod, n), "pictures"));
        picture[0x1F] ^= 1;
        mod[0x200 + i * 0x20 + 5] ^= 1;  // (one byte of one layout)
        assert(strstr(hud_mod_keeps(game, n, mod, n), "layouts"));
        mod[0x200 + i * 0x20 + 5] ^= 1;
    }
    mod[0x280 + 0x20 + 0x82] = 'M';  // (A's picture under another name)
    assert(hud_mod_keeps(game, n, mod, n));
    assert(hud_mod_keeps(game, n, mod, 0x100));  // (cut short)
}

// The icons are drawn for the device their number was made with, also when it changes in between (#1969)
static void test_icons_match_their_number(void) {
    g_settings.button_icons = ICONS_AUTO;
    uint32_t number[2];
    int kind[2];
    for (device = 0; device < 2; device++) number[device] = generation(false, &kind[device]);
    assert(number[0] != number[1] && kind[0] != kind[1]);
    device = 0, device_flips = 1;
    for (int i = 0; i < 8; i++) {
        int k;
        const uint32_t n = generation(false, &k);
        assert(n == number[k == kind[1]]);
    }
    device = 0, device_flips = 0;
    // The Controls page's drawing stays the one of the start
    g_settings.button_icons = ICONS_XBOX, g_console = -2;
    assert(!glyphs_console_stale() && glyphs_console() == HW_DEVICE_XBOX && !glyphs_console_stale());
    g_settings.button_icons = ICONS_NINTENDO;
    assert(glyphs_console_stale() && glyphs_console() == HW_DEVICE_XBOX);
    g_settings.button_icons = ICONS_AUTO, g_console = -2;
}

int main(void) {
    test_mod_controls();
    test_mod_buttons();
    test_icons_match_their_number();
    bind_reset(BIND_DEV_PAD);
    bind_reset(BIND_DEV_KEY);

    int pos[4];
    g_settings.button_layout = BUTTON_LAYOUT_AUTO;
    glyphs_hud_positions(pos);
    assert(pos[0] == 0 && pos[1] == 1 && pos[2] == 2 && pos[3] == 3);

    // Automatic follows g_bind_pad swaps (e.g. PS5 Cross / Circle swapped)
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_SOUTH;
    g_bind_pad[BIND_B] = SDL_GAMEPAD_BUTTON_EAST;
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 0 && pos[2] == 2 && pos[3] == 3);

    // Automatic also follows per-action swaps when g_bind_pad is at default
    bind_reset(BIND_DEV_PAD);
    g_act_pad[0] = SDL_GAMEPAD_BUTTON_SOUTH;   // Interact
    g_act_pad[14] = SDL_GAMEPAD_BUTTON_EAST;   // Cancel
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 0 && pos[2] == 2 && pos[3] == 3);
    bind_reset(BIND_DEV_PAD);

    // Explicit presets
    g_settings.button_layout = BUTTON_LAYOUT_SWAP_AB;
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 0 && pos[2] == 2 && pos[3] == 3);

    g_settings.button_layout = BUTTON_LAYOUT_XBOX;
    g_settings.button_icons = ICONS_NINTENDO;
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 0 && pos[2] == 3 && pos[3] == 2);

    // Under Xbox/PlayStation icons, BUTTON_LAYOUT_XBOX uses physical bindings (no double-swap)
    bind_reset(BIND_DEV_PAD);
    g_settings.button_icons = ICONS_XBOX;
    glyphs_hud_positions(pos);
    assert(pos[0] == 0 && pos[1] == 1 && pos[2] == 2 && pos[3] == 3);
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_SOUTH;
    g_bind_pad[BIND_B] = SDL_GAMEPAD_BUTTON_EAST;
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 0 && pos[2] == 2 && pos[3] == 3);
    g_settings.button_icons = ICONS_PLAYSTATION;
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 0 && pos[2] == 2 && pos[3] == 3);
    g_settings.button_icons = ICONS_AUTO;
    bind_reset(BIND_DEV_PAD);

    // An Xbox-lettered pad in Switch mode, HUD button layout Xbox (#1969): Activate rune on the Switch's A stays on the
    // A slot, at the bottom, and the dim letters keep the pad's own places whatever the actions are on
    g_settings.button_layout = BUTTON_LAYOUT_XBOX;
    glyphs_hud_positions(pos);
    assert(glyphs_hud_corner(SDL_GAMEPAD_BUTTON_EAST, pos) == 1 && glyphs_hud_corner(SDL_GAMEPAD_BUTTON_SOUTH, pos) == 0);
    assert(glyphs_hud_corner(SDL_GAMEPAD_BUTTON_NORTH, pos) == 3 && glyphs_hud_corner(SDL_GAMEPAD_BUTTON_WEST, pos) == 2);
    assert(glyphs_hud_corner(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, pos) == -1);
    assert(glyphs_hud_letter_host(2, pos) == SDL_GAMEPAD_BUTTON_NORTH);
    g_settings.button_icons = ICONS_XBOX;  // (an Xbox pad: its places are the buttons' own)
    glyphs_hud_positions(pos);
    assert(glyphs_hud_corner(SDL_GAMEPAD_BUTTON_EAST, pos) == 0);
    // Automatic, Jump and Attack exchanged by action: the slots change places, and each dim letter is the button there
    g_settings.button_icons = ICONS_AUTO;
    g_settings.button_layout = BUTTON_LAYOUT_AUTO;
    g_act_pad[2] = SDL_GAMEPAD_BUTTON_WEST, g_act_pad[3] = SDL_GAMEPAD_BUTTON_NORTH;
    glyphs_hud_positions(pos);
    assert(pos[2] == 3 && pos[3] == 2);
    assert(glyphs_hud_letter_host(2, pos) == SDL_GAMEPAD_BUTTON_WEST && glyphs_hud_letter_host(3, pos) == SDL_GAMEPAD_BUTTON_NORTH);
    bind_reset(BIND_DEV_PAD);
    g_bind_pad[BIND_X] = SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;  // (a letter whose button isn't a face button stays that one)
    glyphs_hud_positions(pos);
    assert(glyphs_hud_letter_host(2, pos) == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    bind_reset(BIND_DEV_PAD);

    // bind_pad_family() detection for PlayStation, Xbox, Nintendo, Steam Deck
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_PS4, 0, 0, NULL, false) == 2);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_PS5, 0, 0, NULL, false) == 2);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0x054c, 0, NULL, false) == 2);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0, 0, "DualSense Wireless Controller", false) == 2);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0, 0, "DualShock 4", false) == 2);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_XBOX360, 0, 0, NULL, false) == 1);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_XBOXONE, 0, 0, NULL, false) == 1);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0x045e, 0, NULL, false) == 1);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0x2dc8, 0x310b, "8BitDo Ultimate 2 Wireless Controller", false) == 1);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO, 0x057e, 0x2009, "Pro Controller", false) == 0);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0, 0, "Xbox Wireless Controller", false) == 1);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0, 0, "Generic X-Box pad", false) == 1);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO, 0, 0, NULL, false) == 0);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0x057e, 0, NULL, false) == 0);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, 0, 0, "Generic Gamepad", false) == 0);
    assert(bind_pad_family(SDL_GAMEPAD_TYPE_STANDARD, BIND_VALVE_VENDOR, BIND_DECK_PRODUCT, NULL, false) == 3);

    // glyphs_hud_positions_stale(): non-West Swap A/B updates live (not stale); West-crossing GameCube is stale
    int built[4] = {0, 1, 2, 3};
    glyphs_hud_positions_built(built);
    g_settings.button_layout = BUTTON_LAYOUT_SWAP_AB;
    assert(!glyphs_hud_positions_stale());
    g_settings.button_layout = BUTTON_LAYOUT_GAMECUBE;
    assert(glyphs_hud_positions_stale());

    g_settings.button_layout = BUTTON_LAYOUT_SWAP_XY;
    glyphs_hud_positions(pos);
    assert(pos[0] == 0 && pos[1] == 1 && pos[2] == 3 && pos[3] == 2);

    g_settings.button_layout = BUTTON_LAYOUT_GAMECUBE;
    glyphs_hud_positions(pos);
    assert(pos[0] == 1 && pos[1] == 3 && pos[2] == 0 && pos[3] == 2);

    // Patch synthetic PaDoCommandA/B/X/Y_00 under GameCube layout (A=South, B=West, X=East, Y=North)
    int panes = 0;
    for (int w = 0; w < 4; w++) {
        uint8_t src[2048], dst[2112];
        size_t sn = build_synthetic_padocommand(src, w);
        size_t dn = hud_letters_flyt(src, sn, dst, w, pos, &panes);
        assert(dn > sn);
        const uint8_t *btn = find_pane(dst, dn, "N_BtnA_00");
        const uint8_t *base = find_pane(dst, dn, "P_Base_00");
        const uint8_t *wbase = find_pane(dst, dn, "W_Base_00");
        assert(btn && base && wbase);
        float bx, by, rz, sx, wx, wsx;
        memcpy(&bx, btn + 44, 4);
        memcpy(&by, btn + 48, 4);
        memcpy(&rz, base + 64, 4);
        memcpy(&sx, base + 68, 4);
        memcpy(&wx, wbase + 44, 4);
        memcpy(&wsx, wbase + 68, 4);
        int act = pos[w];
        static const float exp_act[4][2] = {{26.0f, 0.0f}, {0.0f, -26.0f}, {0.0f, 26.0f}, {-26.0f, 0.0f}};
        assert(nearf(bx, exp_act[act][0]) && nearf(by, exp_act[act][1]));
        assert(nearf(rz, (act == 2 || act == 3) ? 180.0f : 0.0f));
        assert(nearf(sx, act == 2 ? -1.0f : 1.0f));
        assert(nearf(wx, act == 3 ? 33.0f : -33.0f));
        assert(nearf(wsx, act == 3 ? -1.0f : 1.0f));
        // The labels hang from the button's side: right-anchored (2) on the west, left (1) elsewhere, in both the
        // pane's origin (+9) and the text's position (+0x5C); the alignment (+0x5D) stays as it was (#1055)
        const uint8_t *g1 = find_pane(dst, dn, "T_Guide_01"), *g0 = find_pane(dst, dn, "T_Guide_00");
        assert(g1 && g0);
        uint8_t at = act == 3 ? 2 : 1;
        assert(g1[9] == at && g1[0x5C] == at && g1[0x5D] == 0);
        assert(g0[9] == at && g0[0x5C] == at && g0[0x5D] == 0);
    }
    assert(panes == 12);

    // A rune out with Activate rune on the top button: the slot goes there and stays there, and its character follows once
    // the panes had their time to settle; when the rune is put away it goes back
    static uint32_t playing;
    g_site.pause_state = (uint64_t)(uintptr_t)&playing;
    g_settings.button_layout = BUTTON_LAYOUT_AUTO, g_settings.prompts_follow = 1;
    static const int k_switch[4] = {SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST};
    for (int i = 0; i < 4; i++) g_bind_pad[BIND_A + i] = k_switch[i];
    for (int i = 0; i < ACT_COUNT; i++) g_act_pad[i] = ACT_FOLLOW;
    g_act_pad[ACT_ACTIVATE_RUNE] = SDL_GAMEPAD_BUTTON_NORTH;
    glyphs_hud_positions(pos);
    glyphs_hud_positions_built(pos);
    uint64_t slot = fake_slot_pane(0, "N_BtnA_00");
    setf(slot, 0x30, 26.0f), setf(slot, 0x34, 0.0f);
    for (int frame = 0; frame < 6; frame++) {
        a_asked_ms[ACT_ACTIVATE_RUNE] = (uint32_t)SDL_GetTicks() | 1;
        SDL_Delay(20);
        resolve_face();
        assert(nearf(getf(slot, 0x30), 0.0f) && nearf(getf(slot, 0x34), 26.0f));
    }
    assert(g_face[0][0] == SDL_GAMEPAD_BUTTON_NORTH && g_letter_swap == 2);
    playing = 1;  // (the pause menu)
    resolve_face();
    playing = 0, a_asked_ms[ACT_ACTIVATE_RUNE] = 0;
    SDL_Delay(RUNE_ASKED_MS + 20);
    g_act_pad[ACT_ACTIVATE_RUNE] = ACT_FOLLOW;
    resolve_face();
    assert(nearf(getf(slot, 0x30), 26.0f) && nearf(getf(slot, 0x34), 0.0f));

    // A mod's HUD, left as it is: the rune's prompt stays in the mod's place for A whatever the layout, with a rune or not,
    // and goes to the rune's button when that is another one
    glyphs_hud_built_reset();
    for (int place = 0; place < 2; place++) {
        const float x = place ? 0.0f : 26.0f, y = place ? -26.0f : 0.0f;
        setf(slot, 0x30, x), setf(slot, 0x34, y), g_rune_btn = 0;
        for (int layout = BUTTON_LAYOUT_AUTO; layout < BUTTON_LAYOUT_COUNT; layout++)
            for (int rune = 0; rune < 2; rune++) {
                g_settings.button_layout = layout;
                a_asked_ms[ACT_ACTIVATE_RUNE] = rune ? (uint32_t)SDL_GetTicks() | 1 : 0;
                SDL_Delay(rune ? 5 : RUNE_ASKED_MS + 5);
                for (int frame = 0; frame < 3; frame++) resolve_face();
                assert(nearf(getf(slot, 0x30), x) && nearf(getf(slot, 0x34), y));
            }
    }
    setf(slot, 0x30, 26.0f), setf(slot, 0x34, 0.0f), g_rune_btn = 0;
    g_act_pad[ACT_ACTIVATE_RUNE] = SDL_GAMEPAD_BUTTON_NORTH;
    a_asked_ms[ACT_ACTIVATE_RUNE] = (uint32_t)SDL_GetTicks() | 1;
    SDL_Delay(5);
    resolve_face();
    assert(nearf(getf(slot, 0x30), 0.0f) && nearf(getf(slot, 0x34), 26.0f));
    g_act_pad[ACT_ACTIVATE_RUNE] = ACT_FOLLOW;

    // Settings load/save round-trip for button_layout
    const char *tmp = "build/test_hud_button_layout.ini";
    setenv("SAVAGEWIND_SETTINGS", tmp, 1);
    g_settings.button_layout = BUTTON_LAYOUT_GAMECUBE;
    settings_save();
    FILE *fp = fopen(tmp, "r");
    assert(fp != NULL);
    char buf[4096] = {0};
    fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    unlink(tmp);
    assert(strstr(buf, "button_layout = gamecube") != NULL);

    puts("PASS: HUD button layout positions and FLYT patching");
    return 0;
}
