// Savage Wind's settings as pages of the game's own Options screen (pause menu > System > Options): the game draws
// them, with its font, sounds and cursor. The first page has one button per section (Gameplay: the game's own
// options; Video, Audio, Controls: the game's camera options and the mouse; Keyboard, Controller, Language;
// Accessibility: assists) and a Quit button; A on a section shows its page, B goes back. The screen opens from the
// pause menu (System > Options) and from the title screen menu (Options); this replaces the overlay menu in game
// (menu.mm). Quit (here, and in place of the title menu's amiibo settings) asks with the game's own dialog: desktop or
// the Savage Wind start screen.
//
// The game side (tools/patches.py): the screen builds one row per entry of a static option table each time it opens
// (g_site.opt_table: its count, entries, row count and row order; 1.8.2 0x7001cccd98..0x7001cccdb0). The
// first time it opens, the table is pointed at a copy with this file's entries after the game's 14; each opening then
// gets the row order of the page asked for. Rows of these entries have their value, texts and A handled here. A page
// change closes the screen; the title menu's update (rt_opt_title_tick) or the pause System page's Options state
// (rt_opt_pause_tick) opens it again.
//
// Threads: every hook runs on the game's thread, inside the screen's own functions.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <SDL3/SDL.h>

#include "i18n.h"
#include "binding_row_layout.h"
#include "caption_font.h"
#include "auto_quality_ui.h"
#include "option_rows.h"
#include "../korok_sensor.h"

extern "C" {
#include "../achievements.h"
#include "../confirm_button.h"
#include "../input_bind.h"
#include "../language.h"
#include "../game_flags.h"
#include "../game_sites.h"
#include "../nvn/glyphs.h"
#include "../nvn/output_scale.h"
#include "../problem_report.h"
#include "../motion.h"
#include "../settings.h"
#include "../services/save_convert.h"
bool rtr_supported(void);  // (nvn/vulkan/raytrace.h)
bool rtr_started_with(void);
#include "../gamelib.h"
#include "../color_grade.h"
#include "../looks.h"
#include "../light_colour.h"
#include "../dlss_fetch.h"
#include "../dualsense_speaker.h"
#include "../xess_fetch.h"
#include "../pc_cursor.h"
#include "../window_size.h"
void guest_call(Cpu *, uint64_t);
Cpu *kernel_current_cpu(void);
void rt_request_reboot(int kind);           // runtime/main.c (1: start the game again)
void menu_request_window_apply(void);       // menu.mm (fullscreen / window size, applied by the window loop)
void menu_size_list_open(void);             // menu.mm (Window size's list, over the screen)
void menu_open_page(int id);                // menu.mm (the F1 menu on a page: the game's Options and Achievements buttons)
bool menu_size_list_up(void);
bool renderer_gpu_rtx(void);                // vulkan/device.c, metal.m
const char *vk_hdr_icc_description(void);   // runtime/nvn/vulkan/device.c
const char *vk_hdr_output_name(void);       // "HDR10" or "SDR"
bool vk_hdr_game_enabled(void);
bool vk_feedback_once(void);                // runtime/nvn/vulkan/exec.c (Scene copies; Vulkan only)
}

namespace {

// ---- guest memory (main is mapped at its runtime address: plain pointers)
uint32_t rd32(uint64_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
void wr8(uint64_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }
void wr32(uint64_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
void wr64(uint64_t a, uint64_t v) { *(volatile uint64_t *)(uintptr_t)a = v; }

// (the game version's addresses: runtime/game_sites.h)
#define OPT_COUNT (g_site.opt_table)
#define OPT_ENTRIES (g_site.opt_table + 8)
#define OPT_ROWS (g_site.opt_table + 0x10)
#define OPT_ORDER (g_site.opt_table + 0x18)
#define SCREEN_MGR (g_site.screen_mgr)  // ScreenMgr *: +0x28 screen count, +0x30 screen pointers by id
const uint32_t SCREEN_OPTIONS = 0x34;
const uint32_t MENU_OPTIONS_ACTIVE = 0x6a;  // title menu [title_options_state] while its Options button's screen is up
const uint32_t SCREEN_DIALOG = 0x39, TITLE_AMIIBO_BUTTON = 0x6c;
#define DIALOG_ANSWER (g_site.dialog_answer)  // the dialog's answer (1.8.2 FUN_7100d46068 takes it)
const uint32_t DIALOG_NO_ANSWER = 0xd;
const int GAME_ENTRIES = 14;
// the game's entries (game data flag names): 1 CameraUpDownReverse, 2 CameraRLReverse, 4 GyroOnOff (motion aiming),
// 7 StickSensitivity, 9 AmiiboItemOnOff, 11 / 12 VoiceLanguage (a button or a level, one per platform),
// 13 DisplaySpecialMode (Toy-Con VR Goggles)
const uint32_t GAME_CAMERA_Y = 1, GAME_CAMERA_X = 2, GAME_GYRO = 4, GAME_CAMERA_SENSITIVITY = 7, GAME_AMIIBO = 9,
               GAME_VOICE_BUTTON = 11, GAME_VOICE_LEVEL = 12, GAME_VR = 13;
const uint32_t MSG_BASE = 9000;  // this file's message ids: MSG_BASE + item * 256 + part (the game's are 0000-0100)
enum { MSG_TITLE = 0, MSG_DESC = 1, MSG_BUTTON = 2, MSG_KEY = 3, MSG_PAD = 4, MSG_VALUE = 16 };
enum { MSG_TITLE_QUIT = 1, MSG_QUIT_QUESTION, MSG_QUIT_DESKTOP, MSG_QUIT_START, MSG_PAUSE_ACH, MSG_ACH_TITLE, MSG_EQUIP_SET, MSG_KOROKS, MSG_KOROK_NEARBY, MSG_KOROK_SEARCHING };  // (storage ids below MSG_BASE)

// Row object (0x98 bytes, FUN_7100d1d828): +0x00 screen, +0x50 entry, +0x54 on/off, +0x58 value, +0x5c max,
// +0x60 min, +0x64 button state, +0x68 flag type
struct Entry {           // the game's option entry (0x30)
    uint64_t name_vtbl;  // sead::SafeString: the game data flag name
    uint64_t name;
    uint32_t kind;       // KIND_*
    uint32_t desc, title, first_value, last_value, button_off, button_on, pad;
};
static_assert(sizeof(Entry) == 0x30);
enum { KIND_TOGGLE = 0, KIND_CHOICE = 1, KIND_BUTTON = 2 };

enum Page { P_MAIN, P_GAMEPLAY, P_VIDEO, P_COLOUR, P_AUDIO, P_CONTROLS, P_BINDS, P_LANGUAGE, P_ACCESS, P_VIDEO_ADV, P_HDR,
            P_HUD, P_ACHIEVEMENTS, P_COUNT };
// A_FIXED: a greyed row for an input that can never be rebound (Item.arg: 0 Esc, 1 F2); A_BIND: Item.arg is a binding slot (an input, or BIND_ACTION + an action); the next key, mouse button or controller button binds it
enum Action { A_NONE, A_PAGE, A_BIND, A_BINDS_HEADER, A_RESET_BINDS, A_RESTART, A_QUIT, A_SIZE_LIST, A_FIXED, A_REPORT, A_SAVE_HDR_LOOK, A_RESET_LIGHTS,
              A_CHOOSE_QUALITY };
static char g_report_dir[64];  // Problem report: the zip made this run (its row's description names it)

struct Item {
    int page;
    int kind;
    const char *title, *desc;
    const char *button;                          // KIND_BUTTON: its text (NULL: label(item, -1))
    int (*count)(const Item &);                  // KIND_CHOICE: number of values
    const char *(*label)(const Item &, int v);   // KIND_CHOICE: value v's text
    int (*get)(const Item &);
    void (*set)(const Item &, int v);
    int def;                                     // the default value ("reset to defaults")
    int action, arg;                             // KIND_BUTTON (arg: also a choice's own number)
    const char *(*desc_fn)(const Item &);        // a description made when shown (NULL: desc)
    void (*reset)(const Item &);                 // "reset to defaults" when it isn't set(def)
    bool (*value_off)(const Item &, int v);      // KIND_CHOICE: value v can't be picked yet (shown greyed)
    bool wrap;                                   // KIND_CHOICE: a step past either end goes to the other one
};

// A look is on and used (runtime/looks.h): the tone mapper and the LUT, which it replaces, are greyed
#ifdef SW_METAL
bool look_used(void) { return false; }
#else
bool look_used(void) { return g_settings.color_look && !vk_hdr_game_enabled(); }
#endif

std::vector<Item> g_items;
void build_items(void);
// (built once, by whichever comes first: the game's Options screen on the game's thread, or the F1 menu)
void ensure_items(void) {
    static std::once_flag once;
    std::call_once(once, [] { if (g_items.empty()) build_items(); });
}
std::vector<Entry> g_entries;
std::vector<uint32_t> g_order[P_COUNT];
std::vector<std::string> g_names;  // the entries' flag names (never a real game data flag)
uint64_t g_installed;              // address of g_entries while the game uses it
int g_cur_page = P_MAIN, g_next_page = P_MAIN;
bool g_reopen;                     // a page change closed the screen: open it again once it has gone
bool g_switching;                  // ... and its next opening shows g_next_page (any other opening: the first page)
bool g_ach_direct;                 // the screen was opened on Achievements by the pause menu's button: B closes it
uint64_t g_quit_dialog;            // the quit question's dialog while it is up
uint64_t g_quit_owner;             // ... and the screen it came from (title menu or Options; its input is off meanwhile)
bool g_quit_texts;                 // ... and its texts are still to be given (its two-button layout comes next)
uint64_t g_cap_row;                // a binding row whose capture is running
int cap_slot_was = -1;             // ... and its slot (for the redraw once it has ended)
uint64_t g_size_row;               // the Window size row whose list was opened
std::atomic<bool> g_size_redraw;   // ... and a size was picked there (render thread): redraw it
std::vector<uint64_t> g_dirty;     // rows to redraw, one per frame
std::chrono::steady_clock::time_point g_hold_until;
std::unordered_map<uint32_t, std::u16string> g_text;

// ---- values
const char *const k_perf[] = {"Off", "FPS", "Full"};
// Upscaler: Off (the game's image scaled plainly), this OS's spatial upscaler, and the temporal ones still to come. A
// value that can't be picked yet (Item.value_off) is shown greyed and never stored: g_shown keeps the row on it until
// the page opens again. So are the upscaler's modes until the game renders below the window's size (output_scale.c).
#ifdef SW_METAL
const int k_ups_value[] = {UPSCALE_OFF, UPSCALE_METALFX};
#else
const int k_ups_value[] = {UPSCALE_OFF, UPSCALE_FSR1, UPSCALE_FSR3, UPSCALE_FSR4, UPSCALE_DLSS, UPSCALE_XESS};
#endif
#ifdef SW_METAL
const int UPS_DEFAULT = 1;  // (UPSCALE_DEFAULT: MetalFX)
#else
const int UPS_DEFAULT = 0;  // (UPSCALE_DEFAULT: Off, the window's resolution)
#endif
std::vector<int> g_shown;   // per item: the value shown instead of get(), one that can't be picked yet (-1: none)
const char16_t GREY = 3;    // (the game's message colour for greyed values)
const char16_t RED = 0, GREEN = 1;  // (the game's message colours: an achievement locked / unlocked)
// (shown with Native first, largest to smallest: k_modes_order maps a row index to settings.h UPQ_*)
const char *const k_modes[] = {"Ultra Quality", "Quality", "Balanced", "Performance", "Ultra Performance", "Native", "Dynamic"};
const int k_modes_order[] = {UPQ_NATIVE, UPQ_ULTRA, UPQ_QUALITY, UPQ_BALANCED, UPQ_PERFORMANCE, UPQ_ULTRA_PERFORMANCE,
                             UPQ_DYNAMIC};
int upscale_mode_base(void) {
    return rt_temporal_upscaler() ? 0 : 1;
}
// The upscaler row may be showing a greyed technology that was not stored. The mode row follows that highlight:
// a technology we don't have keeps the scale row at Off, greyed; one we do have shows its presets.
int upscaler_row_value(void) {
    for (size_t i = 0; i < g_items.size(); i++) {
        if (!g_items[i].title || strcmp(g_items[i].title, "Upscaler")) continue;
        int x = g_items[i].get(g_items[i]);
        if (i < g_shown.size() && g_shown[i] >= 0) x = g_shown[i];
        if (x < 0 || x >= (int)(sizeof k_ups_value / sizeof k_ups_value[0])) return UPSCALE_OFF;
        return k_ups_value[x];
    }
    return g_settings.upscaler;
}
bool upscaler_modes_on(void) {
    int u = upscaler_row_value();
    return u != UPSCALE_OFF && upscaler_available(u) && upscale_modes_available();
}
// a mode's name: Native is DLAA with DLSS (NVIDIA's name for its 1x)
const char *upscale_mode_name(int q) {
    return upscale_mode_is_dlaa(q) ? "DLAA" : k_modes[q];
}
// (the last one, Dynamic, is the dynamic resolution)
int upscale_mode_count(void) { return (int)(sizeof k_modes_order / sizeof k_modes_order[0]); }
#ifdef SW_METAL
const char *const k_aa[] = {"Off", "SMAA"};
#else
const char *const k_aa[] = {"Off", "FXAA", "SMAA", "TAA"};  // (settings.h AA_ROW_*)
#endif
const char *const k_aniso[] = {"Off", "2x", "4x", "8x", "16x"};  // (settings anisotropy 0..4)
const char *const k_tex_lod[] = {"Default", "Sharp", "Sharper", "Ultra"};  // (settings tex_lod_bias 0..3)
const char *const k_grass_dist[] = {"Follow draw distance", "Potato", "Original", "Medium", "High"};
const char *const k_ach_popup_styles[] = {"Classic", "Steam", "PlayStation", "Xbox", "None"};
// (shown with Potato first, the nearest: k_drawdist_order maps a row index to settings.h DRAWDIST_*)
const char *const k_drawdist[] = {"Original", "High", "Savage", "Potato"};  // (settings.h DRAWDIST_*; the ini: medium, high)
const int k_drawdist_order[] = {DRAWDIST_POTATO, DRAWDIST_ORIGINAL, DRAWDIST_MEDIUM, DRAWDIST_HIGH};
constexpr int k_haze[] = HAZE_CHOICES;
// Accessibility > Weapon wear: percent of the game's wear, a name and the factor shown beside it
constexpr int k_wear[] = {0, 12, 17, 20, 25, 33, 50, 100, 150, 200, 250, 300};
// Video > Colour > Screen filter (settings.h FILTER_*)
const char *const k_outline[OUTLINE_COLOURS] = {"Off", "Red", "Orange", "Yellow", "Green", "Cyan", "Blue", "Pink", "White"};
const char *const k_filter_hud[] = {"Automatic", "On", "Off"};
const char *const k_filter[FILTER_COUNT] = {
    "Off", "CRT television", "Scanlines", "Composite video", "Old tape", "Black and white TV",
    "LCD grid", "Dot matrix", "Four greens", "Four greys", "Early colour screen", "Mosaic", "216 colours", "Smooth pixels",
    "3D glasses, red and cyan"};
// Accessibility > Colour vision (runtime/colour_vision.h): the type (settings.h COLOUR_VISION_*) and its strength, %
const char *const k_cvd_name[COLOUR_VISION_COUNT] = {"Off", "Protanopia", "Deuteranopia", "Tritanopia"};
const char *const k_cvd_desc[COLOUR_VISION_COUNT] = {
    "For colour blindness: shifts the colours of the whole picture, HUD included, so colours that look alike come apart.",
    "Protanopia: red looks dark and close to green. The whole picture, HUD included, is corrected.",
    "Deuteranopia: green and red look alike. The whole picture, HUD included, is corrected.",
    "Tritanopia: blue and green, and yellow and pink, look alike. The whole picture, HUD included, is corrected.",
};
constexpr int k_cvd_strength[] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static_assert(k_cvd_strength[9] == COLOUR_VISION_STRENGTH_DEFAULT);
const char *const k_wear_name[] = {"Fairy", NULL, NULL, NULL, NULL, NULL, "Peter Pan", "Hylian", "Hero", "Master", "Legend", "Dude, are you ok?"};
const char *const k_wear_times[] = {"0x", "0.12x", "0.17x", "0.2x", "0.25x", "0.33x", "0.5x", "1x", "1.5x", "2x", "2.5x", "3x"};  // percent (Video > Haze)
// (shown with Potato first, the smallest: k_shadow_order maps a row index to settings.h SHADOW_*)
const char *const k_shadow[] = {"Console (896)", "High (2048)", "Ultra (4096)", "Savage (8192)", "Potato (448)"};  // (SHADOW_*)
const int k_shadow_order[] = {SHADOW_POTATO, SHADOW_CONSOLE, SHADOW_HIGH, SHADOW_ULTRA, SHADOW_EXTREME};
const char *const k_text[] = {"Off", "2x", "4x"};  // (sharper_text / 2)
const char *const k_text_speed[TEXT_SPEED_COUNT] = {"Normal", "Fast", "Instant"};
const char *const k_icons[] = {"Automatic", "Keyboard", "Xbox", "PlayStation", "Nintendo", "Steam Deck"};  // (ICONS_*)
const char *const k_rstick_rot[RSTICK_ROT_COUNT] = {"Off", "90 deg CW", "180 deg", "90 deg CCW"};  // (RSTICK_ROT_*)
static int fps_at(int x) { const int *l; fps_choices(&l); return l[x]; }  // frame rate (0: Off, no limit)
static int fps_count() { const int *l; return fps_choices(&l); }
static int fps_default_index() {
    for (int i = 0; i < fps_count(); i++)
        if (fps_at(i) == FPS_DEFAULT) return i;
    return 0;
}
const char *const k_vsync[VSYNC_COUNT] = {"On", "Fast", "Adaptive", "Off"};  // (settings.h VSYNC_*)
const char *const k_hdr[HDR_COUNT] = {"Automatic", "On", "Off"};               // (settings.h HDR_*)
const char *const k_scene_copies[SCENE_COPIES_COUNT] = {"Automatic", "Fast", "Exact"};  // (settings.h SCENE_COPIES_*)
const char *const k_fsmode[FSMODE_COUNT] = {"Automatic", "Borderless", "Exclusive"};  // (settings.h FSMODE_*)
constexpr int k_sens[] = {10, 25, 50, 75, 100, 125, 150, 200, 250, 300, 400, 500, 600, 800, 1000};  // mouse sensitivity, %
constexpr int SENS_DEFAULT = 9;  // (300%: MOUSE_SENS_DEFAULT)
static_assert(k_sens[SENS_DEFAULT] == 300);
constexpr int k_sens_y[] = MOUSE_SENS_Y_CHOICES;  // vertical mouse sensitivity, % of the horizontal
constexpr int SENS_Y_DEFAULT = 5;
static_assert(k_sens_y[SENS_Y_DEFAULT] == 100);
constexpr int k_motion_sens[] = {25, 50, 75, 100, 125, 150, 200, 250, 300, 400};  // motion sensitivity, %
constexpr int MOTION_SENS_DEFAULT = 3;
static_assert(k_motion_sens[MOTION_SENS_DEFAULT] == 100);
constexpr int k_damage[] = DAMAGE_CHOICES;  // Accessibility's damage multipliers, %
constexpr int DAMAGE_DEFAULT = 3;
static_assert(k_damage[DAMAGE_DEFAULT] == 100);
constexpr int k_dodge_window[] = PERFECT_DODGE_WINDOW_CHOICES;  // Accessibility's perfect dodge window, %
constexpr int DODGE_WINDOW_DEFAULT = 1;
static_assert(k_dodge_window[DODGE_WINDOW_DEFAULT] == 100);
constexpr int k_guard_window[] = PERFECT_GUARD_WINDOW_CHOICES;  // Accessibility's perfect guard window, %
constexpr int k_fov[] = FOV_CHOICES;  // field of view, % of the game's own
constexpr int FOV_DEFAULT_INDEX = 3;
static_assert(k_fov[FOV_DEFAULT_INDEX] == 100);
constexpr int k_hud_size[] = HUD_SIZE_CHOICES;  // the HUD's size, % of the game's own (0: hidden)
constexpr int HUD_SIZE_DEFAULT_INDEX = 11;
static_assert(k_hud_size[HUD_SIZE_DEFAULT_INDEX] == 100);
constexpr int k_loading_time[] = {0, 5, 10, 15};  // Minimum loading screen time, s
constexpr int k_menu_speed[] = MENU_SPEED_CHOICES;  // menu cursor/UI speed, % of the game's own
constexpr int MENU_SPEED_DEFAULT_INDEX = 3;
static_assert(k_menu_speed[MENU_SPEED_DEFAULT_INDEX] == 100);
constexpr int k_deadzone[] = {0, 3, 5, 8, 10, 12, 15, 20, 25, 30, 40};  // stick dead zone, % of full tilt
constexpr int DEADZONE_DEFAULT = 4;
static_assert(k_deadzone[DEADZONE_DEFAULT] == (int)(STICK_DEADZONE_DEFAULT * 100 + 0.5f));
constexpr int k_rumble_strength[] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};  // vibration strength %
constexpr int RUMBLE_STRENGTH_DEFAULT_INDEX = 9;
static_assert(k_rumble_strength[RUMBLE_STRENGTH_DEFAULT_INDEX] == 100);
const char *const k_ds_speaker[DS_SPEAKER_COUNT] = {"Off", "Layered", "Focused"};
constexpr int k_ds_speaker_vol[] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};  // DualSense speaker loudness %
constexpr int DS_SPEAKER_VOL_DEFAULT_INDEX = 4;
static_assert(k_ds_speaker_vol[DS_SPEAKER_VOL_DEFAULT_INDEX] == DS_SPEAKER_VOL_DEFAULT);
constexpr int k_ds_speaker_main[] = {0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100};  // %
const char *const k_invert[] = {"Off", "Up and down", "Left and right", "Both"};  // (MOTION_INVERT_* bits)
constexpr int k_motion_sens_y[] = MOTION_SENS_Y_CHOICES;  // vertical motion aiming, % of the motion sensitivity
constexpr int MOTION_SENS_Y_DEFAULT = 5;
static_assert(k_motion_sens_y[MOTION_SENS_Y_DEFAULT] == 100);
const char *const k_motion_source[MOTION_SOURCE_COUNT] = {"Automatic", "Controller", "DSU server", "Off"};  // (settings.h)
#define N(a) (int)(sizeof(a) / sizeof((a)[0]))
int g_nluts = 1;  // Colour > LUT's values (color_lut_list: None, the shipped ones, the player's), listed per opening

int nearest(const int *v, int n, float x) {
    int best = 0;
    for (int i = 1; i < n; i++)
        if (fabsf(v[i] - x) < fabsf(v[best] - x)) best = i;
    return best;
}

std::string pct(int v) { return std::to_string(v) + "%"; }

// Confirm button's: what its value means here first (the page scrolls a long text along), then the row
static const char *confirm_desc(const Item &) {
    static std::string s;
    const int now = confirm_button();
    s.clear();
    if (glyphs_hud_positions_stale()) s += std::string(tr("Restart the game to update the HUD buttons.")) + " ";
    if (now == CONFIRM_CUSTOM)
        s += std::string(tr("Custom: your earlier settings or key bindings don't match either layout. They stay as they "
                            "are until you choose Right or Bottom.")) + " ";
    else if (now == CONFIRM_RIGHT && bind_label_family() != 0)
        s += std::string(tr("On your controller the right button confirms now. Bottom changes that.")) + " ";
    s += tr("Which button confirms, in play and in every menu; the other one goes back. Right: the Nintendo layout. "
            "Bottom: the Xbox layout, also for PlayStation controllers.");
    return s.c_str();
}

// Button icons': the Controls page's drawing is made when the game starts (glyphs_console)
static const char *icons_desc(const Item &it) {
    static std::string s;
    s = glyphs_console_stale() ? std::string(tr("Restart the game to change the controller drawn on the Controls page.")) + " " : "";
    s += tr(it.desc);
    return s.c_str();
}

Item toggle(int page, const char *title, const char *desc, int (*get)(const Item &), void (*set)(const Item &, int),
            int def) {
    Item it = {};
    it.page = page, it.kind = KIND_TOGGLE, it.title = title, it.desc = desc, it.get = get, it.set = set, it.def = def;
    return it;
}

Item choice(int page, const char *title, const char *desc, int (*count)(const Item &),
            const char *(*label)(const Item &, int), int (*get)(const Item &), void (*set)(const Item &, int), int def) {
    Item it = toggle(page, title, desc, get, set, def);
    it.kind = KIND_CHOICE, it.count = count, it.label = label;
    return it;
}

// KIND_CHOICE: the values the game's row has. A wrapping choice has two more, 0 and count + 1, one past each end:
// stepping onto one stores the value at the other end (value v is the game's v + 1)
int game_count(const Item &it) { return it.kind != KIND_CHOICE ? 2 : it.count(it) + (it.wrap ? 2 : 0); }
int game_value(const Item &it, int g) {
    int n = it.count(it);
    return it.wrap ? (g - 1 + n) % n : g;
}

Item button(int page, const char *title, const char *desc, const char *text, int action, int arg) {
    Item it = {};
    it.page = page, it.kind = KIND_BUTTON, it.title = title, it.desc = desc, it.button = text, it.action = action;
    it.arg = arg;
    return it;
}

// Window size: the sizes offered now (runtime/window_size.c; fullscreen can offer more)
int winsize_items(WinSize *list) { return winsize_list(list, g_settings.fullscreen); }
int winsize_index(WinSize s) {
    WinSize list[WINSIZE_MAX];
    int n = winsize_items(list);
    for (int i = 0; i < n; i++)
        if (list[i].w == s.w && list[i].h == s.h) return i;
    return 0;
}

// A value that can't be picked yet: its name and why ("(coming soon)")
const char *soon(const char *name, const char *why = "(coming soon)") {
    static std::string s[8];
    static int i;
    std::string &o = s[i++ & 7];
    o = std::string(tr(name)) + " " + tr(why);
    return o.c_str();
}

const char *ups_label(const Item &, int x) {
    int u = k_ups_value[x];
    if (u == UPSCALE_OFF) return tr("Off");
    if (u == UPSCALE_METALFX) return tr("MetalFX");
    if (u == UPSCALE_FSR1) return tr("AMD FSR 1");
    if (u == UPSCALE_FSR3) return upscaler_available(u) ? tr("AMD FSR 3") : soon("FSR 3");
    if (u == UPSCALE_FSR4)
        return upscaler_available(u) ? tr("AMD FSR 4") : soon("FSR 4", fsr4_why_not());
    if (u == UPSCALE_XESS)
        return upscaler_available(u) ? tr("Intel XeSS")
               : soon("XeSS", xess_fetch_missing() ? "(download it in Savage Wind Configuration)" : "(libxess.dll needed)");
    if (upscaler_available(UPSCALE_DLSS)) {
        static std::string available;
        available = tr("DLSS");
        return available.c_str();
    }
    return soon("DLSS", dlss_fetch_missing() ? "(download it in Savage Wind Configuration)" : "(NVIDIA RTX only)");
}

const char *fps_label(const Item &, int x) {
    static char buf[32];
    if (x == fps_count()) return tr("Match display");  // (settings fps_display)
    if (!fps_at(x)) return tr("Off");
    snprintf(buf, sizeof buf, tr("%d FPS"), fps_at(x));
    return buf;
}

// What a slot is bound to on the keyboard / mouse and on the controller. An action shows the button it answers to now
// (act_effective: where the game's Swap jump and cancel puts a factory binding, Sprint's for a following Lower shield).
const char *slot_key_text(int slot) {
    if (bind_slot_is_action(slot)) {
        int h = act_effective(BIND_DEV_KEY, slot - BIND_ACTION, NULL);
        return h == ACT_NONE ? tr("Unbound") : tr(bind_key_label(h));
    }
    return tr(bind_key_label(bind_host(BIND_DEV_KEY, slot, false)));
}
const char *slot_pad_text(int slot) {
    if (bind_slot_is_action(slot)) {
        int h = act_effective(BIND_DEV_PAD, slot - BIND_ACTION, NULL);
        return h == ACT_NONE ? tr("Unbound") : tr(bind_pad_label(h, bind_label_family()));
    }
    return tr(bind_pad_label(bind_host(BIND_DEV_PAD, slot, false), bind_label_family()));
}
bool slot_has_pad(int slot) { return bind_slot_is_action(slot) || bind_pad_slot(slot); }

const char *bind_label(const Item &it, int) {
    static char buf[160];
    int dev, slot, ms;
    if (bind_capture_active(&dev, &slot, &ms) && slot == it.arg)
        return tr(slot_has_pad(slot) ? "Press a key or button..." : "Press a key...");
    if (slot_has_pad(it.arg)) snprintf(buf, sizeof buf, "%s  |  %s", slot_key_text(it.arg), slot_pad_text(it.arg));
    else snprintf(buf, sizeof buf, "%s", slot_key_text(it.arg));
    return buf;
}

void build_items(void) {
    std::vector<Item> &v = g_items;
    // first page: the sections (the game's own options are on Gameplay and Controls)
    v.push_back(button(P_MAIN, "Gameplay", "Mini-map, HUD, jump button and more.", "Open", A_PAGE, P_GAMEPLAY));
    v.push_back(button(P_MAIN, "Video", "Screen, resolution and image quality.", "Open", A_PAGE, P_VIDEO));
#ifndef SW_METAL
    v.push_back(button(P_MAIN, "Colour", "Presets, exposure, contrast, saturation and LUTs.", "Open", A_PAGE, P_COLOUR));
#endif
    v.push_back(button(P_MAIN, "Audio", "Volume and sound effects.", "Open", A_PAGE, P_AUDIO));
    v.push_back(button(P_MAIN, "Controls", "Camera, motion, d-pad, mouse and button icons.", "Open", A_PAGE, P_CONTROLS));
    v.push_back(button(P_MAIN, "Key bindings", "Which key, mouse button or controller button does what.", "Open", A_PAGE, P_BINDS));
    v.push_back(button(P_MAIN, "Language", "Language of the texts and of the voices.", "Open", A_PAGE, P_LANGUAGE));
    v.push_back(button(P_MAIN, "Accessibility", "Colour vision, and assists that make the game easier.", "Open", A_PAGE,
                       P_ACCESS));
    v.push_back(button(P_MAIN, "Problem report",
                       "A zip file to attach to a bug report: the log of the last two runs, your settings and a short "
                       "system summary. No game files and no saves.",
                       "Make", A_REPORT, 0));
    v.back().desc_fn = [](const Item &it) {
        static char buf[256];
        if (!g_report_dir[0]) return it.desc;
        snprintf(buf, sizeof buf, tr("Made %s in the data folder. Attach this file to your report."), g_report_dir);
        return (const char *)buf;
    };
    v.push_back(button(P_MAIN, "Quit game", "To the desktop, or back to the Savage Wind start screen.", "Quit",
                       A_QUIT, 0));

    // Video (fullscreen and the window size are applied by the window loop: menu.mm)
    // Graphics preset (settings.c k_gpreset): sets rows of the Advanced page; "Custom"
    // (settings matching no preset) is shown, never picked
    Item gp = choice(P_VIDEO, "Graphics preset", "Potato: for weak PCs. Original: as on the console. High and Savage: further and sharper. RT: with ray tracing.",
                     [](const Item &) { return graphics_preset_count(rtr_started_with()) + 1; },
                     [](const Item &, int x) {
                         int k = rtr_started_with();
                         return tr(x < graphics_preset_count(k) ? g_gpreset_names[graphics_preset_id(x, k)] : auto_quality_row_name());
                     },
                     [](const Item &) {
                         int k = rtr_started_with(), p = graphics_preset_row(graphics_preset_current(), k);
                         return p < 0 ? graphics_preset_count(k) : p;
                     },
                     [](const Item &, int x) { graphics_preset_apply(graphics_preset_id(x, rtr_started_with())); }, GPRESET_ORIGINAL);
    // (in game only the presets of the kind the game started with: ray tracing is turned on or off on the start screen,
    //  and one of the other kind changed nothing until a later start, #1363)
    gp.value_off = [](const Item &, int x) { return x >= graphics_preset_count(rtr_started_with()); };
    gp.reset = [](const Item &) { graphics_preset_apply(rtr_started_with() ? GPRESET_CONSOLE_RT : GPRESET_ORIGINAL); };
    gp.desc_fn = [](const Item &it) {
        return tr(rtr_supported() ? "Potato: for weak PCs. Original: as on the console. High and Savage: further and sharper. RT: set on the start screen."
                                  : it.desc);
    };
    v.push_back(gp);
    v.push_back(button(P_VIDEO, "Automatic (benchmark)", "Runs the benchmark and sets the highest quality that holds 60 fps. Opens the Savage Wind menu, where you start it and can undo it.",
                       "Open", A_CHOOSE_QUALITY, 0));
    v.push_back(button(P_VIDEO, "Advanced options", "Draw distance, upscaler, anti-aliasing, shadows, bloom and more.", "Open", A_PAGE, P_VIDEO_ADV));
    v.push_back(toggle(P_VIDEO, "Transparent graphics menu",
                       "Keep the game visible behind the in-game menu while adjusting Video, Colour, and HDR settings.",
                       [](const Item &) { return (int)g_settings.transparent_gfx_menu; },
                       [](const Item &, int x) { g_settings.transparent_gfx_menu = x; }, 0));
    v.push_back(toggle(P_VIDEO, "Fullscreen", "Fills the screen. Also F11 or Alt+Enter.",
                       [](const Item &) { return (int)g_settings.fullscreen; },
                       [](const Item &, int x) { g_settings.fullscreen = x; menu_request_window_apply(); }, 0));
    // Fullscreen mode (settings.h FSMODE_*; runtime/window_size.c winsize_apply)
    v.push_back(choice(P_VIDEO, "Fullscreen mode", "Borderless never switches the display. Exclusive always does.",
                       [](const Item &) { return (int)FSMODE_COUNT; },
                       [](const Item &, int x) { return tr(k_fsmode[x]); },
                       [](const Item &) { return g_settings.fullscreen_mode; },
                       [](const Item &, int x) {
                           g_settings.fullscreen_mode = x;
                           if (g_settings.fullscreen) menu_request_window_apply();
                       }, FSMODE_AUTO));
    // Monitor: Automatic, then the displays connected (runtime/window_size.c; listed again at each opening)
    Item disp = choice(P_VIDEO, "Monitor", "The monitor the game is shown on. Automatic: where the window is.",
                       [](const Item &) {
                           WinDisplay ds[WINDISPLAY_MAX];
                           return windisplay_list(ds) + 1;
                       },
                       [](const Item &, int x) {
                           static char buf[4][96];
                           static int k;
                           char *b = buf[k++ & 3];
                           WinDisplay ds[WINDISPLAY_MAX];
                           int n = windisplay_list(ds);
                           if (x < 1 || x > n) return tr("Automatic");
                           snprintf(b, sizeof buf[0], "%d: %s", x, ds[x - 1].name);  // (short: the row is narrow)
                           return (const char *)b;
                       },
                       [](const Item &) { return windisplay_target(); },
                       [](const Item &, int x) {
                           windisplay_set(x);
                           menu_request_window_apply();
                       }, 0);
    disp.wrap = true;
    v.push_back(disp);
    // Window size: a button showing the size; A drops the sizes down as a list over it (menu.mm size_list_draw)
    Item ws = button(P_VIDEO, "Window size", "", nullptr, A_SIZE_LIST, 0);
    ws.label = [](const Item &, int) {
        static char buf[64];
        WinSize list[WINSIZE_MAX];
        int n = winsize_items(list), x = winsize_index(winsize_effective(g_settings.fullscreen));
        winsize_name(list[x < n ? x : 0], tr("native"), buf, sizeof buf);
        return (const char *)buf;
    };
    ws.desc_fn = [](const Item &) {
        static char buf[256];
        WinSize d = winsize_desktop();
        snprintf(buf, sizeof buf, tr("Window or fullscreen size. A: choose it from a list. Your display: %d x %d."), d.w,
                 d.h);
        return (const char *)buf;
    };
    ws.reset = [](const Item &) {  // (unset: 1280 x 720 in a window, the desktop in fullscreen)
        g_settings.window_w = g_settings.window_h = 0;
        menu_request_window_apply();
    };
    v.push_back(ws);
    v.push_back(toggle(P_VIDEO, "Fill wide screens", "Shows more of the world on screens that aren't 16:9 (wider or taller), instead of bars.",
                       [](const Item &) { return (int)g_settings.wide_view; },
                       [](const Item &, int x) { g_settings.wide_view = x; }, 1));
    v.push_back(toggle(P_VIDEO, "Cutscenes at 16:9", "Keeps in-engine cutscenes at 16:9 with bars instead of filling wider or taller screens.",
                       [](const Item &) { return (int)g_settings.cutscenes_16_9; },
                       [](const Item &, int x) { g_settings.cutscenes_16_9 = x; }, 0));
    v.push_back(choice(P_VIDEO, "Field of view", "How much the camera shows in play. Cutscenes keep their own.",
                       [](const Item &) { return N(k_fov); },
                       [](const Item &, int x) {
                           static std::string str;
                           str = pct(k_fov[x]);
                           return str.c_str();
                       },
                       [](const Item &) { return nearest(k_fov, N(k_fov), (float)g_settings.fov); },
                       [](const Item &, int x) { g_settings.fov = k_fov[x]; }, FOV_DEFAULT_INDEX));
    v.push_back(toggle(P_GAMEPLAY, "Start at Continue", "Goes past the title screen into your latest save by itself. Any button stops it. From the next start.",
                       [](const Item &) { return (int)g_settings.auto_continue; },
                       [](const Item &, int x) { g_settings.auto_continue = x; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Continue after Game Over", "When Link dies, takes Continue by itself. If he dies again within a minute, the menu stays.",
                       [](const Item &) { return (int)g_settings.game_over_continue; },
                       [](const Item &, int x) { g_settings.game_over_continue = x; }, 0));
    v.push_back(choice(P_GAMEPLAY, "Minimum loading screen time", "Keeps each loading screen up at least this long, to read its tip. The game waits behind it, in silence.",
                       [](const Item &) { return N(k_loading_time); },
                       [](const Item &, int x) {
                           static char str[16];
                           if (!k_loading_time[x]) return tr("Off");
                           snprintf(str, sizeof str, tr("%d s"), (int)k_loading_time[x]);
                           return (const char *)str;
                       },
                       [](const Item &) { return nearest(k_loading_time, N(k_loading_time), (float)g_settings.loading_time); },
                       [](const Item &, int x) { g_settings.loading_time = (int)k_loading_time[x]; }, 0));
    v.push_back(choice(P_GAMEPLAY, "Dialogue text speed",
                       "How fast dialogue text appears during conversations.",
                       [](const Item &) { return N(k_text_speed); },
                       [](const Item &, int x) { return tr(k_text_speed[x]); },
                       [](const Item &) { return g_settings.text_speed; },
                       [](const Item &, int x) { g_settings.text_speed = x; }, TEXT_SPEED_NORMAL));
    v.push_back(toggle(P_GAMEPLAY, "HUD at edges", "On windows taller than 16:9 with Fill wide screens, anchors the top and bottom HUD to the window edges.",
                       [](const Item &) { return (int)g_settings.hud_edges; },
                       [](const Item &, int x) { g_settings.hud_edges = x; }, 0));
    v.push_back(choice(P_GAMEPLAY, "HUD size", "How big the hearts, stamina, minimap and the rest of the HUD are. Each part stays in its corner.",
                       [](const Item &) { return N(k_hud_size); },
                       [](const Item &, int x) {
                           static std::string str;
                           str = k_hud_size[x] == 0 ? tr("Off") : pct(k_hud_size[x]);
                           return str.c_str();
                       },
                       [](const Item &) { return nearest(k_hud_size, N(k_hud_size), (float)g_settings.hud_size); },
                       [](const Item &, int x) { g_settings.hud_size = k_hud_size[x]; }, HUD_SIZE_DEFAULT_INDEX));
    v.push_back(toggle(P_GAMEPLAY, "Dynamic HUD", "Hides the HUD while exploring and shows it for 5 seconds when Link takes damage.",
                       [](const Item &) { return (int)g_settings.dynamic_hud; },
                       [](const Item &, int x) { g_settings.dynamic_hud = x; }, 0));
    v.push_back(button(P_GAMEPLAY, "Hide HUD elements", "Hide individual parts of the HUD such as hearts, stamina, abilities, sensors, minimap or enemy health bars.", "Open", A_PAGE, P_HUD));
    v.push_back(toggle(P_HUD, "Hide hearts", "Hides the heart containers on the HUD.",
                       [](const Item &) { return (int)g_settings.hud_hide_hearts; },
                       [](const Item &, int x) { g_settings.hud_hide_hearts = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide stamina wheel", "Hides the stamina wheel.",
                       [](const Item &) { return (int)g_settings.hud_hide_stamina; },
                       [](const Item &, int x) { g_settings.hud_hide_stamina = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide champion abilities", "Hides the champion ability icons under the hearts.",
                       [](const Item &) { return (int)g_settings.hud_hide_abilities; },
                       [](const Item &, int x) { g_settings.hud_hide_abilities = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide minimap", "Hides the minimap during play while keeping the full map.",
                       [](const Item &) { return (int)g_settings.hud_hide_minimap; },
                       [](const Item &, int x) { g_settings.hud_hide_minimap = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide sensors & weather", "Hides the Sheikah Sensor, sound meter, temperature gauge, weather and clock.",
                       [](const Item &) { return (int)g_settings.hud_hide_sensors; },
                       [](const Item &, int x) { g_settings.hud_hide_sensors = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide enemy health bars", "Hides enemy health bars.",
                       [](const Item &) { return (int)g_settings.hud_hide_enemy_bars; },
                       [](const Item &, int x) { g_settings.hud_hide_enemy_bars = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide enemy awareness", "Hides the enemy alert indicators (? and !) above enemies.",
                       [](const Item &) { return (int)g_settings.hud_hide_awareness; },
                       [](const Item &, int x) { g_settings.hud_hide_awareness = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide action prompts", "Hides the on-screen button prompts during play.",
                       [](const Item &) { return (int)g_settings.hud_hide_prompts; },
                       [](const Item &, int x) { g_settings.hud_hide_prompts = x; }, 0));
    v.push_back(toggle(P_HUD, "Hide Master Mode emblem", "Hides the triforce emblem Master Mode shows on the HUD.",
                       [](const Item &) { return (int)g_settings.hud_hide_master_mode; },
                       [](const Item &, int x) { g_settings.hud_hide_master_mode = x; }, 0));
    v.push_back(choice(P_GAMEPLAY, "Menu cursor speed", "How fast the cursor and transitions move in menus, inventory, and the map.",
                       [](const Item &) { return N(k_menu_speed); },
                       [](const Item &, int x) {
                           static std::string str;
                           str = pct(k_menu_speed[x]);
                           return str.c_str();
                       },
                       [](const Item &) { return nearest(k_menu_speed, N(k_menu_speed), (float)g_settings.menu_speed); },
                       [](const Item &, int x) { g_settings.menu_speed = k_menu_speed[x]; }, MENU_SPEED_DEFAULT_INDEX));
    Item fps = choice(P_VIDEO, "Frame rate", "",
                      [](const Item &) { return fps_count() + (settings_handheld() ? 0 : 1); }, fps_label,
                      [](const Item &) {
                          if (g_settings.fps_display) return fps_count();
                          for (int i = 0; i < fps_count(); i++)
                              if (fps_at(i) == g_settings.fps_limit) return i;
                          return fps_default_index();
                      },
                      [](const Item &, int x) {
                          g_settings.fps_display = x == fps_count();
                          if (g_settings.fps_display) settings_fps_for_display(winsize_refresh_rate());
                          else g_settings.fps_limit = fps_at(x);
                      },
                      fps_default_index());
    fps.desc_fn = [](const Item &) {  // (one line)
        static char buf[256];
        int hz = (int)lroundf(winsize_refresh_rate());
        if (hz > 0) snprintf(buf, sizeof buf, tr("Game speed stays the same at every rate. Your display: %d Hz."), hz);
        else snprintf(buf, sizeof buf, "%s", tr("Game speed stays the same at every rate."));
        return (const char *)buf;
    };
    v.push_back(fps);
    // VSync (settings.h VSYNC_*; the present mode: runtime/nvn/vulkan/device.c), next to the frame rate it caps. (One
    // line for all its values: the game reads a row's description when the cursor comes to it, not when it changes.)
    v.push_back(choice(P_VIDEO, "VSync", "On suits G-SYNC and FreeSync. Fast: no tearing and no waiting.",
                       [](const Item &) { return (int)VSYNC_COUNT; },
                       [](const Item &, int x) { return tr(k_vsync[x]); },
                       [](const Item &) { return g_settings.vsync; },
                       [](const Item &, int x) { g_settings.vsync = x; }, VSYNC_DEFAULT));
    // HDR options (Advanced options > HDR options; settings.h HDR_*: runtime/nvn/vulkan/device.c hdr_wanted): the HDR
    // switch itself and everything it sets, on a page of their own
    v.push_back(choice(P_HDR, "HDR",
                       "Automatic: HDR while your display is in HDR; the scene keeps detail brighter than white. On: "
                       "always HDR. Off: always standard (SDR). HDR setting changes apply immediately; switching HDR "
                       "itself takes effect after a restart.",
                       [](const Item &) { return (int)HDR_COUNT; },
                       [](const Item &, int x) {
                           static char buf[HDR_COUNT][48];
                           if (x == g_settings.hdr) {
                               snprintf(buf[x], sizeof buf[x], "%s  (%s)", tr(k_hdr[x]), vk_hdr_output_name());
                               return (const char *)buf[x];
                           }
                           return tr(k_hdr[x]);
                       },
                       [](const Item &) { return g_settings.hdr; },
                       [](const Item &, int x) { g_settings.hdr = x; }, HDR_AUTO));
    v.back().desc_fn = [](const Item &it) {
        static char buf[640];
        char output[64];
        snprintf(output, sizeof output, tr("Output: %s."), vk_hdr_output_name());
        snprintf(buf, sizeof buf, "%s %s", tr(it.desc), output);
        return (const char *)buf;
    };
    size_t hdr_first = v.size();  // (the HDR settings below: greyed while HDR is Off, like Upscaler mode)
    std::vector<size_t> psy_rows;  // (the rows only the RenoDX PsychoV tone mapper uses)
    v.push_back(choice(P_HDR, "HDR tone mapper",
                       "RenoDX: keeps colour and detail in very bright areas instead of letting them clip to white. "
                       "Vanilla: the game's original tonemap, where anything above white is clipped.",
                       [](const Item &) { return 2; },
                       [](const Item &, int x) { return x ? tr("RenoDX (PsychoV)") : tr("Vanilla"); },
                       [](const Item &) { return g_settings.hdr_tonemapper == 0 ? 0 : 1; },
                       [](const Item &, int x) { g_settings.hdr_tonemapper = x ? 1 : 0; }, 1));
    static std::string hdr_peak_desc;
    hdr_peak_desc = "The brightest your display can show. The scene, flashes, particles, HUD and menus are capped "
                    "to it. ";
    hdr_peak_desc += vk_hdr_icc_description();
    hdr_peak_desc += " Moves in 10-nit steps.";
    v.push_back(choice(P_HDR, "HDR peak brightness", hdr_peak_desc.c_str(),
                       [](const Item &) { return 993; },  // 80..10000, step 10
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d nits", 80 + x * 10);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_peak_nits;
                           if (v < 80) v = 1000;
                           if (v > 10000) v = 10000;
                           return (v - 80) / 10;
                       },
                       [](const Item &, int x) { g_settings.hdr_peak_nits = 80 + x * 10; hdr_look_init_peak(); }, 92));
    v.push_back(choice(P_HDR, "HDR game brightness",
                       "How bright the 3D scene's normal white is. 203 nits is the standard HDR white; higher makes "
                       "the scene brighter against the HUD, up to the peak.",
                       [](const Item &) { return 921; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d nits", x + 80);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_game_nits;
                           return (v >= 80 ? v : 203) - 80;
                       },
                       [](const Item &, int x) { g_settings.hdr_game_nits = x + 80; }, 123));
    v.push_back(choice(P_HDR, "HDR UI brightness",
                       "How bright the HUD and this menu's white is. 203 nits is the standard HDR white; capped by the peak.",
                       [](const Item &) { return 921; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d nits", x + 80);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_ui_nits;
                           if (v < 80) v = g_settings.hdr_game_nits >= 80 ? g_settings.hdr_game_nits : 203;
                           return v - 80;
                       },
                       [](const Item &, int x) { g_settings.hdr_ui_nits = x + 80; }, 123));
    v.push_back(choice(P_HDR, "HDR exposure",
                       "Overall brightness of the 3D scene. 100% is the game's own brightness.",
                       [](const Item &) { return 31; },  // 50..200, step 5
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", 50 + x * 5);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_exposure;
                           if (v < 50) v = 100;
                           if (v > 200) v = 200;
                           return (v - 50) / 5;
                       },
                       [](const Item &, int x) { g_settings.hdr_exposure = 50 + x * 5; }, 10));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR highlights",
                       "How much bright areas stand out. 50% is neutral; higher brightens highlights, lower tones "
                       "them down.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.hdr_highlights >= 0 && g_settings.hdr_highlights <= 100 ? g_settings.hdr_highlights : 50; },
                       [](const Item &, int x) { g_settings.hdr_highlights = x; }, 50));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR shadows",
                       "How much dark areas stand out. 50% is neutral; higher lifts shadows (more detail), lower "
                       "deepens them.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.hdr_shadows >= 0 && g_settings.hdr_shadows <= 100 ? g_settings.hdr_shadows : 50; },
                       [](const Item &, int x) { g_settings.hdr_shadows = x; }, 50));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR contrast",
                       "Contrast around the middle brightness. 50% is neutral; higher is punchier, lower is flatter.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.hdr_contrast >= 0 && g_settings.hdr_contrast <= 100 ? g_settings.hdr_contrast : 50; },
                       [](const Item &, int x) { g_settings.hdr_contrast = x; }, 50));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR saturation",
                       "Colour strength. 50% is neutral; 0% is black and white, 100% is twice as colourful.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.hdr_saturation >= 0 && g_settings.hdr_saturation <= 100 ? g_settings.hdr_saturation : 50; },
                       [](const Item &, int x) { g_settings.hdr_saturation = x; }, 50));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR highlight saturation",
                       "How much colour very bright areas keep. Below 50% fades them toward white, above 50% keeps "
                       "more colour; 50% is neutral.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.hdr_highlight_saturation >= 0 && g_settings.hdr_highlight_saturation <= 100 ? g_settings.hdr_highlight_saturation : 50; },
                       [](const Item &, int x) { g_settings.hdr_highlight_saturation = x; }, 50));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR flare",
                       "Compensates for glare in very bright scenes. 0% is off.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.hdr_flare >= 0 && g_settings.hdr_flare <= 100 ? g_settings.hdr_flare : 0; },
                       [](const Item &, int x) { g_settings.hdr_flare = x; }, 0));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR gamma correction",
                       "Fits the highlight fade to the display gamma. None: normal HDR output (default). 2.2: "
                       "standard PC gamma. BT.1886: the 2.4 gamma used by many TVs. It changes how highlights fade "
                       "near the top, not the peak brightness.",
                       [](const Item &) { return 3; },
                       [](const Item &, int x) {
                           static const char *const names[] = {"None", "2.2", "BT.1886"};
                           return tr(names[x]);
                       },
                       [](const Item &) { return g_settings.hdr_gamma >= 0 && g_settings.hdr_gamma <= 2 ? g_settings.hdr_gamma : 0; },
                       [](const Item &, int x) { g_settings.hdr_gamma = x; }, 0));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR highlight hue correction",
                       "How much very bright colours (fire, sparks, magic) fade toward the game's original "
                       "yellow-white instead of staying deep red. 0% keeps them fully saturated; 70% is the "
                       "recommended default.",
                       [](const Item &) { return 21; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x * 5);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_hue;
                           return (v >= 0 && v <= 100 ? v : 70) / 5;
                       },
                       [](const Item &, int x) { g_settings.hdr_hue = x * 5; }, 14));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR highlight blowout",
                       "How much very bright colours fade to white, as they do in the game's original picture. 65% "
                       "is the recommended default; higher fades more, lower keeps more colour.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_blowout;
                           return v >= 0 && v <= 100 ? v : 65;
                       },
                       [](const Item &, int x) { g_settings.hdr_blowout = x; }, 65));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR SDR blend",
                       "How early bright tones leave the game's original brightness curve and start extending "
                       "toward the HDR peak. 18% is the recommended default; higher keeps the original look longer, "
                       "lower adds more HDR range.",
                       [](const Item &) { return 61; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_sdr_blend;
                           return v >= 0 && v <= 60 ? v : 18;
                       },
                       [](const Item &, int x) { g_settings.hdr_sdr_blend = x; }, 18));
    psy_rows.push_back(v.size() - 1);
    v.push_back(choice(P_HDR, "HDR vanilla saturation",
                       "How much of the game's original colour saturation is applied. 100% is the game's own look.",
                       [](const Item &) { return 101; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_vanilla_saturation;
                           return v >= 0 && v <= 100 ? v : 100;
                       },
                       [](const Item &, int x) { g_settings.hdr_vanilla_saturation = x; }, 100));
    v.push_back(choice(P_HDR, "HDR bloom strength",
                       "How much glow around bright objects is kept. 100% is the game's own bloom; above it, stronger; 0% removes it.",
                       [](const Item &) { return 201; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%d %%", x);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int v = g_settings.hdr_bloom;
                           return v >= 0 && v <= 200 ? v : 100;
                       },
                       [](const Item &, int x) { g_settings.hdr_bloom = x; }, 100));
    v.push_back(choice(P_HDR, "HDR gamut clamp",
                       "The colour range the final picture is fitted into. BT.709 is the game's original TV range "
                       "(default); BT.2020 is the wider HDR range, which can keep more vivid colours.",
                       [](const Item &) { return 2; },
                       [](const Item &, int x) { return x ? "BT.2020" : "BT.709"; },
                       [](const Item &) { return g_settings.hdr_clamp == 1 ? 1 : 0; },
                       [](const Item &, int x) { g_settings.hdr_clamp = x ? 1 : 0; }, 0));
    psy_rows.push_back(v.size() - 1);
    size_t preset_row = v.size();
    v.push_back(choice(P_HDR, "HDR preset",
                       "Preset Off returns to a plain HDR picture: the game's original tonemap, standard 203-nit "
                       "brightness and neutral colour settings. Preset 1-3 store your own full HDR setup, including "
                       "every setting and brightness. Save writes the current settings into the last selected preset. "
                       "Changes apply immediately.",
                       [](const Item &) { return 5; },
                       [](const Item &, int x) {
                           static const char *const names[] = {"Preset Off", "Preset 1", "Preset 2", "Preset 3", "Custom"};
                           return tr(names[x]);
                       },
                       [](const Item &) { return hdr_look_current(); },
                       [](const Item &, int x) { hdr_look_apply(x); }, 1));
    v.push_back(button(P_HDR, "Save HDR preset",
                       "Save the current HDR settings into the last selected preset (Preset 1 if none is selected).",
                       "Save", A_SAVE_HDR_LOOK, 0));
    v.back().value_off = [](const Item &, int) { return g_settings.hdr == HDR_OFF; };
    for (size_t i = hdr_first; i < v.size(); i++)  // (the HDR settings: greyed and not stored while HDR is Off)
        v[i].value_off = [](const Item &, int) { return g_settings.hdr == HDR_OFF; };
    for (size_t i : psy_rows)  // (the RenoDX-only rows: also greyed when the tone mapper is Vanilla)
        v[i].value_off = [](const Item &, int) { return g_settings.hdr == HDR_OFF || g_settings.hdr_tonemapper == 0; };
    v[preset_row].value_off = [](const Item &, int x) {  // (Custom is only shown; HDR Off greys all of them)
        return g_settings.hdr == HDR_OFF || x == 4;
    };

    v.push_back(choice(P_VIDEO, "Performance overlay", "Frame rate and system load in a corner. Also F10.",
                       [](const Item &) { return N(k_perf); }, [](const Item &, int x) { return tr(k_perf[x]); },
                       [](const Item &) { return g_settings.perf_overlay; },
                       [](const Item &, int x) { g_settings.perf_overlay = x; }, PERF_OFF));
    // Advanced options: what the graphics presets set (settings.c k_gpreset), and the rest of the image quality.
    // Draw distance (runtime/draw_distance.c): applied while playing, from the next placed actor the game looks at
    v.push_back(choice(P_VIDEO_ADV, "Draw distance", "How far out grass, trees, rocks, buildings and enemies appear. Higher costs more CPU and GPU time. Potato: nearer than on the console, for weak PCs. Savage: rocks, buildings and creatures from further away than High, distant landmarks from twice as far as on the console, and objects fade in instead of popping up. It costs a little more GPU time; for a stronger PC.",
                       [](const Item &) { return (int)DRAWDIST_COUNT; },
                       [](const Item &, int x) { return tr(k_drawdist[k_drawdist_order[x]]); },
                       [](const Item &) {
                           for (int i = 0; i < DRAWDIST_COUNT; i++)
                               if (k_drawdist_order[i] == g_settings.draw_distance) return i;
                           return 1;
                       },
                       [](const Item &, int x) { g_settings.draw_distance = k_drawdist_order[x]; }, 1));
    v.push_back(choice(P_VIDEO_ADV, "Anti-aliasing", "Smooths jagged edges. Best at a lower resolution.",
                       [](const Item &) { return N(k_aa); }, [](const Item &, int x) { return tr(k_aa[x]); },
#ifdef SW_METAL
                       [](const Item &) { return g_settings.antialias; },
                       [](const Item &, int x) { g_settings.antialias = x; }, AA_OFF));
#else
                       [](const Item &) { return settings_aa_row(); },
                       [](const Item &, int x) { settings_aa_row_set(x); }, AA_ROW_FXAA));
    // Under an upscaler that smooths edges itself (rt_temporal_upscaler) the row has one value, that upscaler, greyed; the
    // choice made before stays stored and comes back without it.
    v.back().count = [](const Item &) { return rt_temporal_upscaler() ? 1 : N(k_aa); };
    v.back().label = [](const Item &, int x) {
        const char *u = rt_temporal_upscaler_name();
        return tr(u ? u : k_aa[x]);
    };
    v.back().get = [](const Item &) { return rt_temporal_upscaler() ? 0 : settings_aa_row(); };
    v.back().set = [](const Item &, int x) {
        if (!rt_temporal_upscaler()) settings_aa_row_set(x);
    };
    v.back().value_off = [](const Item &, int) { return rt_temporal_upscaler(); };
    v.back().reset = [](const Item &) { settings_aa_row_set(AA_ROW_FXAA); };  // (also under the upscaler)
    v.back().desc_fn = [](const Item &) {  // (one line)
        return rt_temporal_upscaler() ? tr("The upscaler already smooths edges, so this is off.")
                                : tr("Smooths jagged edges. Best at a lower resolution.");
    };
#endif
    v.push_back(choice(P_VIDEO_ADV, "Upscaler", "Off: full resolution. AMD FSR 1: renders smaller, then upscales.",
                       [](const Item &) { return N(k_ups_value); }, ups_label,
                       [](const Item &) {
                           for (int i = 0; i < N(k_ups_value); i++)
                               if (k_ups_value[i] == g_settings.upscaler) return i;
                           return 0;
                       },
                       [](const Item &, int x) {
                           g_settings.upscaler = k_ups_value[x];
                           render_scale_fit();  // (FSR 3 / 4, XeSS, DLSS: up to 100%)
                       },
                       UPS_DEFAULT));
    v.back().value_off = [](const Item &, int x) { return !upscaler_available(k_ups_value[x]); };
    v.back().desc_fn = [](const Item &) {  // (one line)
        return g_settings.upscaler == UPSCALE_FSR4 ? tr("AMD FSR 4: renders smaller, then rebuilds detail with machine learning.")
             : g_settings.upscaler == UPSCALE_FSR3 ? tr("AMD FSR 3: renders smaller, then rebuilds detail from past frames.")
             : g_settings.upscaler == UPSCALE_XESS ? tr("Intel XeSS: renders smaller, then rebuilds detail with machine learning.")
                                                   : tr("Off: full resolution. AMD FSR 1: renders smaller, then upscales.");
    };
    // With Upscaler Off no mode applies: the row has the one value Off, greyed, so its arrows go nowhere (rt_opt_read
    // gives the row its range at each redraw, and a change of the Upscaler row redraws the page); the mode chosen
    // before stays stored and comes back with an upscaler.
    Item mode = choice(P_VIDEO_ADV, "Upscaler mode", "",
                       [](const Item &) {
                           return upscaler_modes_on() ? upscale_mode_count() - upscale_mode_base() : 1;
                       },
                       [](const Item &, int x) {
                           static char buf[8][96];
                           if (!upscaler_modes_on()) return tr("Off");
                           const char *name = upscale_mode_name(k_modes_order[x + upscale_mode_base()]);
                           if (!upscale_modes_available()) return soon(name);
                           int rw, rh, bw, bh;
                           if (x < 0 || x >= 8 || !upscale_mode_pixels(k_modes_order[x + upscale_mode_base()],
                                                                      &rw, &rh, &bw, &bh))
                               return tr(name);
                           if (rw == bw && rh == bh)
                               snprintf(buf[x], sizeof buf[x], "%s  (%d x %d)", tr(name), rw, rh);
                           else
                               snprintf(buf[x], sizeof buf[x], "%s  (%d x %d / %d x %d)", tr(name), rw, rh, bw, bh);
                           return (const char *)buf[x];
                       },
                       [](const Item &) {
                           if (!upscaler_modes_on()) return 0;
                           int base = upscale_mode_base(), end = upscale_mode_count();
                           int q = (g_settings.upscale_quality == UPQ_NATIVE && base)
                                       ? (int)UPQ_QUALITY
                                       : g_settings.upscale_quality;
                           for (int i = base; i < end; i++)
                               if (k_modes_order[i] == q) return i - base;
                           return 0;
                       },
                       [](const Item &, int x) {
                           if (upscaler_modes_on())
                               g_settings.upscale_quality = k_modes_order[x + upscale_mode_base()], render_scale_fit();
                       },
                       2);
    mode.value_off = [](const Item &, int x) {
        if (!upscaler_modes_on()) return true;
        return !upscale_mode_offered(k_modes_order[x + upscale_mode_base()]);
    };
    mode.reset = [](const Item &) { g_settings.upscale_quality = UPQ_QUALITY; };  // (also while Off)
    mode.desc_fn = [](const Item &) {
        // (one line: the game's description pane is one English line wide)
        static char line[160];
        int rw, rh, bw, bh;
        if (!upscaler_modes_on()) return tr("Only with an upscaler: choose one above first.");
        if (!upscale_mode_pixels(g_settings.upscale_quality, &rw, &rh, &bw, &bh))
            return tr("Ultra Quality is the sharpest, Ultra Performance the fastest.");
        snprintf(line, sizeof line, tr("Renders at %d x %d of the %d x %d window."), rw, rh, bw, bh);
        return (const char *)line;
    };
    v.push_back(mode);
    // supersampling (nvn/output_scale.c): applies at once
    v.push_back(choice(P_VIDEO_ADV, "Render scale", "Below 100%: faster, blurrier. Above 100%: renders bigger, then shrinks to the window. Smoothest edges.",
                       [](const Item &) { return (int)RSCALE_COUNT; },
                       [](const Item &, int x) {
                           static const char *const r[] = {"50%", "75%", "100%", "125%", "150%", "200%"};
                           return r[x];
                       },
                       [](const Item &) {
                           render_scale_fit();  // (a value stored before shows as the 100% it runs at)
                           return g_settings.render_scale;
                       },
                       [](const Item &, int x) { g_settings.render_scale = x, render_scale_chosen(); }, RSCALE_100));
    // (FSR 3 / 4, XeSS, DLSS: up to 100%, in Native and DLAA 100%)
    v.back().value_off = [](const Item &, int x) { return !render_scale_offered(x); };
    v.back().desc_fn = [](const Item &) {  // (one line)
        return !rt_temporal_upscaler() ? tr("Below 100%: faster, blurrier. Above 100%: renders bigger, then shrinks to the window. Smoothest edges.")
             : upscale_quality_now() == UPQ_NATIVE ? tr("Always 100% in Native and DLAA modes.")
                                                   : tr("Up to 100% while FSR 3, FSR 4, XeSS or DLSS is on.");
    };
#ifndef SW_METAL
    // the game's own FXAA (vulkan/exec.c fxaa_patch)
    // the wet lighting passes' sun glare (maxwell/translate.c maxwell_wet_lighting): their translations, made at the start
    v.push_back(toggle(P_VIDEO_ADV, "Wet grass fix", "Tames the white glare on grass and roofs in rain with the sun out. From the next start.",
                       [](const Item &) { return (int)g_settings.wet_fix; },
                       [](const Item &, int x) { g_settings.wet_fix = x; }, 0));
    // the night sky's stars (maxwell/translate.c maxwell_stars): their translations, made at the start
    v.push_back(choice(P_VIDEO_ADV, "Stars", "How bright the night sky's stars are. Original: as the game draws them. From the next start.",
                       [](const Item &) { return (int)STARS_COUNT; },
                       [](const Item &, int x) {
                           static const char *const stars[STARS_COUNT] = {"Original", "Bright", "Brighter", "Brightest"};
                           return tr(stars[x >= 0 && x < STARS_COUNT ? x : 0]);
                       },
                       [](const Item &) { return g_settings.stars >= 0 && g_settings.stars < STARS_COUNT ? g_settings.stars : 0; },
                       [](const Item &, int x) { g_settings.stars = x; }, STARS_BRIGHTEST));
    {   // Ray tracing (vulkan/raytrace.c): the switch and the effects from the next start (the game's passes' translations
        // are made then, and the resolution with them), the samples and the distance at once. Greyed where the graphics card can't, and under the switch.
        size_t first = v.size();
        v.push_back(toggle(P_VIDEO_ADV, "Ray tracing", "Traces rays for the effects below. Needs a graphics card with ray tracing; heavy. From the next start.",
                           [](const Item &) { return (int)g_settings.rt; }, [](const Item &, int x) { g_settings.rt = x; }, 0));
        v.push_back(toggle(P_VIDEO_ADV, "Ray-traced shadows", "The sun's shadows traced: sharp where things touch, soft further away. From the next start.",
                           [](const Item &) { return (int)g_settings.rt_shadows; }, [](const Item &, int x) { g_settings.rt_shadows = x; }, 1));
        v.push_back(toggle(P_VIDEO_ADV, "Ray-traced reflections", "Water reflects the world around it, and Link. From the next start.",
                           [](const Item &) { return (int)g_settings.rt_reflections; }, [](const Item &, int x) { g_settings.rt_reflections = x; }, 1));
        v.push_back(toggle(P_VIDEO_ADV, "Reflections on opaque surfaces", "Shiny materials the game gives no reflection, such as metal gear, reflect what is around them. Turning it on: from the next start.",
                           [](const Item &) { return (int)g_settings.rt_opaque; }, [](const Item &, int x) { g_settings.rt_opaque = x; }, 1));
        v.push_back(toggle(P_VIDEO_ADV, "Ray-traced indirect light", "Light bounces off nearby surfaces: sunlit walls and ground tint and brighten the shade around them. Turning it on: from the next start.",
                           [](const Item &) { return (int)g_settings.rt_indirect; }, [](const Item &, int x) { g_settings.rt_indirect = x; }, 1));
        v.push_back(toggle(P_VIDEO_ADV, "Ray-traced lamp and torch shadows", "Lamps, torches and fires cast shadows: their light no longer passes through walls, characters and objects. From the next start.",
                           [](const Item &) { return (int)g_settings.rt_local; }, [](const Item &, int x) { g_settings.rt_local = x; }, 1));
        v.push_back(toggle(P_VIDEO_ADV, "Ray-traced ambient occlusion", "Corners, gaps and the ground under characters and objects get darker, from traced rays. Turning it on: from the next start.",
                           [](const Item &) { return (int)g_settings.rt_ao; }, [](const Item &, int x) { g_settings.rt_ao = x; }, 1));
        v.push_back(toggle(P_VIDEO_ADV, "Off-screen reflections", "Also reflects what the camera saw before and no longer shows. About 170 MB of video memory. Turning it on: from the next start.",
                           [](const Item &) { return (int)g_settings.rt_offscreen; }, [](const Item &, int x) { g_settings.rt_offscreen = x; }, 1));
        v.push_back(choice(P_VIDEO_ADV, "Ray tracing samples", "Rays per pixel for the traced shadows and reflections. More: smoother, slower.",
                           [](const Item &) { return 4; },
                           [](const Item &, int x) {
                               static const char *const n[4] = {"1", "2", "4", "8"};
                               return n[x >= 0 && x < 4 ? x : 0];
                           },
                           [](const Item &) { return g_settings.rt_samples >= 0 && g_settings.rt_samples < 4 ? g_settings.rt_samples : 0; },
                           [](const Item &, int x) { g_settings.rt_samples = x; }, 0));
        v.push_back(choice(P_VIDEO_ADV, "Ray tracing resolution", "The size the reflections are traced at. Full size: sharper, with four times the rays. From the next start.",
                           [](const Item &) { return 2; },
                           [](const Item &, int x) {
                               static const char *const n[2] = {"Half size", "Full size"};
                               return tr(n[x == 1 ? 1 : 0]);
                           },
                           [](const Item &) { return g_settings.rt_resolution == 1 ? 1 : 0; },
                           [](const Item &, int x) { g_settings.rt_resolution = x == 1; }, 0));
        v.push_back(choice(P_VIDEO_ADV, "Ray tracing distance", "How far from the camera the effects are traced. Beyond it, the game's own shadows and reflections. Nearer: faster.",
                           [](const Item &) { return 3; },
                           [](const Item &, int x) {
                               static const char *const n[3] = {"Near", "Medium", "Far"};
                               return tr(n[x >= 0 && x < 3 ? x : 2]);
                           },
                           [](const Item &) { return g_settings.rt_distance >= 0 && g_settings.rt_distance < 3 ? g_settings.rt_distance : 2; },
                           [](const Item &, int x) { g_settings.rt_distance = x; }, 2));
        // In game every row is greyed: the game runs with ray tracing as it started, and what a row would change (the
        // switch, an effect from the next start) only took effect at a later start, when nobody linked it to the slower
        // frame rate any more (#1363). They are changed on the Savage Wind start screen (Quit game > Start screen).
        for (size_t i = first; i < v.size(); i++) {
            v[i].value_off = [](const Item &, int) { return true; };
            v[i].reset = [](const Item &) {};  // (nor "reset to defaults")
            v[i].desc_fn = [](const Item &) {
                return tr(rtr_supported() ? "Ray tracing is changed on the Savage Wind start screen, with the game closed."
                                          : "Your graphics card doesn't support ray tracing.");
            };
        }
    }
    // Anisotropic filtering and sharpening (Vulkan: vulkan/textures.c sampler_aniso, vulkan/exec.c scene_post)
    v.push_back(choice(P_VIDEO_ADV, "Anisotropic filtering", "Sharper ground and paths at a distance. Off: as on the console.",
                       [](const Item &) { return N(k_aniso); },
                       [](const Item &, int x) { return x ? k_aniso[x] : tr("Off"); },
                       [](const Item &) { return g_settings.anisotropy; },
                       [](const Item &, int x) { g_settings.anisotropy = x; }, 1));
    v.push_back(choice(P_VIDEO_ADV, "Texture sharpness", "Sharpens textures by biasing mipmap levels. Sharp (-0.5), Sharper (-1.0), Ultra (-1.5).",
                       [](const Item &) { return N(k_tex_lod); },
                       [](const Item &, int x) { return tr(k_tex_lod[x]); },
                       [](const Item &) { return g_settings.tex_lod_bias; },
                       [](const Item &, int x) { g_settings.tex_lod_bias = x; }, 0));
    v.push_back(choice(P_VIDEO_ADV, "Sharpening (AMD CAS)", "Sharpens the 3D image, not the HUD. Most useful with FSR 1.",
                       [](const Item &) { return 11; },
                       [](const Item &, int x) {
                           static std::string s;
                           s = x ? pct(x * 10) : std::string(tr("Off"));
                           return s.c_str();
                       },
                       [](const Item &) { return g_settings.sharpening; },
                       [](const Item &, int x) { g_settings.sharpening = x; }, 0));
    // Frame generation: AMD FSR 3 (vulkan/framegen.cpp) or NVIDIA DLSS (vulkan/dlss.c, greyed where it can't run)
    v.push_back(choice(P_VIDEO_ADV, "Frame generation", "Twice the frames on screen. Adds a little delay.",
                       [](const Item &) { return (int)FG_COUNT; },
                       [](const Item &, int x) {
                           static const char *const k_fg[FG_COUNT] = {"Off", "AMD FSR 3", "NVIDIA DLSS"};
                           return tr(k_fg[x]);
                       },
                       [](const Item &) { return g_settings.frame_gen; },
                       [](const Item &, int x) { g_settings.frame_gen = x; }, FG_OFF));
    v.back().value_off = [](const Item &, int x) { return !frame_gen_available(x); };
    v.back().desc_fn = [](const Item &) {
        if (dynamic_fg_no_gain())
            return tr("No net gain here: the upscaler's Dynamic mode would switch this off.");
        if (dynamic_fg_disabled())
            return tr("The upscaler's Dynamic mode switched this off: no net gain.");
        return tr("Twice the frames on screen. Adds a little delay.");
    };
    // DLSS's multi frame generation (3x, 4x where the GPU makes that many)
    v.push_back(choice(P_VIDEO_ADV, "Frame generation multiplier", "NVIDIA DLSS: frames on screen for each drawn.",
                       [](const Item &) { return FG_MULT_MAX - FG_MULT_MIN + 1; },
                       [](const Item &, int x) {
                           static const char *const k_mult[] = {"2x", "3x", "4x"};
                           return tr(k_mult[x]);
                       },
                       [](const Item &) {
                           return (g_settings.frame_gen_mult >= FG_MULT_MIN ? g_settings.frame_gen_mult : FG_MULT_MIN) -
                                  FG_MULT_MIN;
                       },
                       [](const Item &, int x) { g_settings.frame_gen_mult = FG_MULT_MIN + x; }, 0));
    v.back().value_off = [](const Item &, int x) {
        return g_settings.frame_gen != FG_DLSS ? x != 0 : !frame_gen_mult_available(FG_DLSS, FG_MULT_MIN + x);
    };
    static constexpr int k_fg_base_fps[] = FG_BASE_FPS_CHOICES;
    v.push_back(choice(P_VIDEO_ADV, "Frame generation base FPS",
                       "Caps the game's internal frame rate while Frame generation is on (e.g. 60 internal FPS "
                       "generated up to 120), saving power and avoiding high-FPS physics quirks. Automatic scales down "
                       "from the target frame rate.",
                       [](const Item &) { return (int)(sizeof k_fg_base_fps / sizeof *k_fg_base_fps); },
                       [](const Item &, int x) {
                           if (!k_fg_base_fps[x]) return tr("Automatic");
                           static char buf[32];
                           snprintf(buf, sizeof buf, tr("%d FPS"), k_fg_base_fps[x]);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           for (int i = 0; i < (int)(sizeof k_fg_base_fps / sizeof *k_fg_base_fps); i++)
                               if (k_fg_base_fps[i] == g_settings.fg_base_fps) return i;
                           return 0;
                       },
                       [](const Item &, int x) { g_settings.fg_base_fps = k_fg_base_fps[x]; }, 0));
    v.back().value_off = [](const Item &, int x) { return g_settings.frame_gen == FG_OFF && x != 0; };
    // NVIDIA Reflex (vulkan/reflex.c): greyed where the driver has no VK_NV_low_latency2
    v.push_back(choice(P_VIDEO_ADV, "NVIDIA Reflex",
                       "Less delay between the controls and the screen. Frame times can be less even, most with frame generation.",
                       [](const Item &) { return (int)REFLEX_COUNT; },
                       [](const Item &, int x) {
                           static const char *const k_reflex[REFLEX_COUNT] = {"Off", "On", "On + Boost"};
                           return tr(k_reflex[x]);
                       },
                       [](const Item &) { return g_settings.reflex; },
                       [](const Item &, int x) { g_settings.reflex = x; }, REFLEX_OFF));
    v.back().value_off = [](const Item &, int x) { return x != REFLEX_OFF && !reflex_available(); };
    v.back().desc_fn = [](const Item &) {
        return reflex_available() ? tr("Less delay between the controls and the screen. Frame times can be less even, most "
                                       "with frame generation.")
                                  : tr("Your graphics card or driver doesn't offer NVIDIA Reflex.");
    };
#endif
    v.push_back(toggle(P_VIDEO_ADV, "Asynchronous shaders", "On: no stutter, but some effects appear late.",
                       [](const Item &) { return (int)g_settings.async_shaders; },
                       [](const Item &, int x) { g_settings.async_shaders = x; }, 0));
    // shadow resolution (its own block)
    v.push_back(choice(P_VIDEO_ADV, "Shadow resolution", "Sharper sun shadows. Savage can cut the frame rate to a third in forests, even on a fast GPU.",
                       [](const Item &) { return N(k_shadow); }, [](const Item &, int x) { return tr(k_shadow[k_shadow_order[x]]); },
                       [](const Item &) {
                           for (int i = 0; i < SHADOW_COUNT; i++)
                               if (k_shadow_order[i] == g_settings.shadow_res) return i;
                           return 1;
                       },
                       [](const Item &, int x) { g_settings.shadow_res = k_shadow_order[x]; }, 1));
    // bloom's and the distance blur's draws (exec.c); the air's haze (services/fs.c haze_patch, read at the start)
    v.push_back(choice(P_VIDEO_ADV, "Bloom",
                       "How much glow around bright objects is kept. 100% is the game's own bloom; above it, stronger; 0% removes it.",
                       [](const Item &) { return 21; },  // 0-200 in steps of 10
                       [](const Item &, int x) {
                           static std::string str;
                           str = pct(x * 10);
                           return str.c_str();
                       },
                       [](const Item &) { return g_settings.bloom / 10; },
                       [](const Item &, int x) { g_settings.bloom = x * 10; }, 10));
    v.push_back(toggle(P_VIDEO_ADV, "Depth of field", "Blurs the far distance. Off: sharp out to the horizon.",
                       [](const Item &) { return (int)g_settings.depth_of_field; },
                       [](const Item &, int x) { g_settings.depth_of_field = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Map zoom blur", "Blurs the map for a moment when it opens and after each zoom. Off: sharp straight away.",
                       [](const Item &) { return (int)g_settings.map_zoom_blur; },
                       [](const Item &, int x) { g_settings.map_zoom_blur = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Quick menu blur", "Blurs the world while you choose a weapon, a shield, a bow or a rune. Off: it stays sharp.",
                       [](const Item &) { return (int)g_settings.menu_blur; },
                       [](const Item &, int x) { g_settings.menu_blur = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Ambient occlusion", "Soft contact shadows in corners and foliage. Off: cleaner, faster.",
                       [](const Item &) { return (int)g_settings.ambient_occlusion; },
                       [](const Item &, int x) { g_settings.ambient_occlusion = x; }, 1));
    v.push_back(choice(P_VIDEO_ADV, "Finer ambient occlusion", "Adds screen-space horizon-based ambient occlusion (GTAO) from the scene depth for crisp contact shadows in corners, under grass and around objects. Half size: nearly the same picture, faster.",
                       [](const Item &) { return (int)FINER_AO_COUNT; },
                       [](const Item &, int x) {
                           static const char *const n[FINER_AO_COUNT] = {"Off", "Half size", "Full size"};
                           return tr(n[x >= 0 && x < FINER_AO_COUNT ? x : 0]);
                       },
                       [](const Item &) { return g_settings.finer_ao == FINER_AO_FULL ? 2 : g_settings.finer_ao == FINER_AO_HALF ? 1 : 0; },
                       [](const Item &, int x) { g_settings.finer_ao = x == 2 ? FINER_AO_FULL : x == 1 ? FINER_AO_HALF : FINER_AO_OFF; }, 0));
    // sun contact shadows (vulkan/contact.c): percent strength; the ini takes any value, the row the nearest of three
    v.push_back(choice(P_VIDEO_ADV, "Sun contact shadows", "Small sun shadows where things touch: under Link, props and stones. Off: the game's shadows only.",
                       [](const Item &) { return 3; },
                       [](const Item &, int x) {
                           static const char *const n[3] = {"Off", "50%", "100%"};
                           return x == 1 || x == 2 ? n[x] : tr(n[0]);
                       },
                       [](const Item &) { return g_settings.contact_shadows <= 0 ? 0 : g_settings.contact_shadows < 75 ? 1 : 2; },
                       [](const Item &, int x) { g_settings.contact_shadows = x == 2 ? 100 : x == 1 ? 50 : 0; }, 0));
    v.push_back(toggle(P_VIDEO_ADV, "Debanding", "Smooths colour banding in the sky and distant fog without blurring textures or affecting the HUD.",
                       [](const Item &) { return (int)g_settings.debanding; },
                       [](const Item &, int x) { g_settings.debanding = x != 0; }, 0));
    v.push_back(toggle(P_VIDEO_ADV, "Vignette", "Subtle darkening around the corners of the 3D scene without affecting the HUD.",
                       [](const Item &) { return (int)g_settings.vignette; },
                       [](const Item &, int x) { g_settings.vignette = x != 0; }, 0));
    v.push_back(toggle(P_VIDEO_ADV, "Film grain", "Adds subtle animated film grain to the 3D scene without affecting the HUD.",
                       [](const Item &) { return (int)g_settings.film_grain; },
                       [](const Item &, int x) { g_settings.film_grain = x != 0; }, 0));
    v.push_back(toggle(P_VIDEO_ADV, "Grass", "Grass blades and ground cover. Off: bare terrain, faster.",
                       [](const Item &) { return (int)g_settings.grass; },
                       [](const Item &, int x) { g_settings.grass = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Ground cover", "Distant grass ground-cover layer. Off: keeps near grass blades only.",
                       [](const Item &) { return (int)g_settings.grass_quads; },
                       [](const Item &, int x) { g_settings.grass_quads = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Cut grass", "Weapons and bombs cut the grass. Off: it stays standing.",
                       [](const Item &) { return (int)g_settings.cut_grass; },
                       [](const Item &, int x) { g_settings.cut_grass = x; }, 1));
    v.push_back(choice(P_VIDEO_ADV, "Grass distance", "How far out grass blades are drawn. High reaches about 2.45x independently of Draw distance.",
                       [](const Item &) { return N(k_grass_dist); }, [](const Item &, int x) { return tr(k_grass_dist[x]); },
                       [](const Item &) { return g_settings.grass_distance >= 0 && g_settings.grass_distance < GRASS_DIST_COUNT ? g_settings.grass_distance : 0; },
                       [](const Item &, int x) { g_settings.grass_distance = x; }, 0));
    v.push_back(choice(P_VIDEO_ADV, "Wind strength",  // (wind.c; 10 to 400 % in steps of 10)
                       "How strongly the wind moves hair, clothes, grass and trees. Only what you see changes: gliding, arrows "
                       "and fire stay the same. 100%: the game's. No measured cost in fps.",
                       [](const Item &) { return (WIND_STRENGTH_MAX - WIND_STRENGTH_MIN) / 10 + 1; },
                       [](const Item &, int x) {
                           static char buf[16];
                           snprintf(buf, sizeof buf, "%d%%", WIND_STRENGTH_MIN + x * 10);
                           return (const char *)buf;
                       },
                       [](const Item &) {
                           int w = g_settings.wind_strength;
                           return ((w < WIND_STRENGTH_MIN ? WIND_STRENGTH_MIN : w > WIND_STRENGTH_MAX ? WIND_STRENGTH_MAX : w) - WIND_STRENGTH_MIN) / 10;
                       },
                       [](const Item &, int x) { g_settings.wind_strength = WIND_STRENGTH_MIN + x * 10; }, (100 - WIND_STRENGTH_MIN) / 10));
    v.push_back(toggle(P_VIDEO_ADV, "Lens flare", "Sun glare and lens flare. Off: no sun flare.",
                       [](const Item &) { return (int)g_settings.lens_flare; },
                       [](const Item &, int x) { g_settings.lens_flare = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Light shafts", "Beams of sunlight through trees and openings. Off: no beams.",
                       [](const Item &) { return (int)g_settings.light_shafts; },
                       [](const Item &, int x) { g_settings.light_shafts = x; }, 1));
    v.push_back(toggle(P_VIDEO_ADV, "Lamp and torch light", "The light lamps, torches and fires cast around them. Off: the flames still glow, faster at night.",
                       [](const Item &) { return (int)g_settings.local_lights; },
                       [](const Item &, int x) { g_settings.local_lights = x; }, 1));
    Item tone = toggle(P_VIDEO_ADV, "Tone mapper", "Filmic tone mapping and colour grade. Off: raw linear output without highlight compression.",
                       [](const Item &) { return (int)g_settings.tone_mapper; },
                       [](const Item &, int x) { g_settings.tone_mapper = x; }, 1);
    tone.value_off = [](const Item &, int) { return look_used(); };
    tone.desc_fn = [](const Item &it) { return tr(look_used() ? "Not used while Clarity is on. Your choice is kept." : it.desc); };
    v.push_back(tone);
    if (gamelib_compat())  // (runtime/gamelib.h: a CPU without FMA instructions; simd.h simd_fma_unfused)
        v.push_back(toggle(P_VIDEO_ADV, "Fast math", "Your CPU has no FMA instructions. On: faster, some results round a tiny bit differently from the console.",
                           [](const Item &) { return (int)g_settings.fast_fma; },
                           [](const Item &, int x) { g_settings.fast_fma = x; }, 1));
#ifndef SW_METAL  // (the Metal renderer)
    if (vk_feedback_once())  // (vulkan/exec.c resolve_feedback: graphics cards without feedback loops only)
        v.push_back(choice(P_VIDEO_ADV, "Scene copies", "How often water, rain and glass get a new copy of the picture to refract. Exact: much slower; try it if water looks wrong.",
                           [](const Item &) { return (int)SCENE_COPIES_COUNT; },
                           [](const Item &, int x) { return tr(k_scene_copies[x]); },
                           [](const Item &) { return g_settings.scene_copies >= 0 && g_settings.scene_copies < SCENE_COPIES_COUNT ? g_settings.scene_copies : 0; },
                           [](const Item &, int x) { g_settings.scene_copies = x; }, SCENE_COPIES_AUTO));
#ifdef _WIN32
    {
        static const char *const k_sparse_heap_names[SPARSE_HEAP_COUNT] = {"Automatic", "On", "Off"};
        v.push_back(choice(P_VIDEO_ADV, "Use less RAM",
                           "Automatic: on by itself only on AMD and Intel integrated graphics short of shared memory. "
                           "On: the game takes about 1 GB less RAM and runs a little slower. Try it if your PC runs "
                           "out of memory, above all with integrated graphics. If your graphics driver can't do it, it "
                           "turns itself off. From the next start.",
                           [](const Item &) { return (int)SPARSE_HEAP_COUNT; },
                           [](const Item &, int x) { return tr(k_sparse_heap_names[x]); },
                           [](const Item &) {
                               return g_settings.sparse_heap >= 0 && g_settings.sparse_heap < SPARSE_HEAP_COUNT
                                          ? g_settings.sparse_heap : SPARSE_HEAP_AUTO;
                           },
                           [](const Item &, int x) { g_settings.sparse_heap = x; }, SPARSE_HEAP_AUTO));
    }
#endif
#endif
    v.push_back(choice(P_VIDEO_ADV, "Haze", "How hazy the air is. Lower: clearer distances; above 100%: denser atmosphere. From the next start.",
                       [](const Item &) { return N(k_haze); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_haze[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_haze, N(k_haze), (float)g_settings.haze); },
                       [](const Item &, int x) { g_settings.haze = k_haze[x]; }, 2));
    v.push_back(toggle(P_VIDEO_ADV, "Volumetric fog", "A haze that grows with distance and is thicker low down, in the colours of the game's own sky and sun. Light shafts on: faint beams towards the sun.",
                       [](const Item &) { return (int)g_settings.volumetric_fog; },
                       [](const Item &, int x) { g_settings.volumetric_fog = x; }, 0));
    v.push_back(button(P_VIDEO_ADV, "HDR options", "HDR on or off, brightness, the tone mapper, colour and presets.",
                       "Open", A_PAGE, P_HDR));
    // the game's font sheets enlarged (runtime/nvn/text_upscale.c): read when the game starts
    v.push_back(choice(P_GAMEPLAY, "Sharper text", "Upscales the game's letters for 1440p and 4K, after a restart. Not the original art.",
                       [](const Item &) { return N(k_text); }, [](const Item &, int x) { return tr(k_text[x]); },
                       [](const Item &) { return g_settings.sharper_text / 2; },
                       [](const Item &, int x) { g_settings.sharper_text = x * 2; }, 0));
    // the menus' one-channel textures enlarged the same way (runtime/nvn/text_upscale.c): read when the game starts
    v.push_back(choice(P_GAMEPLAY, "Sharper menus", "Upscales the shapes and frames of the menus, after a restart. Not the original art.",
                       [](const Item &) { return N(k_text); }, [](const Item &, int x) { return tr(k_text[x]); },
                       [](const Item &) { return g_settings.sharper_menus / 2; },
                       [](const Item &, int x) { g_settings.sharper_menus = x * 2; }, 0));

#ifndef SW_METAL
    // Colour (runtime/color_grade.h; vulkan/exec.c scene_post): the 3D image only, the HUD keeps its colours. The preset
    // sets the sliders below it; "Custom" (sliders matching no preset) is shown, never picked.
    Item preset = choice(P_COLOUR, "Colour preset", "Ready-made looks. Natural: the game's own colours.",
                         [](const Item &) { return g_color_preset_count + 1; },
                         [](const Item &, int x) { return tr(x < g_color_preset_count ? g_color_presets[x].name : "Custom"); },
                         [](const Item &) {
                             int p = color_preset_current();
                             return p < 0 ? g_color_preset_count : p;
                         },
                         [](const Item &, int x) { color_preset_apply(x); }, 0);
    preset.value_off = [](const Item &, int x) { return x >= g_color_preset_count; };
    preset.reset = [](const Item &) {
        color_preset_apply(0);
        g_settings.color_lut[0] = 0;
        g_settings.color_lut_strength = 100;
    };
    v.push_back(preset);
    v.push_back(choice(P_COLOUR, "Exposure", "Brighter or darker 3D image, in stops (EV).",
                       [](const Item &) { return 41; },
                       [](const Item &, int x) {
                           static char buf[32];
                           snprintf(buf, sizeof buf, "%+.1f EV", (x - 20) / 10.0);
                           return (const char *)buf;
                       },
                       [](const Item &) { return g_settings.color_exposure + 20; },
                       [](const Item &, int x) { g_settings.color_exposure = x - 20; }, 20));
    // contrast -50..50, the others -100..100, in steps of 5
    auto signed_pct = [](const Item &it, int x) {
        static char buf[32];
        int v = (x - (it.count(it) - 1) / 2) * 5;
        snprintf(buf, sizeof buf, v ? "%+d" : "%d", v);
        return (const char *)buf;
    };
    v.push_back(choice(P_COLOUR, "Contrast", "More or less difference between dark and bright areas.",
                       [](const Item &) { return 21; }, signed_pct,
                       [](const Item &) { return g_settings.color_contrast / 5 + 10; },
                       [](const Item &, int x) { g_settings.color_contrast = (x - 10) * 5; }, 10));
    v.push_back(choice(P_COLOUR, "Saturation", "How strong the colours are. -100: black and white.",
                       [](const Item &) { return 41; }, signed_pct,
                       [](const Item &) { return g_settings.color_saturation / 5 + 20; },
                       [](const Item &, int x) { g_settings.color_saturation = (x - 20) * 5; }, 20));
    v.push_back(choice(P_COLOUR, "Temperature", "Cooler (blue) or warmer (orange) light.",
                       [](const Item &) { return 41; }, signed_pct,
                       [](const Item &) { return g_settings.color_temperature / 5 + 20; },
                       [](const Item &, int x) { g_settings.color_temperature = (x - 20) * 5; }, 20));
    v.push_back(choice(P_COLOUR, "Tint", "Toward green, or toward magenta.",
                       [](const Item &) { return 41; }, signed_pct,
                       [](const Item &) { return g_settings.color_tint / 5 + 20; },
                       [](const Item &, int x) { g_settings.color_tint = (x - 20) * 5; }, 20));
    // (runtime/looks.h: in place of the game's tone map and the LUT, whose rows are greyed meanwhile)
    Item look = choice(P_COLOUR, "Clarity", "Looks from Cemu's Clarity pack, in place of the tone mapper and the LUT.",
                       [](const Item &) { return look_count(); },
                       [](const Item &, int x) { return x ? look_name(x) : tr("Off"); },
                       [](const Item &) { return g_settings.color_look; },
                       [](const Item &, int x) { g_settings.color_look = x; }, 0);
    look.value_off = [](const Item &, int x) { return x && vk_hdr_game_enabled(); };
    look.desc_fn = [](const Item &it) {
        return tr(vk_hdr_game_enabled() ? "A look ends at white, so it isn't used while the picture is HDR." : it.desc);
    };
    v.push_back(look);
    Item lut = choice(P_COLOUR, "LUT", "A colour look. Yours: .cube or .png files in the luts folder.",
                      [](const Item &) { return g_nluts; },
                      [](const Item &, int x) { return x ? color_lut_name(x) : tr("None"); },
                      [](const Item &) { return color_lut_index(g_settings.color_lut); },
                      [](const Item &, int x) {
                          snprintf(g_settings.color_lut, sizeof g_settings.color_lut, "%s", color_lut_id(x));
                      }, 0);
    lut.value_off = [](const Item &, int) { return look_used(); };
    lut.desc_fn = [](const Item &it) { return tr(look_used() ? "Not used while Clarity is on. Your choice is kept." : it.desc); };
    v.push_back(lut);
    v.push_back(choice(P_COLOUR, "LUT intensity", "How much of the LUT's look is used.",
                       [](const Item &) { return 11; },
                       [](const Item &, int x) {
                           static std::string str;
                           str = pct(x * 10);
                           return str.c_str();
                       },
                       [](const Item &) { return (g_settings.color_lut_strength + 5) / 10; },
                       [](const Item &, int x) { g_settings.color_lut_strength = x * 10; }, 10));
    v.push_back(choice(P_COLOUR, "Screen filter",
                       "Shows the picture as other kinds of screens do: old televisions, handhelds, pixels or 3D glasses. The 3D glasses filter needs glasses with one red and one cyan lens, red on the left eye. Cinema glasses don't work.",
                       [](const Item &) { return N(k_filter); }, [](const Item &, int x) { return tr(k_filter[x]); },
                       [](const Item &) { return g_settings.screen_filter; },
                       [](const Item &, int x) { g_settings.screen_filter = x; }, 0));
    auto tens = [](const Item &, int x) {
        static std::string str;
        str = pct(x * 10);
        return str.c_str();
    };
    v.push_back(choice(P_COLOUR, "Filter strength", "How much of the screen filter is used. With 3D glasses, how deep the picture is.",
                       [](const Item &) { return 11; }, tens,
                       [](const Item &) { return (g_settings.screen_filter_strength + 5) / 10; },
                       [](const Item &, int x) { g_settings.screen_filter_strength = x * 10; }, 10));
    v.push_back(choice(P_COLOUR, "Pixel size", "How big the pixels of the handheld and pixel filters are.",
                       [](const Item &) { return 23; },
                       [](const Item &, int x) {
                           static std::string str;
                           str = std::to_string(x + 2);
                           return str.c_str();
                       },
                       [](const Item &) { return g_settings.screen_filter_size - 2; },
                       [](const Item &, int x) { g_settings.screen_filter_size = x + 2; }, 3));
    v.push_back(choice(P_COLOUR, "Screen curve", "How much the glass of the television filters bulges. 0%: flat.",
                       [](const Item &) { return 11; }, tens,
                       [](const Item &) { return (g_settings.screen_filter_curve + 5) / 10; },
                       [](const Item &, int x) { g_settings.screen_filter_curve = x * 10; }, 0));
    v.push_back(choice(P_COLOUR, "Filter the HUD too",
                       "The screen filter also changes the HUD and the menus. Automatic: only the television filters do, because the others make small text hard to read. 3D glasses always leave them flat.",
                       [](const Item &) { return N(k_filter_hud); }, [](const Item &, int x) { return tr(k_filter_hud[x]); },
                       [](const Item &) { return g_settings.screen_filter_hud; },
                       [](const Item &, int x) { g_settings.screen_filter_hud = x; }, 0));
    // Light colours (runtime/light_colour.h): a colour for each kind of light, live. A row's own number is its kind.
    // A ready colour sets the hue and saturation rows; moving one of those makes the colour Custom.
    {
        static const char *const title[LIGHT_KIND_COUNT][4] = {
            {"Lamps and lanterns", "Lamp hue", "Lamp saturation", "Lamp strength"},
            {"Torches and fires", "Fire hue", "Fire saturation", "Fire strength"},
            {"Motorcycle headlight", "Headlight hue", "Headlight saturation", "Headlight strength"}};
        static const char *const desc[LIGHT_KIND_COUNT] = {
            "The colour of the light that lamps and lanterns throw. Their glass, paper lanterns and windows keep their own colour. Game's own: unchanged.",
            "The colour of campfires and standing torches: the flames, the sparks and their light. Embers, fire arrows, other fires and blue flames keep their own colour. A torch carried in hand changes with them. Game's own: unchanged.",
            "The colour of the motorcycle's headlight. Game's own: unchanged."};
        for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
            Item c = choice(P_COLOUR, title[k][0], desc[k], [](const Item &) { return g_light_colour_count; },
                            [](const Item &, int x) { return tr(g_light_colours[x].name); },
                            [](const Item &it) { return light_colour_fields(it.arg)[0]; },
                            [](const Item &it, int x) { light_colour_pick(it.arg, x); }, 0);
            c.arg = k;
            v.push_back(c);
            Item h = choice(P_COLOUR, title[k][1], "The colour, around the colour wheel: 0 red, 120 green, 240 blue. Moving it makes the colour Custom.",
                            [](const Item &) { return 72; },
                            [](const Item &, int x) {
                                static char buf[16];
                                snprintf(buf, sizeof buf, "%d\xC2\xB0", x * 5);  // i18n-skip
                                return (const char *)buf;
                            },
                            [](const Item &it) { return light_colour_fields(it.arg)[1] / 5; },
                            [](const Item &it, int x) { light_colour_fields(it.arg)[1] = x * 5, light_colour_fields(it.arg)[0] = LIGHT_COLOUR_CUSTOM; }, 6);
            h.arg = k, h.wrap = true;
            h.reset = [](const Item &it) { light_colour_pick(it.arg, 0); };
            v.push_back(h);
            Item sa = choice(P_COLOUR, title[k][2], "How strong the colour is: 0% is white light. Moving it makes the colour Custom.",
                             [](const Item &) { return 21; },
                             [](const Item &, int x) {
                                 static std::string str;
                                 str = pct(x * 10);
                                 return str.c_str();
                             },
                             [](const Item &it) { return light_colour_fields(it.arg)[2] / 10; },
                             [](const Item &it, int x) { light_colour_fields(it.arg)[2] = x * 10, light_colour_fields(it.arg)[0] = LIGHT_COLOUR_CUSTOM; }, 10);
            sa.arg = k;
            sa.reset = [](const Item &it) { light_colour_pick(it.arg, 0); };
            v.push_back(sa);
            Item st = choice(P_COLOUR, title[k][3], "How bright the light is. 100%: the game's.",
                             [](const Item &) { return 12; },
                             [](const Item &, int x) {
                                 static std::string str;
                                 str = pct(25 + x * 25);
                                 return str.c_str();
                             },
                             [](const Item &it) { return (light_colour_fields(it.arg)[3] - 25) / 25; },
                             [](const Item &it, int x) { light_colour_fields(it.arg)[3] = 25 + x * 25; }, 3);
            st.arg = k;
            v.push_back(st);
        }
        v.push_back(button(P_COLOUR, "Reset light colours", "All lights back to the game's own colours.", "Reset", A_RESET_LIGHTS, 0));
    }
#endif

    // Gameplay
    v.push_back(toggle(P_GAMEPLAY, "Keep crouch after camera",
                       "Return to crouching after closing the Camera rune if you were crouched when opening it.",
                       [](const Item &) { return (int)g_settings.camera_keep_stealth; },
                       [](const Item &, int x) { g_settings.camera_keep_stealth = x; }, 0));
    v.push_back(choice(P_GAMEPLAY, "Day/night cycle length", "Real time for a full day and night while the in-game clock runs.",
                       [](const Item &) -> int { return DAY_CYCLE_MAX; },
                       [](const Item &, int x) {
                           static char label[32];
                           snprintf(label, sizeof label, tr("%d min"), 24 * (x + 1));
                           return (const char *)label;
                       },
                       [](const Item &) { return g_settings.day_cycle_length - 1; },
                       [](const Item &, int x) { g_settings.day_cycle_length = x + 1; }, DAY_CYCLE_DEFAULT - 1));
    v.push_back(toggle(P_GAMEPLAY, "Mirrored world",
                       "Flips the whole world left to right, and swaps left and right on the controls to match.",
                       [](const Item &) { return (int)g_settings.mirrored_world; },
                       [](const Item &, int x) { g_settings.mirrored_world = x; }, 0));

    static const char *const frequency[] = {"Normal", "Less", "More", "Never", "Always"};
    static const char *const intensity[] = {"Normal", "Lighter", "Heavier"};
    v.push_back(choice(P_GAMEPLAY, "Rain frequency",
                       "How often regular rain falls in regions where it can rain. Thunderstorms have their own setting, and fixed or scripted weather always takes precedence (for example, the desert stays dry).",
                       [](const Item &) { return N(frequency); },
                       [](const Item &, int x) { return tr(frequency[x]); },
                       [](const Item &) { return g_settings.rain_frequency; },
                       [](const Item &, int x) { settings_set_weather_forecast_option(&g_settings.rain_frequency, x); }, FORECAST_NORMAL));
    v.push_back(choice(P_GAMEPLAY, "Thunderstorm frequency",
                       "How often thunderstorms occur in regions where they can happen. Fixed and scripted weather always take precedence.",
                       [](const Item &) { return N(frequency); },
                       [](const Item &, int x) { return tr(frequency[x]); },
                       [](const Item &) { return g_settings.storm_frequency; },
                       [](const Item &, int x) { settings_set_weather_forecast_option(&g_settings.storm_frequency, x); }, FORECAST_NORMAL));
    v.push_back(choice(P_GAMEPLAY, "Rain intensity",
                       "Controls how often regular rain is a light shower or a heavy downpour. Does not affect thunderstorms.",
                       [](const Item &) { return N(intensity); },
                       [](const Item &, int x) { return tr(intensity[x]); },
                       [](const Item &) { return g_settings.rain_intensity; },
                       [](const Item &, int x) { settings_set_weather_forecast_option(&g_settings.rain_intensity, x); }, RAIN_NORMAL));

    v.push_back(toggle(P_GAMEPLAY, "Champion staged recharge",
                       "Recharge Revali's Gale, Daruk's Protection and Urbosa's Fury one charge at a time right after use. Requires game version 1.9.0.",
                       [](const Item &) { return (int)g_settings.champion_staged_recharge; },
                       [](const Item &, int x) { g_settings.champion_staged_recharge = x; }, 0));

    v.push_back(toggle(P_GAMEPLAY, "Quick inventory sorting",
                       "Sort weapons, bows and shields in the quick selector. Requires game version 1.9.0.",
                       [](const Item &) { return (int)g_settings.quick_sort; },
                       [](const Item &, int x) { g_settings.quick_sort = x; }, 0));

    v.push_back(toggle(P_GAMEPLAY, "Quick inventory dropping",
                       "Drop weapons, bows and shields from the quick selector. Requires game version 1.9.0.",
                       [](const Item &) { return (int)g_settings.quick_drop; },
                       [](const Item &, int x) { g_settings.quick_drop = x; }, 0));

    v.push_back(toggle(P_GAMEPLAY, "Skip fast travel animation",
                       "Fast travel starts loading at once, and Link is ready to move as soon as he arrives.",
                       [](const Item &) { return (int)g_settings.skip_travel_anim; },
                       [](const Item &, int x) { g_settings.skip_travel_anim = x; }, 0));

    v.push_back(toggle(P_GAMEPLAY, "Skip cutscenes",
                       "Skips every cutscene the game lets you skip, at once and without pressing anything.",
                       [](const Item &) { return (int)g_settings.skip_cutscenes; },
                       [](const Item &, int x) { g_settings.skip_cutscenes = x; }, 0));

    v.push_back(toggle(P_GAMEPLAY, "Discord Rich Presence",
                       "Your Discord status shows where you are in the game, in the game's language. It talks to the "
                       "Discord app on this computer only, and nothing runs while it is off.",
                       [](const Item &) { return (int)g_settings.discord_rpc; },
                       [](const Item &, int x) { g_settings.discord_rpc = x; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Save high-res Camera photos",
                       "Also save a full-resolution PNG copy in screenshots/album/ whenever you take a photo with the "
                       "Camera Rune. The save file's own album image stays unchanged.",
                       [](const Item &) { return (int)g_settings.album_hq_export; },
                       [](const Item &, int x) { g_settings.album_hq_export = x != 0; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Default compendium pictures", "The Hyrule Compendium shows the game's own pictures instead of the ones you took. Yours stay in your save and come back when you turn this off.",
                       [](const Item &) { return (int)g_settings.compendium_default_pictures; },
                       [](const Item &, int x) { g_settings.compendium_default_pictures = x; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Achievements",
                       "Track achievements as you play, show unlock pop-ups, and grant their item rewards.",
                       [](const Item &) { return (int)g_settings.achievements; },
                       [](const Item &, int x) {
                           g_settings.achievements = x != 0;
                           ach_set_enabled(g_settings.achievements);
                       },
                       0));
    v.push_back(toggle(P_GAMEPLAY, "Quick replacement from chests",
                       "Choose equipment to drop when its inventory is full after opening a chest, then receive the new item. Requires game version 1.9.0.",
                       [](const Item &) { return (int)g_settings.quick_replace_chests; },
                       [](const Item &, int x) { g_settings.quick_replace_chests = x; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Quick replacement from ground",
                       "Choose equipment to drop when its inventory is full while picking up loose gear, then receive the new item. Requires game version 1.9.0.",
                       [](const Item &) { return (int)g_settings.quick_replace_ground; },
                       [](const Item &, int x) { g_settings.quick_replace_ground = x; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Equip Set",
                       "Show Equip Set in the armor menu when you own matching pieces for at least two slots.",
                       [](const Item &) { return (int)g_settings.equip_armor_sets; },
                       [](const Item &, int x) { g_settings.equip_armor_sets = x != 0; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Show Equipment Durability",
                       "Open the inventory and the choice of equipment to replace with current and maximum durability shown. The Durability button shows or hides it there, with this option on or off. With it on, the quick weapon, bow and shield choice shows it too.",
                       [](const Item &) { return (int)g_settings.show_durability; },
                       [](const Item &, int x) { g_settings.show_durability = x; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Achievement rewards",
                       "Some achievements give items, once for each playthrough.",
                       [](const Item &) { return (int)g_settings.achievement_rewards; },
                       [](const Item &, int x) {
                           if (g_settings.achievements) g_settings.achievement_rewards = x != 0;
                       },
                       0));
    v.back().value_off = [](const Item &, int) { return !g_settings.achievements; };
    v.push_back(toggle(P_GAMEPLAY, "Autosave after an achievement",
                       "Asks the game for an autosave when an achievement unlocks, so it and its reward are saved. Waits until a fight is over; the game skips it where it never autosaves.",
                       [](const Item &) { return (int)g_settings.autosave_achievements; },
                       [](const Item &, int x) {
                           if (g_settings.achievements) g_settings.autosave_achievements = x != 0;
                       },
                       0));
    v.back().value_off = [](const Item &, int) { return !g_settings.achievements; };
    v.push_back(toggle(P_GAMEPLAY, "Report to RecompLauncher",
                       "When RecompLauncher starts the game, it gets the achievements you unlock, for your account there. A notice says so first in each session, and nothing is sent before it.",
                       [](const Item &) { return (int)g_settings.ach_report; },
                       [](const Item &, int x) {
                           if (g_settings.achievements) g_settings.ach_report = x != 0;
                       },
                       0));
    v.back().value_off = [](const Item &, int) { return !g_settings.achievements; };
    v.push_back(toggle(P_GAMEPLAY, "Pause achievements when cheats are used",
                       "No achievement unlocks for the rest of the session once a cheat or gameplay assist is used. After a restart, what the save already holds counts again.",
                       [](const Item &) { return (int)g_settings.ach_pause_on_cheats; },
                       [](const Item &, int x) {
                           if (g_settings.achievements) {
                               g_settings.ach_pause_on_cheats = x != 0;
                               ach_sync_blocked();
                           }
                       },
                       0));
    v.back().value_off = [](const Item &, int) { return !g_settings.achievements; };
    v.push_back(choice(P_GAMEPLAY, "Achievement popup style",
                       "Visual style and corner placement for achievement notifications.",
                       [](const Item &) { return (int)ACH_POPUP_COUNT; },
                       [](const Item &, int x) { return tr(k_ach_popup_styles[x]); },
                       [](const Item &) {
                           int s = g_settings.ach_popup_style;
                           return s >= 0 && s < ACH_POPUP_COUNT ? s : ACH_POPUP_CLASSIC;
                       },
                       [](const Item &, int x) { g_settings.ach_popup_style = x; }, ACH_POPUP_CLASSIC));
    v.push_back(toggle(P_GAMEPLAY, "Achievement progress popups",
                       "Show a brief notification when progress increases on a multi-step achievement.",
                       [](const Item &) { return (int)g_settings.ach_progress_popups; },
                       [](const Item &, int x) { g_settings.ach_progress_popups = x != 0; }, 0));
    v.push_back(toggle(P_GAMEPLAY, "Manual achievement reward claim",
                       "Claim unlocked achievement rewards from the Achievements tab instead of granting them automatically.",
                       [](const Item &) { return (int)g_settings.manual_reward_claim; },
                       [](const Item &, int x) { g_settings.manual_reward_claim = x != 0; }, 0));

    v.push_back(toggle(P_GAMEPLAY, "Show the map completion rate",
                       "The map's completion percentage shows before the game is cleared.",
                       [](const Item &) { return (int)g_settings.map_clear_rate; },
                       [](const Item &, int x) { g_settings.map_clear_rate = x; }, 0));

    // Audio
    v.push_back(choice(P_AUDIO, "Volume", "The game's volume. 100% is its own level.",
                       [](const Item &) { return 21; },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(x * 10);
                           return s.c_str();
                       },
                       [](const Item &) { return (int)lroundf(g_settings.volume * 10); },
                       [](const Item &, int x) { g_settings.volume = x / 10.0f; }, 10));
    v.push_back(choice(P_AUDIO, "Shrine sensor volume",
                       "Volume of the Sheikah Slate sensor beeps. 0% silences the sensor.",
                       [](const Item &) { return 11; },
                       [](const Item &, int x) {
                           static std::string s;
                           s = x ? pct(x * 10) : std::string(tr("Off"));
                           return s.c_str();
                       },
                       [](const Item &) { return (int)lroundf(g_settings.shrine_sensor_volume / 10.0f); },
                       [](const Item &, int x) {
                           g_settings.shrine_sensor_volume = x * 10;
                       }, 10));
    v.push_back(choice(P_AUDIO, "Music volume",
                       "Volume of the game's music. Sound effects and voices keep their volume. 0% turns the music off.",
                       [](const Item &) { return 11; },
                       [](const Item &, int x) {
                           static std::string s;
                           s = x ? pct(x * 10) : std::string(tr("Off"));
                           return s.c_str();
                       },
                       [](const Item &) { return (int)lroundf(g_settings.music_volume / 10.0f); },
                       [](const Item &, int x) {
                           g_settings.music_volume = x * 10;
                       }, 10));
    v.push_back(choice(P_AUDIO, "Voice volume",
                       "Volume of the game's voices. Music and sound effects keep their volume. 0% mutes voices.",
                       [](const Item &) { return 11; },
                       [](const Item &, int x) {
                           static std::string s;
                           s = x ? pct(x * 10) : std::string(tr("Off"));
                           return s.c_str();
                       },
                       [](const Item &) { return (int)lroundf(g_settings.voice_volume / 10.0f); },
                       [](const Item &, int x) {
                           g_settings.voice_volume = x * 10;
                       }, 10));
    v.push_back(choice(P_AUDIO, "Sound effects volume",
                       "Volume of the game's sound effects. Music and voices keep their volume. 0% mutes sound effects.",
                       [](const Item &) { return 11; },
                       [](const Item &, int x) {
                           static std::string s;
                           s = x ? pct(x * 10) : std::string(tr("Off"));
                           return s.c_str();
                       },
                       [](const Item &) { return (int)lroundf(g_settings.sfx_volume / 10.0f); },
                       [](const Item &, int x) {
                           g_settings.sfx_volume = x * 10;
                       }, 10));
    auto add_ds_speaker_rows = [&](int page) {
        v.push_back(choice(page, "DualSense speaker",
                           "On a DualSense with a USB cable, play Sheikah Slate cues, bow twang and rain on the controller's speaker. Layered keeps the main audio fuller; Focused lowers handheld cues more on the main speakers. Disabled automatically when headphones are routed through the controller.",
                           [](const Item &) { return (int)DS_SPEAKER_COUNT; },
                           [](const Item &, int x) { return tr(k_ds_speaker[x]); },
                           [](const Item &) { return g_settings.dualsense_speaker_mode; },
                           [](const Item &, int x) { g_settings.dualsense_speaker_mode = x; }, DS_SPEAKER_OFF));
        Item it_ds_spk_vol = choice(page, "DualSense speaker volume",
                                    "Loudness of the DualSense controller's built-in speaker.",
                                    [](const Item &) { return N(k_ds_speaker_vol); },
                                    [](const Item &, int x) {
                                        static std::string str;
                                        str = pct(k_ds_speaker_vol[x]);
                                        return str.c_str();
                                    },
                                    [](const Item &) { return nearest(k_ds_speaker_vol, N(k_ds_speaker_vol), (float)g_settings.dualsense_speaker_volume); },
                                    [](const Item &, int x) { g_settings.dualsense_speaker_volume = k_ds_speaker_vol[x]; },
                                    DS_SPEAKER_VOL_DEFAULT_INDEX);
        it_ds_spk_vol.value_off = [](const Item &, int) { return g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF; };
        v.push_back(it_ds_spk_vol);
        Item it_main = choice(page, "Also on main speakers",
                              "How loud the sounds the controller plays (Sheikah Slate, sensor, runes, heart alert) stay on the main speakers. 0%: only on the controller. Full volume whenever the controller isn't playing them. To start with: 50% in Layered, 25% in Focused (the sensor lower).",
                              [](const Item &) { return N(k_ds_speaker_main); },
                              [](const Item &, int x) {
                                  static std::string str;
                                  str = pct(k_ds_speaker_main[x]);
                                  return str.c_str();
                              },
                              [](const Item &) {
                                  return nearest(k_ds_speaker_main, N(k_ds_speaker_main),
                                                 (float)dualsense_speaker_main_shown(g_settings.dualsense_speaker_mode, g_settings.dualsense_speaker_main));
                              },
                              [](const Item &, int x) {
                                  g_settings.dualsense_speaker_main =
                                      dualsense_speaker_main_stored(g_settings.dualsense_speaker_mode, k_ds_speaker_main[x]);
                              }, 0);
        it_main.reset = [](const Item &) { g_settings.dualsense_speaker_main = DS_SPEAKER_MAIN_MODE; };
        it_main.value_off = [](const Item &, int) { return g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF; };
        v.push_back(it_main);
    };
    add_ds_speaker_rows(P_AUDIO);
    v.push_back(choice(P_AUDIO, "Audio output", "Stereo, 5.1 surround speakers, or 3D spatial sound for headphones. Surround 5.1 is untested on real 5.1 speakers.",
                       [](const Item &) { return (int)AUDIO_OUT_COUNT; },
                       [](const Item &, int x) {
                           static const char *const o[AUDIO_OUT_COUNT] = {"Stereo", "Surround 5.1", "3D Headphones"};
                           return tr(o[x]);
                       },
                       [](const Item &) { return g_settings.audio_output; },
                       [](const Item &, int x) { g_settings.audio_output = x; }, AUDIO_OUT_STEREO));
    v.push_back(toggle(P_AUDIO, "Room reverb", "Echo in caves, shrines and big rooms.",
                       [](const Item &) { return (int)g_settings.reverb; },
                       [](const Item &, int x) { g_settings.reverb = x; }, 1));
    v.push_back(toggle(P_AUDIO, "Movie audio", "Sound in the game's movies.",
                       [](const Item &) { return (int)g_settings.movie_audio; },
                       [](const Item &, int x) { g_settings.movie_audio = x; }, 1));
    v.push_back(toggle(P_AUDIO, "Mute in background",
                       "Mute audio while the game window is in the background or minimized.",
                       [](const Item &) { return (int)g_settings.mute_unfocused; },
                       [](const Item &, int x) { g_settings.mute_unfocused = x; }, 0));

    // Controls
    Item it_confirm = choice(P_CONTROLS, "Confirm button", nullptr, [](const Item &) { return (int)CONFIRM_COUNT; },
                             [](const Item &, int x) {
                                 static const char *const o[CONFIRM_COUNT] = {"Right (Nintendo)", "Bottom (Xbox, PlayStation)", "Custom"};
                                 return tr(o[x]);
                             },
                             [](const Item &) { return confirm_button(); },
                             [](const Item &, int x) { bind_capture_cancel(), confirm_button_set(x); }, CONFIRM_RIGHT);
    // (Custom can't be picked: greyed, except while it is what the player has)
    it_confirm.value_off = [](const Item &, int x) { return x == CONFIRM_CUSTOM && confirm_button() != CONFIRM_CUSTOM; };
    it_confirm.desc_fn = confirm_desc;
    v.push_back(it_confirm);
    v.push_back(toggle(P_CONTROLS, "Controller rumble", "Vibrate the controller during play.",
                       [](const Item &) { return (int)g_settings.rumble; },
                       [](const Item &, int x) { g_settings.rumble = x; }, 1));
    Item it_rumble = choice(P_CONTROLS, "Rumble strength", "100% is the game's own.",
                            [](const Item &) { return N(k_rumble_strength); },
                            [](const Item &, int x) {
                                static std::string str;
                                str = pct(k_rumble_strength[x]);
                                return str.c_str();
                            },
                            [](const Item &) { return nearest(k_rumble_strength, N(k_rumble_strength), (float)g_settings.rumble_strength); },
                            [](const Item &, int x) { g_settings.rumble_strength = k_rumble_strength[x]; },
                            RUMBLE_STRENGTH_DEFAULT_INDEX);
    it_rumble.value_off = [](const Item &, int) { return !g_settings.rumble; };
    v.push_back(it_rumble);
    v.push_back(toggle(P_CONTROLS, "Adaptive triggers",
                       "On a DualSense, the trigger that draws the bow gets heavier like a string. With Steam Input off for the game.",
                       [](const Item &) { return (int)g_settings.adaptive_triggers; },
                       [](const Item &, int x) { g_settings.adaptive_triggers = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "DualSense haptics",
                       "On a DualSense, vibration uses the controller's fine haptics with the game's own frequencies, with a USB cable or over Bluetooth. With Steam Input off for the game.",
                       [](const Item &) { return (int)g_settings.dualsense_haptics; },
                       [](const Item &, int x) { g_settings.dualsense_haptics = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "DualSense lightbar",
                       "On a DualSense or DualShock 4, colour the lightbar by Link's health (green, amber, red).",
                       [](const Item &) { return (int)g_settings.dualsense_lightbar; },
                       [](const Item &, int x) { g_settings.dualsense_lightbar = x != 0; }, 0));
    add_ds_speaker_rows(P_CONTROLS);
    v.push_back(toggle(P_CONTROLS, "Free camera with both sticks",
                       "Clicking both sticks together turns the free camera on and off. Home on the keyboard always does. "
                       "While it's on: F8 or d-pad up changes the filter, [ and ] or d-pad left and right the hour, F7 or "
                       "d-pad down saves a picture in the screenshots folder.",
                       [](const Item &) { return (int)g_settings.freecam_sticks; },
                       [](const Item &, int x) { g_settings.freecam_sticks = x; }, 1));
    v.push_back(toggle(P_CONTROLS, "Guide button opens menu",
                       "Let the controller's Guide / Home button open the Savage Wind menu. Turn off on Steam Deck or "
                       "Steam Input if it opens the Steam menu at the same time; F1, Esc and Back + Start still open this menu.",
                       [](const Item &) { return (int)g_settings.guide_menu_button; },
                       [](const Item &, int x) { g_settings.guide_menu_button = x; }, 1));
    static const char *const k_input_source[INPUT_SOURCE_COUNT] = {"Automatic", "Keyboard/Mouse", "Controller", "Controller and mouse"};
    v.push_back(choice(P_CONTROLS, "Input source",
                       "Which devices control the game. Keyboard/Mouse ignores controllers. Controller ignores the keyboard and the mouse and "
                       "frees the pointer. Controller and mouse ignores only the keyboard. The Savage Wind menu and the "
                       "shortcuts for fullscreen and screenshots work with every choice.",
                       [](const Item &) { return (int)INPUT_SOURCE_COUNT; },
                       [](const Item &, int x) { return tr(k_input_source[x]); },
                       [](const Item &) { return g_settings.input_source; },
                       [](const Item &, int x) { g_settings.input_source = x; }, INPUT_SOURCE_AUTO));
    v.push_back(toggle(P_CONTROLS, "Allow Controller in background",
                       "Allow Controller use when the game is in the background",
                       [](const Item &) { return (int)g_settings.controller_unfocused; },
                       [](const Item &, int x) { g_settings.controller_unfocused = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Pause when the controller disconnects",
                       "Open the game's pause menu when the controller you are playing with disconnects, as with an empty "
                       "battery. During a cutscene or a talk it opens afterwards.",
                       [](const Item &) { return (int)g_settings.pause_on_pad_loss; },
                       [](const Item &, int x) { g_settings.pause_on_pad_loss = x != 0; }, 0));
    v.push_back(toggle(P_CONTROLS, "D-pad as left stick", "The d-pad also moves like the left stick.",
                       [](const Item &) { return (int)g_settings.dpad_move; },
                       [](const Item &, int x) { g_settings.dpad_move = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Menus wrap around",
                       "In the game's menus, pressing past the last item goes to the first, and back.",
                       [](const Item &) { return (int)g_settings.menu_wrap; },
                       [](const Item &, int x) { g_settings.menu_wrap = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Prompts follow action bindings",
                       "In play, prompts show the buttons you bound, the rune's in its own spot.",
                       [](const Item &) { return (int)g_settings.prompts_follow; },
                       [](const Item &, int x) { g_settings.prompts_follow = x; }, 0));
    for (int s = 0; s < 2; s++)  // (runtime/hle/input.c dead_zone)
        v.push_back(choice(P_CONTROLS, s ? "Right stick dead zone" : "Left stick dead zone",
                           "How far the stick must move before it counts. Raise it if the stick drifts.",
                           [](const Item &) { return N(k_deadzone); },
                           [](const Item &, int x) {
                               static std::string str;
                               str = pct(k_deadzone[x]);
                               return str.c_str();
                           },
                           s ? [](const Item &) { return nearest(k_deadzone, N(k_deadzone), g_settings.stick_deadzone[1] * 100); }
                             : [](const Item &) { return nearest(k_deadzone, N(k_deadzone), g_settings.stick_deadzone[0] * 100); },
                           s ? [](const Item &, int x) { g_settings.stick_deadzone[1] = k_deadzone[x] / 100.0f; }
                             : [](const Item &, int x) { g_settings.stick_deadzone[0] = k_deadzone[x] / 100.0f; },
                           DEADZONE_DEFAULT));
    v.push_back(choice(P_CONTROLS, "Right stick rotation",
                       "Rotates the right stick input in 90-degree steps for controllers whose right analog axes are rotated.",
                       [](const Item &) { return N(k_rstick_rot); },
                       [](const Item &, int x) { return tr(k_rstick_rot[x]); },
                       [](const Item &) { return g_settings.rstick_rotation; },
                       [](const Item &, int x) { g_settings.rstick_rotation = x; }, RSTICK_ROT_0));
    v.push_back(toggle(P_CONTROLS, "Right stick menu debounce",
                       "Ignore brief opposite movements when the right stick snaps back in menus and quick menus.",
                       [](const Item &) { return (int)g_settings.menu_stick_debounce; },
                       [](const Item &, int x) { g_settings.menu_stick_debounce = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Controller camera speed",
                       "The right stick turns the camera faster than the game allows, at the two speeds below.",
                       [](const Item &) { return (int)g_settings.stick_cam_on; },
                       [](const Item &, int x) { g_settings.stick_cam_on = x; }, 0));
    for (int vert = 0; vert < 2; vert++) {  // (runtime/hle/input.c rt_cam_stick_end)
        Item it = choice(P_CONTROLS, vert ? "Up and down speed" : "Left and right speed", "100% is the game's own speed.",
                         [](const Item &) { return (STICK_CAM_MAX - STICK_CAM_MIN) / 25 + 1; },
                         [](const Item &, int x) {
                             static std::string s;
                             s = pct(STICK_CAM_MIN + 25 * x);
                             return s.c_str();
                         },
                         nullptr, nullptr, (STICK_CAM_DEFAULT - STICK_CAM_MIN) / 25);
        it.arg = vert;
        it.get = [](const Item &i) { return ((i.arg ? g_settings.stick_cam_y : g_settings.stick_cam_x) - STICK_CAM_MIN) / 25; };
        it.set = [](const Item &i, int x) { (i.arg ? g_settings.stick_cam_y : g_settings.stick_cam_x) = STICK_CAM_MIN + 25 * x; };
        it.value_off = [](const Item &, int) { return !g_settings.stick_cam_on; };
        v.push_back(it);
    }
    v.push_back(toggle(P_CONTROLS, "PC mouse pointer", "Point and click in menus and map. Esc pauses/goes back; F2 frees the cursor.",
                       [](const Item &) { return (int)g_settings.pc_cursor; },
                       [](const Item &, int x) { g_settings.pc_cursor = x; }, 1));
    v.push_back(toggle(P_CONTROLS, "Custom cursor",
                       "Use Savage Wind's Sheikah arrow cursor instead of the system cursor.",
                       [](const Item &) { return (int)g_settings.custom_cursor; },
                       [](const Item &, int x) { g_settings.custom_cursor = x != 0; }, 1));
    v.push_back(toggle(P_CONTROLS, "Mouse camera", "The mouse turns the camera. Pointer off: Esc frees it; pointer on: F2 frees it.",
                       [](const Item &) { return (int)g_settings.mouse_camera; },
                       [](const Item &, int x) { g_settings.mouse_camera = x; }, 1));
    v.push_back(choice(P_CONTROLS, "Mouse sensitivity", "How fast the mouse turns the camera.",
                       [](const Item &) { return N(k_sens); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_sens[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_sens, N(k_sens), g_settings.mouse_sens * 100); },
                       [](const Item &, int x) { g_settings.mouse_sens = k_sens[x] / 100.0f; }, SENS_DEFAULT));
    v.push_back(choice(P_CONTROLS, "Mouse vertical sensitivity",
                       "Up and down, as a percentage of the mouse sensitivity.",
                       [](const Item &) { return N(k_sens_y); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_sens_y[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_sens_y, N(k_sens_y), g_settings.mouse_sens_y * 100); },
                       [](const Item &, int x) { g_settings.mouse_sens_y = k_sens_y[x] / 100.0f; }, SENS_Y_DEFAULT));
    v.push_back(toggle(P_CONTROLS, "Invert mouse Y", "Only the mouse. The camera Y-axis option inverts both.",
                       [](const Item &) { return (int)g_settings.mouse_invert_y; },
                       [](const Item &, int x) { g_settings.mouse_invert_y = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Mouse bow aiming", "Hold right mouse to aim a bow, left click to fire. Right mouse no longer raises the shield.",
                       [](const Item &) { return (int)g_settings.pc_bow; },
                       [](const Item &, int x) { g_settings.pc_bow = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Shrine keyboard gyro",
                       "Only while controlling a shrine apparatus. Remap under Key bindings. Outside it, camera keys keep working.",
                       [](const Item &) { return (int)g_settings.pc_gyro; },
                       [](const Item &, int x) { g_settings.pc_gyro = x; }, 1));
    v.push_back(toggle(P_CONTROLS, "Shrine mouse drag",
                       "At a shrine apparatus, left-drag to rotate. Right-drag sideways to bank or vertically to tilt. Release to keep the pose.",
                       [](const Item &) { return (int)g_settings.gyro_scene; },
                       [](const Item &, int x) { g_settings.gyro_scene = x; }, 1));
    // the sticks at a shrine apparatus (runtime/hle/motion.c motion_dualstick; their own options, not motion aiming's: #1383)
    v.push_back(choice(P_CONTROLS, "Shrine stick tilt speed", "How fast the sticks tilt a shrine apparatus.",
                       [](const Item &) { return N(k_motion_sens); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_motion_sens[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_motion_sens, N(k_motion_sens), g_settings.shrine_stick_sens * 100); },
                       [](const Item &, int x) { g_settings.shrine_stick_sens = k_motion_sens[x] / 100.0f; },
                       MOTION_SENS_DEFAULT));
    v.push_back(choice(P_CONTROLS, "Invert shrine stick tilt", "The sticks tilt a shrine apparatus the other way.",
                       [](const Item &) { return N(k_invert); },
                       [](const Item &, int x) { return tr(k_invert[x]); },
                       [](const Item &) { return g_settings.shrine_stick_invert & 3; },
                       [](const Item &, int x) { g_settings.shrine_stick_invert = x; }, 0));
    // motion controls (runtime/hle/motion.c; the game's own Motion Controls option turns motion aiming on and off)
    v.push_back(choice(P_CONTROLS, "Motion sensitivity", "How far turning the controller turns the aim.",
                       [](const Item &) { return N(k_motion_sens); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_motion_sens[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_motion_sens, N(k_motion_sens), g_settings.motion_sens * 100); },
                       [](const Item &, int x) { g_settings.motion_sens = k_motion_sens[x] / 100.0f; },
                       MOTION_SENS_DEFAULT));
    v.push_back(choice(P_CONTROLS, "Vertical motion sensitivity",
                       "Up and down, as a percentage of the motion sensitivity.",
                       [](const Item &) { return N(k_motion_sens_y); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_motion_sens_y[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_motion_sens_y, N(k_motion_sens_y), g_settings.motion_sens_y * 100); },
                       [](const Item &, int x) { g_settings.motion_sens_y = k_motion_sens_y[x] / 100.0f; },
                       MOTION_SENS_Y_DEFAULT));
    v.push_back(choice(P_CONTROLS, "Invert motion", "Turning the controller moves the aim the other way.",
                       [](const Item &) { return N(k_invert); },
                       [](const Item &, int x) { return tr(k_invert[x]); },
                       [](const Item &) { return g_settings.motion_invert & 3; },
                       [](const Item &, int x) { g_settings.motion_invert = x; }, 0));
    v.push_back(toggle(P_CONTROLS, "Lean to turn",
                       "Tilting the controller left or right, like a steering wheel, also turns the aim.",
                       [](const Item &) { return (int)g_settings.motion_lean; },
                       [](const Item &, int x) { g_settings.motion_lean = x; }, 0));
    // where the motion comes from (runtime/hle/motion.c), and what it comes from now as its description
    v.push_back(choice(P_CONTROLS, "Motion source", "Where motion aiming and shrine tilting come from.",
                       [](const Item &) { return N(k_motion_source); },
                       [](const Item &, int x) { return tr(k_motion_source[x]); },
                       [](const Item &) { return g_settings.motion_source; },
                       [](const Item &, int x) { g_settings.motion_source = x; }, MOTION_SOURCE_AUTO));
    v.back().desc_fn = [](const Item &) {  // (read when the cursor comes to the row)
        static char buf[384];
        MotionStatus st;
        motion_status(&st);
        const char *from = st.source == MOTION_FROM_DSU      ? tr("a DSU server")
                           : st.source == MOTION_FROM_DECK   ? tr("the Steam Deck's controller")
                           : st.source == MOTION_FROM_DEVICE ? tr("the handheld's own sensors")
                                                             : st.name;
        if (st.source != MOTION_FROM_NONE)
            snprintf(buf, sizeof buf, tr("Now from %s, %d readings a second."), from, (int)lroundf(st.rate));
        else if (st.off) snprintf(buf, sizeof buf, "%s", tr("Off: shrines tilt with the sticks, the keys or the mouse."));
        else if (st.steam_pad)
            snprintf(buf, sizeof buf, "%s", tr("No motion sensors: Steam Input hides them. Turn Steam Input off for this game, or use a DSU server."));
        else if (st.in_use[0])
            snprintf(buf, sizeof buf, tr("No motion sensors on %s. A DSU server can give them; shrines tilt with the sticks."), st.in_use);
        else snprintf(buf, sizeof buf, "%s", tr("No motion sensors. Shrines tilt with the keys or the mouse."));
        return (const char *)buf;
    };
    // A visible status row, not only the Motion source row's focus-dependent description.
    v.push_back(button(P_CONTROLS, "Active motion device", "The sensor currently supplying motion; changes with the controller in use.",
                       nullptr, A_NONE, 0));
    v.back().label = [](const Item &, int) -> const char * {
        static char buf[160];
        MotionStatus st;
        motion_status(&st);
        if (st.source == MOTION_FROM_CONTROLLER) snprintf(buf, sizeof buf, "%s", st.name);
        else if (st.source == MOTION_FROM_DSU) {
            const char *endpoint = getenv("SAVAGEWIND_DSU_ENDPOINT");
            snprintf(buf, sizeof buf, "DSU (%s)", endpoint && *endpoint ? endpoint : "127.0.0.1:26760");
        }
        else if (st.source == MOTION_FROM_DECK) snprintf(buf, sizeof buf, "%s", tr("the Steam Deck's controller"));
        else if (st.source == MOTION_FROM_DEVICE) snprintf(buf, sizeof buf, "%s", tr("the handheld's own sensors"));
        else snprintf(buf, sizeof buf, "%s", tr(st.off ? "Off" : "No motion sensor"));
        return buf;
    };
    v.push_back(choice(P_CONTROLS, "Button icons",
                       "The buttons the game's prompts show. Automatic: the device you used last. Keyboard or a controller: "
                       "always its buttons, whatever you play with.",
                       [](const Item &) { return N(k_icons); },
                       [](const Item &, int x) { return tr(k_icons[x]); },
                       [](const Item &) { return g_settings.button_icons; },
                       [](const Item &, int x) { g_settings.button_icons = x; }, ICONS_AUTO));
    v.back().desc_fn = icons_desc;

    // Key bindings: one row per action (key | controller button), then the inputs no action covers. A waits for the
    // next press: a key or mouse button binds the keyboard side, a controller button the controller side
    v.push_back(button(P_BINDS, "", "Press A, then the new key or button. Esc cancels.", "", A_BINDS_HEADER, 0));
    auto bind = [&](int slot, const char *title) {
        Item it = button(P_BINDS, title, "Press A, then the new key or button. Esc cancels.", nullptr, A_BIND, slot);
        it.label = bind_label;
        if (!slot_has_pad(slot)) it.desc = "Press A, then the new key. Esc cancels.";
        v.push_back(it);
    };
    for (int row = 0; row <= ACT_COUNT; row++) {
        const int id = act_row(row);
        if (act_hidden(id) || !act_name(id)) continue;
        bind(BIND_ACTION + id, act_name(id));
        if (id == ACT_CLIMB_DOWN)
            v.back().desc = "Once bound, Interact no longer climbs down on that device.";
    }
    // the game's menus: what the Switch buttons do outside the actions, listed by function (never by button name)
    for (int sl : {BIND_PLUS, BIND_MINUS, BIND_UP, BIND_LEFT, BIND_RIGHT, BIND_DOWN, BIND_A, BIND_B, BIND_X, BIND_Y,
                   BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_RSTICK, BIND_MENU_SUBTAB_PREV, BIND_MENU_SUBTAB_NEXT, BIND_DURABILITY,
                   BIND_MAP_PLACES, BIND_ARMOR_NEXT, BIND_ARMOR_PREV}) {
        bind(sl, bind_input_name(sl));
        if (sl == BIND_ARMOR_NEXT || sl == BIND_ARMOR_PREV)
            v.back().desc = "While playing: puts on another armor set you own, two pieces or more.";
        if (const char *help = bind_tab_help(sl)) v.back().desc = help;
    }
    // Esc and F2 are hard-wired (the game can always be paused, the cursor freed): shown greyed, never rebound
    v.push_back(button(P_BINDS, "Pause menu / back", "Fixed: this key always works.", "", A_FIXED, 0));
    v.push_back(button(P_BINDS, "Free mouse cursor", "Fixed: this key frees the mouse cursor.", "", A_FIXED, 1));
    bind(BIND_CONSOLE, bind_input_name(BIND_CONSOLE));
    for (int sl = BIND_LS_UP; sl <= BIND_RS_RIGHT; sl++) bind(sl, bind_input_name(sl));
    bind(BIND_WALK, bind_input_name(BIND_WALK));
    bind(BIND_TILT, bind_input_name(BIND_TILT));
    v.back().desc = "Hold it and move the mouse to tilt the controller. Press A, then the new key.";
    static const char *const gyro_help[] = {"Tilt upward.", "Tilt downward.", "Tilt left.", "Tilt right.",
                                            "Rotate left on the third axis.", "Rotate right on the third axis.",
                                            "Reset orientation and stop pending rotation."};
    for (int sl = BIND_GYRO_UP; sl <= BIND_GYRO_CENTER; sl++) {  // (the virtual gyro at a shrine apparatus)
        bind(sl, bind_input_name(sl));
        v.back().desc = gyro_help[sl - BIND_GYRO_UP];
    }
    v.push_back(button(P_BINDS, "Reset all bindings", "Every key and button back to its default.", "Reset", A_RESET_BINDS, 0));

    // Language
    v.push_back(choice(P_LANGUAGE, "Text", "Texts and menus. Applies after a restart.",
                       [](const Item &) { return language_text_count(); },  // (Thai: 1.9.0 on)
                       [](const Item &, int x) { return tr(g_text_languages[x].name); },
                       [](const Item &) { return language_text_index(); },
                       [](const Item &, int x) { g_settings.text_language = x; }, 0));
    v.push_back(choice(P_LANGUAGE, "Voices", "The characters' voices. Applies after a restart.",
                       [](const Item &) { return g_nvoice_languages; },
                       [](const Item &, int x) { return tr(g_voice_languages[x].name); },
                       [](const Item &) { return g_settings.voice_language; },
                       [](const Item &, int x) { g_settings.voice_language = x; }, 0));
    v.push_back(button(P_LANGUAGE, "Restart now",
                       "Starts the game again with these languages. Unsaved progress is lost.", "Restart", A_RESTART, 0));

    // Achievements (runtime/achievements.h): one row per achievement, its state where a button's text goes (Unlocked, or
    // how far along it is, or Locked); the description line says what it takes, and when it was unlocked. A does nothing.
    for (int i = 0; i < g_ach_count; i++) {
        Item it = button(P_ACHIEVEMENTS, g_ach_defs[i].name, g_ach_defs[i].desc, nullptr, A_NONE, i);
        it.label = [](const Item &row, int) -> const char * {
            static char buf[48];
            AchInfo in;
            ach_info(row.arg, &in);
            if (in.unlocked) return tr("Unlocked");
            if (in.target <= 1) return tr("Locked");
            snprintf(buf, sizeof buf, "%u / %u  (%u%%)", in.cur, in.target, in.cur * 100 / in.target);
            return buf;
        };
        it.desc_fn = [](const Item &row) -> const char * {
            static char buf[320];
            AchInfo in;
            ach_info(row.arg, &in);
            if (!in.def) return "";
            if (!in.unlocked || in.at <= 0) return tr(in.def->desc);
            char when[32] = "";
            time_t t = in.at;
            struct tm tmv;
#ifdef _WIN32
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            strftime(when, sizeof when, "%Y-%m-%d", &tmv);
            snprintf(buf, sizeof buf, tr("%s  Unlocked: %s"), tr(in.def->desc), when);
            return buf;
        };
        v.push_back(it);
    }

    // Accessibility > Colour vision first (runtime/colour_vision.h; applied at the present, at once), then the assists
    // (runtime/assists.c): applied at once, while playing
    v.push_back(choice(P_ACCESS, "Colour vision", k_cvd_desc[0], [](const Item &) { return COLOUR_VISION_COUNT; },
                       [](const Item &, int x) { return tr(k_cvd_name[x]); },
                       [](const Item &) {
                           int t = g_settings.colour_vision;
                           return t >= 0 && t < COLOUR_VISION_COUNT ? t : 0;
                       },
                       [](const Item &, int x) { g_settings.colour_vision = x; }, 0));
    v.back().desc_fn = [](const Item &) {
        int t = g_settings.colour_vision;
        return tr(k_cvd_desc[t >= 0 && t < COLOUR_VISION_COUNT ? t : 0]);
    };
    v.push_back(choice(P_ACCESS, "Correction strength",
                       "How strongly Colour vision shifts the colours. Lower it if the picture looks too changed.",
                       [](const Item &) { return N(k_cvd_strength); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_cvd_strength[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_cvd_strength, N(k_cvd_strength), g_settings.colour_vision_strength); },
                       [](const Item &, int x) { g_settings.colour_vision_strength = k_cvd_strength[x]; }, N(k_cvd_strength) - 1));
    static constexpr int k_text_size[] = TEXT_SIZE_CHOICES;
    v.push_back(choice(P_ACCESS, "Dialogue text size",
                       "Scales conversation and sign windows along with their text. 100% is the game's own.",
                       [](const Item &) { return N(k_text_size); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_text_size[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_text_size, N(k_text_size), (float)g_settings.text_size); },
                       [](const Item &, int x) { g_settings.text_size = k_text_size[x]; }, TEXT_SIZE_DEFAULT_INDEX));
    v.push_back(toggle(P_ACCESS, "God mode", "Link takes no damage.",
                       [](const Item &) { return (int)g_settings.god_mode; },
                       [](const Item &, int x) { g_settings.god_mode = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Health regeneration", "Slowly refills Link's hearts over time after taking damage.",
                       [](const Item &) { return (int)g_settings.health_regen; },
                       [](const Item &, int x) { g_settings.health_regen = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Enemy HP on screen",
                       "Shows the exact HP of enemies you fight even without the Champion's Tunic.",
                       [](const Item &) { return (int)g_settings.enemy_hp_numbers; },
                       [](const Item &, int x) { g_settings.enemy_hp_numbers = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Link health on screen", "Shows Link's exact numeric health (quarter-hearts) on screen during play.",
                       [](const Item &) { return (int)g_settings.show_health; },
                       [](const Item &, int x) { g_settings.show_health = x; }, 0));
#ifndef SW_METAL
    v.push_back(choice(P_ACCESS, "Enemy outlines", "Draws a line of this colour around every enemy you can see.",
                       [](const Item &) { return N(k_outline); }, [](const Item &, int x) { return tr(k_outline[x]); },
                       [](const Item &) { return g_settings.outline_enemies; },
                       [](const Item &, int x) { g_settings.outline_enemies = x; }, 0));
    v.push_back(choice(P_ACCESS, "Item outlines", "Draws a line of this colour around the things you can pick up: materials, food, insects and what enemies drop. Weapons on the ground have none.",
                       [](const Item &) { return N(k_outline); }, [](const Item &, int x) { return tr(k_outline[x]); },
                       [](const Item &) { return g_settings.outline_items; },
                       [](const Item &, int x) { g_settings.outline_items = x; }, 0));
    v.push_back(choice(P_ACCESS, "Outline thickness", "How thick the outlines of enemies and items are.",
                       [](const Item &) { return 8; },
                       [](const Item &, int x) {
                           static std::string str;
                           str = std::to_string(x + 1);
                           return str.c_str();
                       },
                       [](const Item &) { return g_settings.outline_width - 1; },
                       [](const Item &, int x) { g_settings.outline_width = x + 1; }, 2));
#endif
    v.push_back(toggle(P_ACCESS, "Early Sensor+", "Unlocks Sensor+ as soon as Link has the Sheikah Sensor, so Korok Sensor can find Koroks from the start.",
                       [](const Item &) { return (int)g_settings.sensor_plus_early; },
                       [](const Item &, int x) { g_settings.sensor_plus_early = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Korok Sensor", "Adds undiscovered Koroks as a Sensor+ target.",
                       [](const Item &) { return (int)g_settings.korok_sensor; },
                       [](const Item &, int x) { g_settings.korok_sensor = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Shrines with any sensor target", "While the Sheikah Sensor looks for something from the Compendium or for Koroks, it also reacts to shrines you haven't found. It points to the nearest one.",
                       [](const Item &) { return (int)g_settings.sensor_shrines_too; },
                       [](const Item &, int x) { g_settings.sensor_shrines_too = x; }, 0));
    v.push_back(toggle(P_ACCESS, "No fall damage", "Link takes no damage from falling.",
                       [](const Item &) { return (int)g_settings.no_fall_damage; },
                       [](const Item &, int x) { g_settings.no_fall_damage = x; }, 0));
    {
        static const char *const speed_names[] = {"50%", "75%", "100%", "125%", "150%", "200%"};
        static const int speeds[] = {50, 75, 100, 125, 150, 200};
        v.push_back(choice(P_ACCESS, "Game speed", "How fast the game runs in play. 100% is the game's own.",
                           [](const Item &) { return N(speed_names); }, [](const Item &, int x) { return tr(speed_names[x]); },
                           [](const Item &) {
                               int cur = g_settings.game_speed ? g_settings.game_speed : 100;
                               for (int i = 0; i < N(speeds); i++) if (speeds[i] == cur) return i;
                               return 2;
                           },
                           [](const Item &, int x) { g_settings.game_speed = speeds[x]; }, 2));
    }
    v.push_back(choice(P_ACCESS, "Perfect dodge window",
                       "How long after a side hop or backflip a hit counts as a perfect dodge. 100% is the game's own."
                       " Off: no perfect dodges and no Flurry Rush.",
                       [](const Item &) { return N(k_dodge_window); },
                       [](const Item &, int x) {
                           if (!k_dodge_window[x]) return tr("Off");
                           static std::string s;
                           s = pct(k_dodge_window[x]);
                           return s.c_str();
                       },
                       [](const Item &) {
                           return nearest(k_dodge_window, N(k_dodge_window), (float)g_settings.perfect_dodge_window);
                       },
                       [](const Item &, int x) { g_settings.perfect_dodge_window = k_dodge_window[x]; },
                       DODGE_WINDOW_DEFAULT));
    v.push_back(toggle(P_ACCESS, "No bullet time",
                       "Drawing the bow in the air, or off your shield, no longer slows time down.",
                       [](const Item &) { return (int)g_settings.no_bullet_time; },
                       [](const Item &, int x) { g_settings.no_bullet_time = x; }, 0));
    v.push_back(choice(P_ACCESS, "Perfect guard window",
                       "How long a parry or shield block counts as a perfect guard. 100% is the game's own.",
                       [](const Item &) { return N(k_guard_window); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_guard_window[x]);
                           return s.c_str();
                       },
                       [](const Item &) {
                           return nearest(k_guard_window, N(k_guard_window), (float)g_settings.perfect_guard_window);
                       },
                       [](const Item &, int x) { g_settings.perfect_guard_window = k_guard_window[x]; }, 0));
    v.push_back(toggle(P_ACCESS, "One-hit kill", "Enemies go down in one hit.",
                       [](const Item &) { return (int)g_settings.one_hit_kill; },
                       [](const Item &, int x) { g_settings.one_hit_kill = x; }, 0));
    for (int dealt = 0; dealt < 2; dealt++) {
        Item it = choice(P_ACCESS, dealt ? "Damage dealt" : "Damage taken",
                         dealt ? "How much damage enemies take. 100% is the game's own."
                               : "How much damage Link takes. 100% is the game's own.",
                         [](const Item &) { return N(k_damage); },
                         [](const Item &, int x) {
                             static std::string s;
                             s = pct(k_damage[x]);
                             return s.c_str();
                         },
                         nullptr, nullptr, DAMAGE_DEFAULT);
        it.arg = dealt;
        it.get = [](const Item &i) {
            return nearest(k_damage, N(k_damage), i.arg ? g_settings.damage_dealt : g_settings.damage_taken);
        };
        it.set = [](const Item &i, int x) { (i.arg ? g_settings.damage_dealt : g_settings.damage_taken) = k_damage[x]; };
        v.push_back(it);
    }
    v.push_back(toggle(P_ACCESS, "No enemy health regeneration",
                       "In Master Mode, enemies no longer get their health back over time.",
                       [](const Item &) { return (int)g_settings.no_enemy_regen; },
                       [](const Item &, int x) { g_settings.no_enemy_regen = x; }, 0));
    // Weapon wear (assists.c rt_life_cost): Fairy never wears out (what Unbreakable weapons was), Hylian is the game's
    v.push_back(choice(P_ACCESS, "Weapon wear", "How fast weapons, bows and shields wear out. Fairy: never. Hylian: the game's own.",
                       [](const Item &) { return N(k_wear); },
                       [](const Item &, int x) {
                           static char buf[4][64];
                           static int k;
                           char *b = buf[k++ & 3];
                           if (k_wear_name[x]) snprintf(b, sizeof buf[0], "%s (%s)", tr(k_wear_name[x]), k_wear_times[x]);
                           else snprintf(b, sizeof buf[0], "%s", k_wear_times[x]);
                           return (const char *)b;
                       },
                       [](const Item &) { return nearest(k_wear, N(k_wear), (float)g_settings.weapon_wear); },
                       [](const Item &, int x) {
                           g_settings.weapon_wear = k_wear[x];
                           g_settings.no_weapon_wear = k_wear[x] == 0;
                       },
                       7));
    v.push_back(toggle(P_ACCESS, "Infinite arrows", "Shooting a bow uses up no arrows. You still need one to shoot.",
                       [](const Item &) { return (int)g_settings.infinite_arrows; },
                       [](const Item &, int x) { g_settings.infinite_arrows = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Cooking great success",
                       "Every dish cooked at a cooking pot is a great success, with its bonus effect.",
                       [](const Item &) { return (int)g_settings.cook_great_success; },
                       [](const Item &, int x) { g_settings.cook_great_success = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Infinite stamina", "The stamina wheel never runs out.",
                       [](const Item &) { return (int)g_settings.infinite_stamina; },
                       [](const Item &, int x) { g_settings.infinite_stamina = x; }, 0));
    v.push_back(choice(P_ACCESS, "Stamina drain", "How fast stamina drains, except the bow in midair. 100% is the game's own.",
                       [](const Item &) { return N(k_damage); },
                       [](const Item &, int x) {
                           static std::string s;
                           s = pct(k_damage[x]);
                           return s.c_str();
                       },
                       [](const Item &) { return nearest(k_damage, N(k_damage), g_settings.stamina_drain); },
                       [](const Item &, int x) { g_settings.stamina_drain = k_damage[x]; }, DAMAGE_DEFAULT));
    v.push_back(toggle(P_ACCESS, "Toggle shield / focus (ZL)",
                       "Press ZL once in play to hold your shield or lock on; press ZL again to release.",
                       [](const Item &) { return (int)g_settings.toggle_zl; },
                       [](const Item &, int x) { g_settings.toggle_zl = x; }, 0));
    static const char *const guard_modes[] = {"On", "Off", "Hold"};
    const char *guard_mode_help = "On activates immediately. Off blocks the action. Hold requires 0.3 seconds.";
    v.push_back(choice(P_ACCESS, "Crouch while guarding", guard_mode_help,
                       [](const Item &) { return (int)GUARD_ACTION_COUNT; },
                       [](const Item &, int x) { return tr(guard_modes[x]); },
                       [](const Item &) { return g_settings.guard_crouch; },
                       [](const Item &, int x) { g_settings.guard_crouch = x; }, GUARD_ACTION_ON));
    v.push_back(choice(P_ACCESS, "Scope while guarding", guard_mode_help,
                       [](const Item &) { return (int)GUARD_ACTION_COUNT; },
                       [](const Item &, int x) { return tr(guard_modes[x]); },
                       [](const Item &) { return g_settings.guard_scope; },
                       [](const Item &, int x) { g_settings.guard_scope = x; }, GUARD_ACTION_ON));
    v.push_back(toggle(P_ACCESS, "Toggle bow aim (ZR)",
                       "Press ZR once in play to draw and hold your bow; press ZR again to shoot.",
                       [](const Item &) { return (int)g_settings.toggle_zr; },
                       [](const Item &, int x) { g_settings.toggle_zr = x; }, 0));
    v.push_back(toggle(P_ACCESS, "Toggle sprint",
                       "Press the sprint button once while moving and Link keeps sprinting until he stops or you press it "
                       "again. Not on horseback.",
                       [](const Item &) { return (int)g_settings.toggle_sprint; },
                       [](const Item &, int x) { g_settings.toggle_sprint = x; }, 0));
    {
        static const int k_text_sizes[] = {80, 90, 100, 110, 120, 130, 140, 150};
        v.push_back(choice(P_ACCESS, "Overlay text size", "Scale of the text and controls in this F1 overlay.",
                           [](const Item &) { return N(k_text_sizes); },
                           [](const Item &, int x) {
                               static std::string s;
                               s = pct(k_text_sizes[x]);
                               return s.c_str();
                           },
                           [](const Item &) { return nearest(k_text_sizes, N(k_text_sizes), (float)g_settings.menu_text_size); },
                           [](const Item &, int x) { g_settings.menu_text_size = k_text_sizes[x]; }, 2));
    }
    v.push_back(toggle(P_ACCESS, "Remember menu position",
                       "Keep the selected option and scroll position when reopening this F1 overlay.",
                       [](const Item &) { return (int)g_settings.menu_remember_pos; },
                       [](const Item &, int x) { g_settings.menu_remember_pos = x; }, 0));

}

// The game's table, extended (first opening, and again after a reboot reloads the game's own)
bool install(void) {
    uint64_t ent = rd64(OPT_ENTRIES);
    if (g_installed && ent == g_installed) return true;
    uint32_t count = rd32(OPT_COUNT), rows = rd32(OPT_ROWS);
    uint64_t order = rd64(OPT_ORDER);
    if (count != GAME_ENTRIES || !ent || !order || rows == 0 || rows > 32) {
        fprintf(stderr, "[options] unexpected option table (%u entries, %u rows): Savage Wind's pages left out\n",
                count, rows);
        g_installed = 0;
        return false;
    }
    ensure_items();
    g_entries.assign((const Entry *)(uintptr_t)ent, (const Entry *)(uintptr_t)ent + count);
    g_names.clear();
    g_names.reserve(g_items.size());
    for (size_t i = 0; i < g_items.size(); i++) g_names.push_back("sw_option_" + std::to_string(i));
    for (size_t i = 0; i < g_items.size(); i++) {
        const Item &it = g_items[i];
        uint32_t m = MSG_BASE + (uint32_t)i * 256;
        Entry e = {};
        e.name_vtbl = g_entries[0].name_vtbl;
        e.name = (uint64_t)(uintptr_t)g_names[i].c_str();
        e.kind = (uint32_t)it.kind;
        e.title = m + MSG_TITLE, e.desc = m + MSG_DESC;
        e.first_value = m + MSG_VALUE;
        e.last_value = m + MSG_VALUE + game_count(it) - 1;
        e.button_off = e.button_on = m + MSG_BUTTON;
        g_entries.push_back(e);
    }
    for (auto &o : g_order) o.clear();
    // the game's rows: camera and motion aiming ones on Controls; the voice language (Language has the voices) and the
    // VR goggles mode (no use on a PC screen) left out; the rest on Gameplay, amiibo too (the virtual reader: the
    // figure is chosen in Savage Wind's amiibo tab, runtime/amiibo.h)
    for (uint32_t r = 0; r < rows; r++) {
        uint32_t e = ((const uint32_t *)(uintptr_t)order)[r];
        if (e == GAME_VOICE_BUTTON || e == GAME_VOICE_LEVEL || e == GAME_VR) continue;
        bool camera = e == GAME_CAMERA_Y || e == GAME_CAMERA_X || e == GAME_GYRO || e == GAME_CAMERA_SENSITIVITY;
        g_order[camera ? P_CONTROLS : P_GAMEPLAY].push_back(e);
    }
    for (size_t i = 0; i < g_items.size(); i++) g_order[g_items[i].page].push_back(GAME_ENTRIES + (uint32_t)i);
    g_installed = (uint64_t)(uintptr_t)g_entries.data();
    wr64(OPT_ENTRIES, g_installed);
    wr32(OPT_COUNT, (uint32_t)g_entries.size());
    fprintf(stderr, "[options] Savage Wind's pages added to the Options screen (%zu entries)\n", g_items.size());
    return true;
}

const Item *item_of_index(uint32_t idx) {
    if (!g_installed || rd64(OPT_ENTRIES) != g_installed) return nullptr;
    if (idx < GAME_ENTRIES || idx >= GAME_ENTRIES + g_items.size()) return nullptr;
    return &g_items[idx - GAME_ENTRIES];
}
const Item *item_of_row(uint64_t row) { return row ? item_of_index(rd32(row + 0x50)) : nullptr; }

// Three rows plus the column header row. No guest object is enlarged and no shared archive is changed.
// The row band is the toggle part's own plate (Pa_Btn_00, hidden natively, drawn before both buttons): full width, bright
// while the row is selected. Under the button that is not selected, that part's box (a darkener) cancels the band
// shining through the semi-transparent native box, so that button keeps its base colour in a selected row.
struct TwoRow {
    uint64_t row, tog, band, disable, dark, box[2];
    float dark_x[2];
    int dark_col;  // the column the darkener sits under now (-1: not placed yet)
};
std::vector<TwoRow> g_two_rows;
uint64_t g_band_row;
int g_band_col;
uint64_t g_two_header;
int g_two_column;
uint64_t g_two_current;
bool g_two_focusing;
// Debug log of the two-button rows (SAVAGEWIND_ROW_SPIKE_LOG=1); every stderr line costs about 6 ms on Windows
bool two_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_ROW_SPIKE_LOG") != nullptr;
    return on;
}

bool is_binds_header(const Item *it) { return it && it->action == A_BINDS_HEADER; }
bool row_is_header(uint64_t row) { return row && (row == g_two_header || is_binds_header(item_of_row(row))); }
bool two_enabled(void) {
    return g_site.opt_two_redraw && g_site.opt_two_text && g_site.opt_two_help &&
           g_site.opt_two_pane_calc && g_game_version && !strcmp(g_game_version, "1.9.0") &&
           (!getenv("SAVAGEWIND_TWO_BUTTON_ROWS") || strcmp(getenv("SAVAGEWIND_TWO_BUTTON_ROWS"), "0"));
}
float two_header_scale(void) {
    const char *env = getenv("SAVAGEWIND_HEADER_SCALE");
    if (env && *env) {
        char *end = nullptr;
        float v = strtof(env, &end);
        if (end != env && isfinite(v) && v > 0.1f && v <= 4.f) return v;
    }
    return binding_row_header_scale;
}
bool two_candidate(uint64_t row) {
    const Item *it = item_of_row(row);
    if (g_cur_page != P_BINDS || !two_enabled() || !it) return false;
    if (is_binds_header(it)) return true;
    return it->action == A_BIND || it->action == A_FIXED;  // every binding row: label, keyboard/mouse button, controller button
}
bool two_ready(uint64_t row) {
    for (const auto &r : g_two_rows) if (r.row == row) return true;
    return false;
}
uint64_t two_call(uint64_t fn, uint64_t a = 0, uint64_t b = 0, uint64_t d = 0) {
    Cpu *c = kernel_current_cpu();
    if (!c) return 0;
    Cpu saved = *c;
    c->x[0] = a; c->x[1] = b; c->x[2] = d;
    guest_call(c, fn);
    uint64_t result = c->x[0];
    cpu_put_back(c, &saved);
    return result;
}
bool two_ptr(uint64_t p) { return p >= 0x7000000000ull && p < 0x7320000000ull; }
uint64_t two_pane(uint64_t root, const char *name, unsigned depth = 0) {
    if (!two_ptr(root) || depth > 16) return 0;
    if (!strncmp((const char *)(uintptr_t)(root + 0xb8), name, 40)) return root;
    uint64_t head = root + 0x20, link = rd64(head + 8);
    for (unsigned n = 0; n < 128 && two_ptr(link) && link != head; n++, link = rd64(link + 8))
        if (uint64_t p = two_pane(link - 8, name, depth + 1)) return p;
    return 0;
}
void two_float(uint64_t pane, unsigned field, float value) {
    *(float *)(uintptr_t)(pane + field) = value;
    // Pane::Calculate at opt_two_pane_calc consumes this bit, rebuilds +0x70,
    // then passes force=true to descendants. Never edit the cached world matrix.
    wr8(pane + 0x58, *(uint8_t *)(uintptr_t)(pane + 0x58) | 0x10);
}
struct TwoButtonPanes {
    uint64_t root, texts[2], frames[8], plate;
};
bool two_button_panes(uint64_t root, TwoButtonPanes &p) {
    p.root = root;
    const char *frames[] = {"N_Cursor_00", "B_Hit_00", "W_Base_00", "W_Base_01",
                            "W_BaseLine_02", "W_BaseLine_01", "W_Decide_00", "Window_00"};
    for (int i = 0; i < 2; i++)
        if (!(p.texts[i] = two_pane(root, i ? "T_Text_01" : "T_Text_00"))) return false;
    for (int i = 0; i < 8; i++)
        if (!(p.frames[i] = two_pane(root, frames[i]))) return false;
    return (p.plate = two_pane(root, "W_Base_02")) != 0;
}
void two_geometry(const TwoButtonPanes &p, BindingRowColumn col) {
    const auto layout = binding_row_layout();
    two_float(p.root, 0x30, col.center());
    two_float(p.root, 0x48, 1.f);
    // Resize native nine-slice frames, hit area and cursor together. Glyphs stay at native scale.
    for (uint64_t text : p.texts) {
        two_float(text, 0x48, 1.f);
        two_float(text, 0x4c, 1.f);
        two_float(text, 0x50, col.width - layout.text_inset);
    }
    for (int i = 0; i < 8; i++)
        two_float(p.frames[i], 0x50, col.width + (i == 7 ? layout.glow_extra : 0.f));
    // The part's own row plate is drawn over the first button's box when it is the second part, and is bright only while
    // its own button is the selected one: both are hidden, the toggle part's plate is the row band (two_band).
    wr8(p.plate + 0x58, *(uint8_t *)(uintptr_t)(p.plate + 0x58) & ~1u);
}
void two_header_geometry(const TwoButtonPanes &p, BindingRowColumn col, float scale) {
    two_float(p.root, 0x30, col.center());
    two_float(p.root, 0x48, 1.f);
    for (uint64_t text : p.texts) {
        two_float(text, 0x30, 0.f);
        two_float(text, 0x34, binding_row_header_y);
        two_float(text, 0x48, scale);
        two_float(text, 0x4c, scale);
        two_float(text, 0x50, col.width / scale);
    }
    for (uint64_t frame : p.frames)
        wr8(frame + 0x58, *(uint8_t *)(uintptr_t)(frame + 0x58) & ~1u);
    wr8(p.plate + 0x58, *(uint8_t *)(uintptr_t)(p.plate + 0x58) & ~1u);
}
// Window pane colours are materials: the white colour's alpha is the brightness (band, box). Seen at two places of the pane.
constexpr unsigned two_mat_alpha[2] = {0x16f, 0x207};
constexpr uint8_t two_band_selected = 0x10, two_band_faint = 0x02;  // the native values of a focused / unfocused plate
constexpr uint8_t two_dark_alpha = 0x92;   // the darkener under the other button (one value fits both columns' backdrop)
constexpr uint8_t two_hover_alpha = 0xde;  // pane alpha of the selected button's box: the band shows through a little
// The selected button's box is black natively; a little white (linear colour) in it lifts it a notch above the others.
constexpr unsigned two_mat_white[2] = {0x16c, 0x204};
constexpr uint8_t two_hover_tint = 0x06;
void two_alpha(uint64_t pane, uint8_t v) {
    for (unsigned o : two_mat_alpha) if (*(uint8_t *)(uintptr_t)(pane + o) != v) wr8(pane + o, v);
}
void two_tint(uint64_t pane, uint8_t v) {
    for (unsigned o : two_mat_white)
        for (unsigned i = 0; i < 3; i++)
            if (*(uint8_t *)(uintptr_t)(pane + o + i) != v) wr8(pane + o + i, v);
}
void two_show(uint64_t pane, bool on) {
    uint8_t f = *(uint8_t *)(uintptr_t)(pane + 0x58);
    if ((f & 1u) != (on ? 1u : 0u)) wr8(pane + 0x58, on ? f | 0x11u : (f & ~1u) | 0x10u);
}
void two_pane_alpha(uint64_t pane, uint8_t v) {
    if (*(uint8_t *)(uintptr_t)(pane + 0x59) == v) return;
    wr8(pane + 0x59, v);
    wr8(pane + 0x58, *(uint8_t *)(uintptr_t)(pane + 0x58) | 0x10u);
}
void two_band_row(TwoRow &r, bool selected, int col) {
    two_show(r.tog, true);
    two_show(r.band, true);
    two_alpha(r.band, selected ? two_band_selected : two_band_faint);
    two_show(r.disable, selected);
    if (selected) {
        int other = 1 - col;
        if (r.dark_col != other) {
            two_float(r.dark, 0x30, r.dark_x[other]);
            r.dark_col = other;
        }
        two_alpha(r.dark, two_dark_alpha);
    }
    for (int i = 0; i < 2; i++) {
        bool hover = selected && i == col;
        two_pane_alpha(r.box[i], hover ? two_hover_alpha : 0xff);
        two_tint(r.box[i], hover ? two_hover_tint : 0);
    }
}
// One row at a time is the selected one; the rest show the faint band. Also run every frame (two_band_refresh): the
// game redraws a row's parts when a binding changes.
void two_band(uint64_t selected, int col) {
    g_band_row = selected; g_band_col = col;
    for (auto &r : g_two_rows) two_band_row(r, r.row == selected, col);
}
// The native selection brackets are not clipped by the list: when the wheel scrolls the selected row out of view they
// would stay behind, floating over the title. So after a wheel scroll a selection outside the list moves to the nearest
// row inside it. (Rows are 50 apart; y is 150 for the first row at scroll 0, grows as the list scrolls down, and the list
// shows about y -305 .. 205 with the outer rows faded. A row the list no longer draws stops updating its y, so the selected
// row's position is carried along with the scroll offset from the last frame its y changed.)
void two_focus(uint64_t screen, uint64_t row, int col);
int g_wheel_frames;
struct SelTrack { uint64_t row; float raw_y, y, off; bool seen; } g_sel;
void two_wheel_scrolled(void) { g_wheel_frames = 6; }
void two_follow_wheel(uint64_t screen) {
    if (g_wheel_frames <= 0) return;
    g_wheel_frames--;
    uint64_t row = g_band_row;
    const int col = g_band_col < 0 ? 0 : g_band_col;
    if (!row || !two_ready(row)) return;
    auto hit_y = [&](uint64_t r) {
        uint64_t button = rd64(r + 0x20), hit = two_ptr(button) ? rd64(button + 0x60) : 0;
        return two_ptr(hit) ? *(float *)(uintptr_t)(hit + 0x8c) : NAN;
    };
    const float off = *(float *)(uintptr_t)(screen + 0x3628 + 0x2c), raw = hit_y(row);
    if (!isfinite(off) || !isfinite(raw)) return;
    if (g_sel.row != row || !g_sel.seen || raw != g_sel.raw_y) g_sel = {row, raw, raw, off, true};
    const float y = g_sel.y + (off - g_sel.off);
    if (y <= 205.f && y >= -305.f) return;
    uint64_t best = 0;
    float best_y = 0;
    for (const auto &r : g_two_rows) {
        if (r.row == row || row_is_header(r.row)) continue;
        const float ry = hit_y(r.row);
        if (!isfinite(ry) || ry > 150.f || ry < -250.f) continue;
        if (!best || (y > 205.f ? ry > best_y : ry < best_y)) best = r.row, best_y = ry;
    }
    if (best) two_focus(screen, best, col);
}
void two_band_refresh(uint64_t screen) {
    if (g_two_rows.empty() || rd64(g_two_rows[0].row) != screen) return;
    two_band(g_band_row, g_band_col);
    two_follow_wheel(screen);
}
uint64_t first_selectable_row(uint64_t screen) {
    if (!screen) return 0;
    uint32_t nrows = rd32(screen + g_site.opt_screen_rows);
    uint64_t rows = rd64(screen + g_site.opt_screen_rows + 8);
    if (!rows || !nrows || nrows > 64) return g_two_rows.empty() ? 0 : g_two_rows[0].row;
    uint32_t norder = g_site.opt_table ? rd32(OPT_ROWS) : 0;
    uint64_t order = g_site.opt_table ? rd64(OPT_ORDER) : 0;
    for (uint32_t oi = 0; oi < norder && oi < 64 && order; oi++) {
        uint32_t want = rd32(order + 4 * oi);
        if (is_binds_header(item_of_index(want))) continue;
        for (uint32_t ri = 0; ri < nrows; ri++) {
            uint64_t r = rd64(rows + 8 * ri);
            if (r && rd32(r + 0x50) == want) return r;
        }
    }
    for (uint32_t ri = 0; ri < nrows; ri++) {
        uint64_t r = rd64(rows + 8 * ri);
        if (r && !row_is_header(r)) return r;
    }
    return 0;
}
uint64_t row_active_control(uint64_t r) {
    if (!r) return 0;
    if (two_ready(r)) return rd64(r + (g_two_column ? 0x28 : 0x20));
    const Item *it = item_of_row(r);
    int kind = it ? it->kind : KIND_BUTTON;
    return rd64(r + (kind == KIND_TOGGLE ? 0x18 : kind == KIND_CHOICE ? 0x20 : 0x28));
}
void two_focus(uint64_t screen, uint64_t row, int col) {
    if (g_two_focusing) return;
    g_two_focusing = true;
    g_two_column = col; g_two_current = row;
    pc_cursor_options_focus(screen, row, col ? KIND_BUTTON : KIND_CHOICE);
    g_two_focusing = false;
}
void two_text(uint64_t layout, const char *pane, uint32_t id) {
    uint64_t name[] = {g_entries[0].name_vtbl, (uint64_t)(uintptr_t)pane};
    two_call(g_site.opt_two_text, layout, (uint64_t)(uintptr_t)name, id);
}
void hide_failed_header(uint64_t row) {
    uint64_t btn = rd64(row + 0x28);
    if (two_ptr(btn) && two_ptr(rd64(btn)) && two_ptr(rd64(rd64(btn) + 0x60)))
        two_call(rd64(rd64(btn) + 0x60), btn, 0);
    if (uint64_t root = rd64(row + 0x80); two_ptr(root))
        wr8(root + 0x58, *(uint8_t *)(uintptr_t)(root + 0x58) & ~1u);
    g_two_header = row;
}
// The scale that fits a row name before the keyboard button: widths are estimated per character (the game's font is
// proportional): narrow marks count less, kana / hanzi / hangul double, Thai combining marks nothing.
float label_fit(const char *text) {
    float w = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        unsigned cp = *p, n = 1;
        if (cp >= 0xf0) cp &= 0x07, n = 4;
        else if (cp >= 0xe0) cp &= 0x0f, n = 3;
        else if (cp >= 0xc0) cp &= 0x1f, n = 2;
        for (unsigned i = 1; i < n && p[i]; i++) cp = cp << 6 | (p[i] & 0x3f);
        p += n;
        if (cp == 0x0e31 || (cp >= 0x0e34 && cp <= 0x0e3a) || (cp >= 0x0e47 && cp <= 0x0e4e)) continue;
        const bool narrow = cp == ' ' || cp == '.' || cp == ',' || cp == ':' || cp == ';' || cp == '\'' || cp == '!' ||
                            cp == '|' || cp == 'i' || cp == 'l' || cp == '(' || cp == ')' || cp == '/' || cp == '-';
        w += cp >= 0x2e80 ? 2.f : narrow ? .55f : 1.f;
    }
    const float room = binding_row_layout().label_width / 9.7f;  // (9.7 layout units per average character)
    return w <= room ? 1.f : fmaxf(room / w, .62f);
}
// The label box (right edge fixed, text left-aligned); a name still too long shrinks to fit before the first button
void label_geometry(uint64_t title, const char *text) {
    const auto layout = binding_row_layout();
    const float fit = label_fit(text);
    two_float(title, 0x30, layout.label_right);
    two_float(title, 0x48, fit);
    two_float(title, 0x4c, fit);
    two_float(title, 0x50, layout.label_width / fit);  // (scaled about its centre: the box grows so its edges stay)
}
// The Reset row's button spans both columns (key and controller), like the rows above it
void wide_button(uint64_t row) {
    uint64_t button = rd64(row + 0x28);
    if (!two_ptr(button) || !two_ptr(rd64(button + 0x20))) return;
    uint64_t root = rd64(rd64(button + 0x20) + 0x18);
    TwoButtonPanes p;
    if (!two_ptr(root) || !two_button_panes(root, p)) return;
    const auto layout = binding_row_layout();
    const uint8_t plate = *(uint8_t *)(uintptr_t)(p.plate + 0x58);  // (the row's own band: stays)
    const BindingRowColumn span{layout.key.x, layout.pad.x + layout.pad.width - layout.key.x};
    // The band is a child of the button and would move with it: its offset takes the move back
    const float moved = *(float *)(uintptr_t)(root + 0x30) - span.center();
    if (fabsf(moved) > .01f) two_float(p.plate, 0x30, *(float *)(uintptr_t)(p.plate + 0x30) + moved);
    two_geometry(p, span);
    two_float(p.plate, 0x50, binding_row_plate_width);
    wr8(p.plate + 0x58, plate | 0x10);
    uint64_t row_layout = rd64(row + 0x10);
    uint64_t layout_root = two_ptr(row_layout) ? rd64(row_layout + 0x18) : 0;
    uint64_t title = two_ptr(layout_root) ? two_pane(layout_root, "T_Option_00") : 0;
    if (title) if (const Item *it = item_of_row(row)) label_geometry(title, tr(it->title));
}
bool two_configure(uint64_t row) {
    bool header = is_binds_header(item_of_row(row));
    if (header ? g_two_header == row : two_ready(row)) return true;
    if (!two_candidate(row) || !kernel_current_cpu()) {
        if (header && kernel_current_cpu()) hide_failed_header(row);
        return false;
    }
    uint64_t roots[2], buttons[2], arrows[4];
    TwoButtonPanes panes[2];
    const char *arrow_names[] = {"Pa_ArrowL_00", "Pa_ArrowR_00", "P_Arrow_00", "P_Arrow_01"};
    for (int col = 0; col < 2; col++) {
        buttons[col] = rd64(row + (col ? 0x28 : 0x20));
        if (!two_ptr(buttons[col]) || !two_ptr(rd64(buttons[col] + 0x20))) {
            if (header) hide_failed_header(row);
            return false;
        }
        roots[col] = rd64(rd64(buttons[col] + 0x20) + 0x18);
        if (!two_ptr(roots[col]) || !two_ptr(rd64(buttons[col] + 0x60)) || !two_button_panes(roots[col], panes[col])) {
            if (header) hide_failed_header(row);
            return false;
        }
    }
    for (int i = 0; i < 4; i++) {
        arrows[i] = two_pane(roots[0], arrow_names[i]);
        if (!arrows[i]) {
            if (header) hide_failed_header(row);
            return false;
        }
    }
    uint64_t row_layout = rd64(row + 0x10);
    uint64_t layout_root = two_ptr(row_layout) ? rd64(row_layout + 0x18) : 0;
    uint64_t title = two_ptr(layout_root) ? two_pane(layout_root, "T_Option_00") : 0;
    TwoRow band = {row, 0, 0, 0, 0, {panes[0].frames[2], panes[1].frames[2]}, {0, 0}, -1};
    if (!header && title) {
        band.tog = two_pane(layout_root, "Pa_Btn_00");
        band.band = two_pane(band.tog, "W_Base_02");
        band.disable = two_pane(band.tog, "N_Disable_00");
        band.dark = two_pane(band.disable, "W_Base_00");
        if (!band.band || !band.disable || !band.dark) title = 0;
    }
    if (!title) {
        if (header) hide_failed_header(row);
        return false;
    }
    // Validate all panes before the first mutation, leaving ordinary rows usable on failure.
    const auto layout = binding_row_layout();
    float hscale = header ? two_header_scale() : 1.f;
    for (int col = 0; col < 2; col++) {
        two_call(rd64(rd64(buttons[col]) + 0x60), buttons[col], header ? 0 : 1);
        wr8(roots[col] + 0x58, *(uint8_t *)(uintptr_t)(roots[col] + 0x58) | 1);
        const auto column = col ? layout.pad : layout.key;
        if (header) two_header_geometry(panes[col], column, hscale);
        else two_geometry(panes[col], column);
    }
    for (uint64_t arrow : arrows) wr8(arrow + 0x58, *(uint8_t *)(uintptr_t)(arrow + 0x58) & ~1u);
    if (header) {
        wr8(title + 0x58, *(uint8_t *)(uintptr_t)(title + 0x58) & ~1u);
        g_two_header = row;
    } else {
        if (const Item *it = item_of_row(row)) label_geometry(title, tr(it->title));
        // The toggle part: only its plate and its box stay (its other panes are hidden for good).
        float togx = *(float *)(uintptr_t)(band.tog + 0x30);
        for (uint64_t c = band.tog, n = 0; n < 2; n++) {
            uint64_t head = c + 0x20, link = rd64(head + 8);
            for (unsigned k = 0; k < 16 && two_ptr(link) && link != head; k++, link = rd64(link + 8)) {
                uint64_t child = link - 8;
                if (child == band.band || child == band.disable || child == band.dark) continue;
                wr8(child + 0x58, *(uint8_t *)(uintptr_t)(child + 0x58) & ~1u);
            }
            c = band.disable;
        }
        two_float(band.band, 0x50, binding_row_plate_width);
        band.dark_x[0] = layout.key.center() - togx;
        band.dark_x[1] = layout.pad.center() - togx;
        two_float(band.dark, 0x48, 1.f);
        two_float(band.dark, 0x4c, 1.f);
        two_float(band.dark, 0x34, 0.f);
        two_float(band.dark, 0x50, layout.key.width);
        two_float(band.dark, 0x54, *(float *)(uintptr_t)(panes[0].frames[2] + 0x54));
        for (int col = 0; col < 2; col++) wr8(panes[col].plate + 0x58, *(uint8_t *)(uintptr_t)(panes[col].plate + 0x58) & ~1u);
        g_two_rows.push_back(band);
        two_band_row(g_two_rows.back(), false, 0);
    }
    return true;
}

int clamp_value(const Item &it, int x) {
    int n = it.kind == KIND_CHOICE ? it.count(it) : 2;
    return x < 0 ? 0 : x >= n ? n - 1 : x;
}

void mark_all_rows(uint64_t screen) {
    if (!screen) return;
    int n = (int)rd32(screen + g_site.opt_screen_rows);
    uint64_t rows = rd64(screen + g_site.opt_screen_rows + 8);
    for (int i = 0; i < n && i < 64 && rows; i++)
        if (uint64_t r = rd64(rows + 8 * i)) g_dirty.push_back(r);
}

// Only the binding rows of these two slots (the one just bound and the one it swapped with): a page of ~55 rows
// redrawn one per frame took two seconds to show the new key
void mark_bind_rows(uint64_t screen, int slot, int other) {
    if (!screen) return;
    int n = (int)rd32(screen + g_site.opt_screen_rows);
    uint64_t rows = rd64(screen + g_site.opt_screen_rows + 8);
    for (int i = 0; i < n && i < 64 && rows; i++) {
        uint64_t r = rd64(rows + 8 * i);
        const Item *it = item_of_row(r);
        if (it && it->action == A_BIND && (it->arg == slot || it->arg == other)) g_dirty.push_back(r);
    }
}

uint64_t screen_by_id(uint32_t id) {
    uint64_t mgr = rd64(SCREEN_MGR);
    if (!mgr) return 0;
    uint32_t n = rd32(mgr + 0x28);
    uint64_t screens = rd64(mgr + 0x30);
    return screens && n > id ? rd64(screens + 8 * id) : 0;
}
uint64_t options_screen(void) { return screen_by_id(SCREEN_OPTIONS); }

std::u16string utf16(const char *s) {
    std::u16string o;
    for (const unsigned char *p = (const unsigned char *)s; p && *p;) {
        unsigned c = *p++;
        int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (n) c &= 0x3F >> n;
        for (int i = 0; i < n && (*p & 0xC0) == 0x80; i++) c = c << 6 | (*p++ & 0x3F);
        if (c >= 0x10000) {
            c -= 0x10000;
            o.push_back((char16_t)(0xD800 + (c >> 10)));
            o.push_back((char16_t)(0xDC00 + (c & 0x3FF)));
        } else {
            // (Ё / ё become Е / е, as in the game's own Russian text: its Caption_00 font, the option names', has
            // no glyph for them and left a gap)
            o.push_back((char16_t)(c == 0x401 ? 0x415 : c == 0x451 ? 0x435 : c));
        }
    }
    return o;
}

// A message for the game ({char16_t *, u32 length with the terminator} at out); id: its storage. colour: one of the
// game's message colours (its colour tag: 0x0e, group 0, tag 3, 2 bytes of colour; 0xffff back to the text's own).
// Right-to-left menus: the game draws text left to right, so it gets each line in visual order.
void put_text_coloured(uint32_t id, const char *s, uint64_t out, char16_t colour) {
    std::u16string &t = g_text[id];
    std::u16string n = utf16(ui_visual_order(s).c_str());
    if (id >= MSG_BASE && ((id - MSG_BASE) % 256 == MSG_TITLE || (id - MSG_BASE) % 256 == MSG_DESC))
        n = caption_text(n, language_booted_folder());
    static const char16_t tag[] = {0x0e, 0, 3, 2};  // (then the colour)
    if (colour != 0xffff) n = std::u16string(tag, 4) + colour + n + std::u16string(tag, 4) + (char16_t)0xffff;
    if (t != n) t = n;
    wr64(out, (uint64_t)(uintptr_t)t.c_str());
    wr32(out + 8, (uint32_t)t.size() + 1);
}

// ... in the text's own colour, or the game's grey
void put_text(uint32_t id, const char *s, uint64_t out, bool grey = false) {
    put_text_coloured(id, s, out, grey ? GREY : 0xffff);
}

// The quit question's answer (title menu and Options updates)
void quit_poll(void) {
    if (!g_quit_dialog) return;
    uint32_t a = rd32(DIALOG_ANSWER);
    if (a == 0 || a == 1) {
        wr32(DIALOG_ANSWER, DIALOG_NO_ANSWER);
        g_quit_dialog = 0;
        fprintf(stderr, "[options] quit: %s\n", a == 1 ? "start screen" : "desktop");
        settings_save();
        if (a == 1) {
            rt_request_reboot(2);  // (RT_REBOOT_TITLE: the start screen)
        } else {
            SDL_Event q = {};
            q.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&q);
        }
    } else if (screen_by_id(SCREEN_DIALOG) != g_quit_dialog) {  // (closed with B: the asking screen gets its input back)
        g_quit_dialog = 0;
        if (g_quit_owner && rd64(g_quit_owner + 0x38)) {
            uint64_t in = rd64(g_quit_owner + 0x38) + 0x38;
            wr32(in, rd32(in) | 2u);
        }
        if (g_quit_owner == options_screen()) mark_all_rows(g_quit_owner);  // (the pressed button looks pressed)
        g_quit_owner = 0;
    }
}

}  // namespace

// ---- The F1 menu (runtime/ui/menu.mm): the rows of these pages it has none of its own for, through the same Items, so
// both menus change a setting the same way (the game's Options screen gives way to the F1 menu: rt_pause_button)
static const char *const k_f1_gameplay[] = {"Start at Continue", "Continue after Game Over", "Minimum loading screen time", "Skip fast travel animation", "Skip cutscenes", "Dialogue text speed",
                                            "Keep crouch after camera",
                                            "Day/night cycle length", "Mirrored world", "Rain frequency", "Thunderstorm frequency",
                                            "Rain intensity", "Champion staged recharge", "Quick inventory sorting",
                                            "Quick inventory dropping", "Quick replacement from chests",
                                            "Quick replacement from ground", "Equip Set", "Show Equipment Durability",
                                            "Show the map completion rate", "Discord Rich Presence", "Save high-res Camera photos",
                                            "Default compendium pictures", "Achievements", "Achievement rewards", "Autosave after an achievement",
                                            "Report to RecompLauncher", "Pause achievements when cheats are used",
                                            "Achievement popup style", "Achievement progress popups",
                                            "Manual achievement reward claim"};
// (not the stick dead zones: runtime/ui/menu.mm draws them as 1% sliders, and a second row of the same name is an
// ImGui ID conflict, #1337)
static const char *const k_f1_controls[] = {"Button icons", "Prompts follow action bindings",
                                            "Menus wrap around", "Guide button opens menu",
                                            "Input source", "Right stick rotation",
                                            "Right stick menu debounce", "Motion source", "Active motion device",
                                            "Motion sensitivity", "Vertical motion sensitivity", "Invert motion",
                                            "Lean to turn", "Shrine keyboard gyro", "Shrine mouse drag",
                                            "Shrine stick tilt speed", "Invert shrine stick tilt"};
static const char *const k_f1_confirm[] = {"Confirm button"};
static const char *const k_f1_access[] = {"Colour vision", "Correction strength", "Dialogue text size"};
// (the assists: every player's, so the Gameplay page and not Cheats, which is developer mode only)
static const char *const k_f1_assists[] = {"God mode", "Health regeneration", "No fall damage", "Enemy HP on screen",
                                           "Link health on screen", "Damage taken", "Infinite stamina", "Stamina drain",
                                           "One-hit kill", "Damage dealt", "No enemy health regeneration", "Weapon wear",
                                           "Infinite arrows", "Cooking great success", "Game speed",
                                           "Perfect dodge window", "No bullet time", "Perfect guard window", "Early Sensor+",
                                           "Korok Sensor", "Shrines with any sensor target", "Enemy outlines",
                                           "Item outlines", "Outline thickness"};

static void f1_item_row(const Item &it) {
    const char *desc = it.desc_fn ? it.desc_fn(it) : it.desc;
    if (it.kind == KIND_TOGGLE) {
        if (it.value_off && it.value_off(it, 0)) return;
        bool v = it.get(it) != 0;
        if (opt_toggle(it.title, &v, it.def != 0, desc)) it.set(it, v), settings_save();
    } else if (it.kind == KIND_CHOICE) {
        int n = it.count(it), v = it.get(it);
        if (n <= 0) return;
        std::vector<std::string> text((size_t)n);
        for (int i = 0; i < n; i++) text[(size_t)i] = it.label(it, i);
        std::vector<const char *> names((size_t)n);
        for (int i = 0; i < n; i++) names[(size_t)i] = text[(size_t)i].c_str();
        bool changed;
        if (it.value_off) {
            std::unique_ptr<bool[]> avail(new bool[(size_t)n]);
            for (int i = 0; i < n; i++) avail[(size_t)i] = !it.value_off(it, i);
            int shown = -1;
            changed = opt_choice_avail(it.title, &v, &shown, names.data(), avail.get(), n, it.def, desc, it.wrap);
        } else {
            changed = opt_choice_item(it.title, &v, names.data(), n, it.def, desc, it.wrap, true);
        }
        if (changed) it.set(it, v), settings_save();
    } else if (it.label) {  // (a button row that only shows a state: Active motion device)
        opt_action(it.title, it.label(it, 0), desc, false);
    }
}

// which: 0 Gameplay, 1 Controls, 2 Accessibility (colour vision), 3 Accessibility (the assists), 4 Controls' first row
void game_items_f1_rows(int which) {
    ensure_items();
    const char *const *titles = which == 0   ? k_f1_gameplay
                                : which == 1 ? k_f1_controls
                                : which == 2 ? k_f1_access
                                : which == 4 ? k_f1_confirm
                                             : k_f1_assists;
    size_t n = which == 0   ? std::size(k_f1_gameplay)
               : which == 1 ? std::size(k_f1_controls)
               : which == 2 ? std::size(k_f1_access)
               : which == 4 ? std::size(k_f1_confirm)
                            : std::size(k_f1_assists);
    int page = which == 0 ? P_GAMEPLAY : which == 1 || which == 4 ? P_CONTROLS : P_ACCESS;
    for (size_t t = 0; t < n; t++)  // (in this list's order)
        for (const Item &it : g_items)
            if (it.page == page && !strcmp(it.title, titles[t])) { f1_item_row(it); break; }
}

// Why FSR 4 is greyed: the real reason, not only the card (AMD has no library for Linux, #1984)
extern "C" const char *fsr4_why_not(void) {
    int s = fsr4_state();
    return s == FSR4_OK ? "(coming soon)" : s == FSR4_NOT_AMD ? "(AMD Radeon only)"
         : s == FSR4_NO_LIBRARY ? "(AMD library missing)" : "(not on this GPU)";
}

// The game gets no A while the Achievements page is up (runtime/hle/input.c): A on a row would move the cursor onto
// its button, and the achievements' rows only show what they say
extern "C" bool game_options_hold_a(void) {
    return g_installed && g_cur_page == P_ACHIEVEMENTS && options_screen();
}

// The game gets no input while a binding capture runs, and briefly after it (the pressed button is still down)
extern "C" bool game_options_input_hold(void) {
    int d, s, ms;
    return bind_capture_active(&d, &s, &ms) || std::chrono::steady_clock::now() < g_hold_until;
}

// The Achievements page's rows as on Steam: the unlocked ones first (the latest on top), then the rest by how far
// along they are; ties keep the table's order (easiest first)
void ach_order(std::vector<uint32_t> &o) {
    auto key = [](uint32_t e, AchInfo *in, double *frac) {
        ach_info(g_items[e - GAME_ENTRIES].arg, in);
        *frac = in->target ? (double)in->cur / in->target : 0;
    };
    std::sort(o.begin(), o.end());  // (the table's order first: entries are in it)
    std::stable_sort(o.begin(), o.end(), [&](uint32_t a, uint32_t b) {
        AchInfo ia, ib;
        double fa, fb;
        key(a, &ia, &fa), key(b, &ib, &fb);
        if (ia.unlocked != ib.unlocked) return ia.unlocked;
        if (ia.unlocked) return ia.at > ib.at;
        return fa > fb;
    });
}

// createRows: the row list of the page to show
extern "C" void rt_opt_rows(void) {
    if (!install()) return;
    int page = g_switching ? g_next_page : P_MAIN;
    g_switching = false;
    if (page == P_ACHIEVEMENTS) ach_order(g_order[page]);
    std::vector<uint32_t> &o = g_order[page];
    g_shown.assign(g_items.size(), -1);
    if (page == P_COLOUR) g_nluts = color_lut_list();  // (files the player added since the last opening)
    for (size_t i = 0; i < g_items.size(); i++) {  // (how many window sizes there are depends on the display)
        Entry &e = g_entries[GAME_ENTRIES + i];
        if (g_items[i].kind == KIND_CHOICE) e.last_value = e.first_value + game_count(g_items[i]) - 1;
    }
    const uint32_t *order_data = o.data();
    uint32_t order_count = (uint32_t)o.size();
    if (page == P_BINDS && order_count > 0 && !two_enabled() && is_binds_header(item_of_index(order_data[0]))) {
        order_data++;
        order_count--;
    }
    wr64(OPT_ORDER, (uint64_t)(uintptr_t)order_data);
    wr32(OPT_ROWS, order_count);
    pc_cursor_options_page_changed();
    g_cur_page = page;
    g_reopen = false;
    g_dirty.clear();
    g_two_rows.clear(); g_two_header = 0; g_two_column = 0; g_two_current = 0;
}

// Called only by the strict optional hook group. Other pages use their original instructions.
extern "C" int rt_opt_two_column(uint64_t row) { return two_ready(row) ? g_two_column : -1; }
extern "C" uint64_t rt_opt_two_control(uint64_t row) {
    if (row_is_header(row)) {
        uint64_t screen = rd64(row);
        uint64_t first = first_selectable_row(screen);
        if (first && screen) {
            g_two_current = first;
            wr64(screen + 0x36c8, first);
        }
        return row_active_control(first);
    }
    return two_ready(row) ? rd64(row + (g_two_column ? 0x28 : 0x20)) : 0;
}
extern "C" int rt_opt_two_row_state(uint64_t row) {
    if (row_is_header(row)) {
        for (unsigned offset : {0x18u, 0x20u, 0x28u})
            if (uint64_t button = rd64(row + offset); two_ptr(button))
                *(uint16_t *)(uintptr_t)(button + 0x3a) &= ~4u;
        return 1;
    }
    if (!two_ready(row)) return 0;
    for (unsigned offset : {0x20u, 0x28u}) {
        uint64_t button = rd64(row + offset);
        *(uint16_t *)(uintptr_t)(button + 0x3a) |= 4; // both behave as confirmable ordinary controls
    }
    return 1;
}
extern "C" void rt_opt_wheel_scrolled(void) { two_wheel_scrolled(); }
extern "C" int rt_opt_two_redraw(uint64_t row) {
    if (g_cur_page == P_BINDS && two_enabled()) {
        const Item *it = item_of_row(row);
        if (it && it->action == A_RESET_BINDS) wide_button(row);
    }
    if (!two_configure(row)) return 0;
    uint32_t msg = MSG_BASE + (rd32(row + 0x50) - GAME_ENTRIES) * 256;
    for (int col = 0; col < 2; col++) {
        uint64_t layout = rd64(rd64(row + (col ? 0x28 : 0x20)) + 0x20);
        two_text(layout, "T_Text_00", msg + (col ? MSG_PAD : MSG_KEY));
        two_text(layout, "T_Text_01", msg + (col ? MSG_PAD : MSG_KEY));
    }
    rt_opt_two_row_state(row);
    return 1;
}
extern "C" int rt_opt_decide(uint64_t row);
extern "C" int rt_opt_pointer_kind(uint64_t row);
extern "C" int rt_opt_two_callback(uint64_t screen, uint64_t button, int which) {
    if (g_two_header && rd64(g_two_header) == screen) {
        for (unsigned off : {0x18u, 0x20u, 0x28u}) {
            if (button && button == rd64(g_two_header + off)) {
                if (which == 0) {
                    if (uint64_t first = first_selectable_row(screen)) {
                        if (two_ready(first)) two_focus(screen, first, g_two_column);
                        else if (int k = rt_opt_pointer_kind(first); k >= 0)
                            pc_cursor_options_focus(screen, first, (unsigned)k);
                    }
                }
                return 1;
            }
        }
    }
    for (const auto &r : g_two_rows) {
        uint64_t row = r.row;
        if (rd64(row) != screen) continue;
        int col = button == rd64(row + 0x20) ? 0 : button == rd64(row + 0x28) ? 1 : -1;
        if (col < 0) continue;
        if (which == 0) {
            // Up/down keeps the selected device. Mouse focus sets current row first below.
            int want = !g_two_current || g_two_current == row ? col : g_two_column;
            g_two_column = want; g_two_current = row;
            wr64(screen + 0x36c8, row);
            two_call(g_site.opt_two_help, row);
            two_band(row, want);
            if (want != col) two_focus(screen, row, want);
            if (two_log()) fprintf(stderr, "[row-spike] select row %llx column %d\n", (unsigned long long)row, want);
        } else if (which == 1) rt_opt_two_row_state(row);
        else if (which == 2) {
            uint32_t action = rd32(screen + 0x36c0);
            wr32(screen + 0x36c0, 0); // this callback is the native control's confirmed event
            rt_opt_decide(row);
            wr32(screen + 0x36c0, action);
        }
        return 1;
    }
    if (which == 0 && !g_two_rows.empty() && rd64(g_two_rows[0].row) == screen) two_band(0, 0);  // (another row: Reset)
    return 0;
}
extern "C" void rt_opt_two_pointer(uint64_t row, unsigned kind) {
    if (two_ready(row)) g_two_current = row, g_two_column = kind == KIND_BUTTON;
}
extern "C" void rt_opt_two_horizontal(uint64_t screen, unsigned action) {
    uint64_t row = rd64(screen + 0x36c8);
    if (row_is_header(row)) {
        if (uint64_t first = first_selectable_row(screen); two_ready(first))
            two_focus(screen, first, action == 2);
        wr32(screen + 0x36c0, 3);
        return;
    }
    if (!two_ready(row)) return;
    two_focus(screen, row, action == 2);
    wr32(screen + 0x36c0, 3); // movement is never confirmation or a value change
}

// Row init: the flag type of an entry (0 bool, 1 s32); -1: the game's own entry
// The installed entries are a host vector, not guest-heap pointers.
extern "C" int rt_opt_pointer_kind(uint64_t row) {
    if(!g_installed||rd64(OPT_ENTRIES)!=g_installed||!row||game_options_input_hold()||row_is_header(row))return -1;
    uint32_t index=rd32(row+0x50);
    return index<g_entries.size()?(int)g_entries[index].kind:-1;
}

extern "C" int rt_opt_flag_type(uint64_t entry) {
    if (!g_installed || entry < g_installed) return -1;
    const Item *it = item_of_index((uint32_t)((entry - g_installed) / sizeof(Entry)));
    return it ? (it->kind == KIND_CHOICE ? 1 : 0) : -1;
}

extern "C" int rt_opt_read(uint64_t row) {
    const Item *it = item_of_row(row);
    if (!it) return 0;
    if (it->kind == KIND_BUTTON) {
        // +0x64 not 0: the row's redraw (opt_row_redraw) turns its button off, as the game's own unavailable ones -
        // the achievements' rows, which only show what they say: A on them does nothing (no sound, no press)
        wr8(row + 0x64, it->action == A_NONE);
        return 1;
    }
    size_t idx = (size_t)(it - g_items.data());
    int x = clamp_value(*it, idx < g_shown.size() && g_shown[idx] >= 0 ? g_shown[idx] : it->get(*it));
    wr8(row + 0x54, x != 0);
    wr32(row + 0x58, (uint32_t)(x + (it->kind == KIND_CHOICE && it->wrap)));
    wr32(row + 0x5c, (uint32_t)(game_count(*it) - 1));
    wr32(row + 0x60, 0);
    return 1;
}

extern "C" int rt_opt_store(uint64_t row) {
    const Item *it = item_of_row(row);
    if (!it) return game_opt_row(row, false), 0;  // (one of the game's own)
    size_t idx = (size_t)(it - g_items.data());
    bool past_end = false;
    if (it->kind == KIND_TOGGLE) {
        int x = rd32(row + 0x54) & 0xff ? 1 : 0;
        if (it->value_off && it->value_off(*it, x)) {  // (greyed: not stored, the row back on the stored value - ray tracing in game, #1363)
            wr8(row + 0x54, it->get(*it) != 0);
            g_dirty.push_back(row);
            return 1;
        }
        it->set(*it, x);
    } else if (it->kind == KIND_CHOICE) {
        int g = (int)rd32(row + 0x58), gn = game_count(*it);
        g = g < 0 ? 0 : g >= gn ? gn - 1 : g;
        past_end = it->wrap && (g == 0 || g == gn - 1);
        int x = clamp_value(*it, game_value(*it, g));
        if (past_end) wr32(row + 0x58, (uint32_t)(x + 1));  // (the row's next step goes on from there)
        bool off = it->value_off && it->value_off(*it, x);  // (shown, not stored)
        if (idx < g_shown.size()) g_shown[idx] = off ? x : -1;
        if (!off) it->set(*it, x);
        if (getenv("SAVAGEWIND_LOG_OPTIONS"))  // (tests: when each value is stored)
            fprintf(stderr, "[options] %s = %d at %.3f s\n", it->title, x, SDL_GetTicksNS() / 1e9);
    }
    if (it->kind != KIND_BUTTON) settings_save();
    // (the sizes offered follow Fullscreen, texts and Upscaler mode's values the upscaler; Colour: the preset sets the
    // sliders, they the preset). A value kept on show because it couldn't be picked goes once it can (Upscaler mode
    // after Off: the mode stored, not the Off shown).
    if (it->page == P_VIDEO || it->page == P_VIDEO_ADV || it->page == P_HDR || it->page == P_COLOUR ||
        !strcmp(it->title, "DualSense speaker")) {  // (the row under it stands at the mode's own value)
        for (size_t i = 0; i < g_items.size() && i < g_shown.size(); i++) {
            const Item &o = g_items[i];
            // The mode row's values depend on the upscaler (Off is one grey value; DLSS adds DLAA). A highlight
            // kept from the previous list would stay grey and the arrows would not move onto a real preset.
            if (!strcmp(it->title, "Upscaler") && !strcmp(o.title, "Upscaler mode")) g_shown[i] = -1;
            else if (g_shown[i] >= 0 && (!o.value_off || !o.value_off(o, g_shown[i]))) g_shown[i] = -1;
            if (o.kind == KIND_CHOICE) {
                Entry &e = g_entries[GAME_ENTRIES + i];
                e.last_value = e.first_value + game_count(o) - 1;
            }
        }
        mark_all_rows(rd64(row));
    }
    if (past_end) g_dirty.push_back(row);                // (first: the row shows the value at the other end)
    else if ((it->page == P_ACCESS || it->page == P_CONTROLS) && it->desc_fn) g_dirty.push_back(row);  // (Colour vision: the text names the type; Confirm button's says what is in use)
    return 1;
}

extern "C" int rt_opt_reset(uint64_t row) {
    const Item *it = item_of_row(row);
    if (!it) return game_opt_row(row, true), 0;  // (one of the game's own)
    size_t idx = (size_t)(it - g_items.data());
    if (idx < g_shown.size()) g_shown[idx] = -1;
    if (it->reset) it->reset(*it);
    else if (it->kind != KIND_BUTTON) it->set(*it, it->def);
    else if (it->action == A_BIND) bind_reset_slot(it->arg);
    else if (it->action == A_RESET_BINDS) bind_reset(BIND_DEV_KEY), bind_reset(BIND_DEV_PAD), act_reset();
    settings_save();
    return 1;
}

// Message w21 into out ({char16_t *, u32 length with the terminator}); 0: the game's own message
extern "C" int rt_opt_msg(uint32_t id, uint64_t out) {
    if (id < MSG_BASE || !g_installed) return 0;
    uint32_t i = (id - MSG_BASE) / 256, part = (id - MSG_BASE) % 256;
    const Item *it = item_of_index(GAME_ENTRIES + i);
    if (!it) return 0;
    const char *s = "";
    bool grey = false;
    if (part == MSG_TITLE) {
        const char *title = it->title;
        // Probe fixture only: exercise long labels without changing the actions being captured.
        if (g_cur_page == P_BINDS && it->action == A_BIND && getenv("SAVAGEWIND_TWO_BUTTON_LABEL_TEST")) {
            if (it->arg == BIND_ACTION) title = "Guard / lock on";
            if (it->arg == BIND_ACTION + 2) title = "Use rune";  // (test fixture, not shown) i18n-skip
            if (it->arg == BIND_ACTION + 3) title = "Master Cycle jump";  // (test fixture, not shown) i18n-skip
        }
        s = tr(title);
    }
    else if (part == MSG_DESC) s = it->desc_fn ? it->desc_fn(*it) : tr(it->desc);
    else if (part == MSG_BUTTON && it->page == P_ACHIEVEMENTS) {  // (an achievement's state: red until unlocked, then green)
        AchInfo in;
        ach_info(it->arg, &in);
        put_text_coloured(id, it->label(*it, -1), out, in.unlocked ? GREEN : RED);
        return 1;
    }
    else if (part == MSG_KEY || part == MSG_PAD) {
        bool key = part == MSG_KEY;
        if (is_binds_header(it)) {
            s = tr(key ? "Keyboard/Mouse" : "Controller");
        } else if (it->action == A_FIXED) {
            grey = true;
            s = key ? tr(bind_key_label(it->arg ? SDL_SCANCODE_F2 : SDL_SCANCODE_ESCAPE)) : "-";
        } else {
            int dev, slot, ms;
            bool capture = bind_capture_active(&dev, &slot, &ms) && slot == it->arg &&
                           dev == (key ? BIND_DEV_KEY : BIND_DEV_PAD);
            if (!key && !slot_has_pad(it->arg)) s = tr("Stick"), grey = true;  // (keys only: a stick direction)
            else s = capture ? tr(key ? "Press a key..." : "Press a button...") :
                              key ? slot_key_text(it->arg) : slot_pad_text(it->arg);
        }
    }
    else if (part == MSG_BUTTON) {
        s = it->button ? tr(it->button) : it->label ? it->label(*it, -1) : "";
        grey = it->kind == KIND_BUTTON && it->value_off && it->value_off(*it, 0);  // (a button that can't be used)
    }
    else if (part >= MSG_VALUE && it->kind == KIND_CHOICE && (int)(part - MSG_VALUE) < game_count(*it)) {
        int v = game_value(*it, (int)(part - MSG_VALUE));
        s = it->label(*it, v);
        grey = it->value_off && it->value_off(*it, v);
    }
    put_text(id, s, out, grey);
    return 1;
}

// A on a row: 0 the game's handling, 1 close the screen (page change), 2 handled, 3 ask whether to quit
extern "C" int rt_opt_decide(uint64_t row) {
    const Item *it = item_of_row(row);
    if (!it || it->kind != KIND_BUTTON) return 0;
    if (it->value_off && it->value_off(*it, 0)) return 2;  // (a button that can't be used: HDR off, Save preset)
    int d, s, ms;
    switch (it->action) {
    case A_SIZE_LIST:
        g_size_row = row;
        menu_size_list_open();
        return 2;
    case A_PAGE:
        if (bind_capture_active(&d, &s, &ms)) return 2;
        g_next_page = it->arg;
        g_reopen = g_switching = true;
        return 1;
    case A_FIXED:
        return 2;
    case A_BIND:
        if (two_ready(row) && rd32(rd64(row) + 0x36c0) != 0) return 2;
        if (two_ready(row) && g_two_column && !slot_has_pad(it->arg)) return 2;  // (no controller side to bind)
        bind_capture_begin(two_ready(row) ? (g_two_column ? BIND_DEV_PAD : BIND_DEV_KEY) : BIND_DEV_ANY, it->arg);
        cap_slot_was = it->arg;
        if (two_ready(row) && two_log()) fprintf(stderr, "[row-spike] capture slot %d device %s\n", it->arg,
                                   g_two_column ? "pad" : "key");
        g_cap_row = row;
        g_dirty.push_back(row);
        return 2;
    case A_RESET_BINDS:
        bind_reset(BIND_DEV_KEY);
        bind_reset(BIND_DEV_PAD);
        act_reset();
        settings_save();
        mark_all_rows(rd64(row));
        return 2;
    case A_RESTART:
        if (language_pending()) {
            settings_save();
            rt_request_reboot(1);
        }
        return 2;
    case A_SAVE_HDR_LOOK: {
        if (g_settings.hdr == HDR_OFF) return 2;  // (the HDR group is greyed while HDR is Off)
        int s = g_settings.hdr_preset >= 1 && g_settings.hdr_preset <= 3 ? g_settings.hdr_preset : 1;
        hdr_look_store(s);
        settings_save();
        mark_all_rows(rd64(row));
        return 2;
    }
    case A_RESET_LIGHTS:
        light_colour_reset(-1);
        settings_save();
        mark_all_rows(rd64(row));
        return 2;
    case A_CHOOSE_QUALITY:
        menu_open_page(0);  // (Video in the F1 menu: its button, and its result with Undo)
        return 2;
    case A_QUIT:
        return 3;
    case A_REPORT: {  // (runtime/problem_report.c) made in the data folder; no file manager over the game
        snprintf(g_report_dir, sizeof g_report_dir, "%s", problem_report_make());
        return 2;
    }
    }
    return 2;
}

// A row's value as its text (ui/auto_quality_ui.mm); false: no row has that title
extern "C" bool game_options_value(const char *title, char *out, size_t size) {
    ensure_items();
    for (const Item &it : g_items) {
        if (it.kind == KIND_BUTTON || !it.title || strcmp(it.title, title)) continue;
        const int v = it.get(it);
        snprintf(out, size, "%s", it.kind == KIND_TOGGLE ? tr(v ? "On" : "Off") : it.label(it, v));
        return true;
    }
    return false;
}

// Window size's list (menu.mm, render thread): a size was picked, the row shows it
extern "C" void game_options_size_picked(void) { g_size_redraw = true; }

// Options update: a binding capture that ended redraws the page's rows (a conflict swaps two inputs)
extern "C" uint64_t rt_opt_tick(uint64_t screen) {
    if (g_quit_dialog) {  // (the quit question is up: 1 skips the screen's update, whose dialog handling takes answers)
        quit_poll();
        if (g_quit_dialog) return 1;
    }
    int d, s, ms;
    if (g_cap_row && bind_capture_active(&d, &s, &ms)) cap_slot_was = s;
    if (g_cap_row && !bind_capture_active(&d, &s, &ms)) {
        g_cap_row = 0;
        g_hold_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
        settings_save();
        int rd, rs, other, serial;
        bind_last_result(&rd, &rs, &other, &serial);
        mark_bind_rows(screen, cap_slot_was, other);
    }
    if (g_size_redraw.exchange(false) && g_size_row) g_dirty.push_back(g_size_row);
    if (!game_options_input_hold() && !menu_size_list_up()) pc_cursor_options_tick(screen);  // (the list has the pointer)
    two_band_refresh(screen);
    if (g_dirty.empty()) return 0;
    uint64_t r = g_dirty.back();
    g_dirty.pop_back();
    // (the redraw shows the row's own value: read it again, for values set from another row - Colour's preset)
    if (const Item *it = item_of_row(r); it && it->kind != KIND_BUTTON) rt_opt_read(r);
    if (getenv("SAVAGEWIND_LOG_OPTIONS")) {
        const Item *it = item_of_row(r);
        fprintf(stderr, "[options] redraw %s value %u (%zu left)\n", it ? it->title : "?", rd32(r + 0x58), g_dirty.size());
    }
    return r;
}

// B: from one of these pages back to the first one
extern "C" void rt_opt_back(void) {
    bind_capture_cancel();
    g_cap_row = 0;
    bool direct = g_ach_direct && g_cur_page == P_ACHIEVEMENTS;
    g_ach_direct = false;
    if (g_installed && g_cur_page != P_MAIN && !direct) {
        g_next_page = g_cur_page == P_VIDEO_ADV ? P_VIDEO : g_cur_page == P_HDR ? P_VIDEO_ADV : g_cur_page == P_HUD ? P_GAMEPLAY : P_MAIN;
        g_reopen = g_switching = true;
    } else {  // (it closes: the next opening is on the first page, unless a button asks for another)
        g_reopen = g_switching = false;
        g_cur_page = P_MAIN;
    }
}

// The title menu's Downloadable Content button (id 0x6d) is gone until Savage Wind has DLC: its eShop button opened the
// shop applet, which isn't there, and the game waited for it forever (issue #19). Two parts, both through the game's
// own means, so the menu behaves as it does when the game itself leaves buttons out (no save: no Continue):
//  - which buttons the cursor can reach: the menu enables them at its start from static lists {u32 count, ids} (one
//    per menu variant, in main's .bss, filled by a static constructor). The ones that hold 0x6d hold it last, so
//    their count goes down by one, once the module's static constructors have run (rt_title_menu_prepare, called from
//    runtime/main.c; the lists are found by their contents: title menu ids 0x69..0x6f, ascending).
//  - what is drawn: the menu shows its buttons (the panes Pa_SaveFile_00..05) through the frame it sets on its
//    button-count animation (Title_00_BtnNum), whose visibility curves show Quit and Downloadable Content
//    (Pa_SaveFile_03 / _04) together in every frame. That animation's data, in the loaded layout archive, gets
//    Pa_SaveFile_04's visibility keys set to hidden (title_hide_dlc, on every update: the archive is loaded again with
//    the title screen; the animation's handle is at the Options state field - 0x24 in 1.8.2 and 1.9.0, its pai1 block
//    at handle + 0x18).
// It was the menu's last button, so there is no gap.
// With downloadable content set up the button opens the game's own list of the packs (no eShop): once the game mounts
// an add-on content (rt_title_menu_dlc, from runtime/services/fs.c) the lists get it back and the pane is left alone.
const uint32_t TITLE_DLC_BUTTON = 0x6d;
static uint64_t g_dlc_lists[8];
static int g_ndlc_lists;
static bool g_dlc_button;

extern "C" void rt_title_menu_prepare(void) {
    int n = 0;
    g_ndlc_lists = 0;
    g_dlc_button = false;
    for (uint64_t p = g_site.main_data; p + 0x10 <= g_site.main_end; p += 8) {
        uint32_t count = rd32(p);
        uint64_t ids = rd64(p + 8);
        if (count < 2 || count > 7 || ids < 0x7000000000ull || ids + 4 * count > g_site.main_end || (ids & 3))  // (in main)
            continue;
        bool menu = true;
        for (uint32_t i = 0; i < count && menu; i++) {
            uint32_t id = rd32(ids + 4 * i);
            menu = id >= 0x69 && id <= 0x6f && (i == 0 || id > rd32(ids + 4 * i - 4));
        }
        if (!menu || rd32(ids + 4 * (count - 1)) != TITLE_DLC_BUTTON) continue;
        wr32(p, count - 1);
        if (g_ndlc_lists < 8) g_dlc_lists[g_ndlc_lists++] = p;
        n++;
    }
    fprintf(stderr, "[options] title menu: Downloadable Content left out of %d button lists\n", n);
}

extern "C" void rt_title_menu_dlc(void) {
    if (g_dlc_button) return;
    g_dlc_button = true;
    for (int i = 0; i < g_ndlc_lists; i++) wr32(g_dlc_lists[i], rd32(g_dlc_lists[i]) + 1);
    fprintf(stderr, "[options] title menu: Downloadable Content back in %d button lists (add-on content mounted)\n",
            g_ndlc_lists);
}

static void title_hide_dlc(uint64_t menu) {
    if (g_dlc_button) return;
    uint64_t anim = rd64(menu + g_site.title_options_state - 0x24);
    uint64_t pai = anim ? rd64(anim + 0x18) : 0;
    if (!pai || memcmp((const void *)(uintptr_t)pai, "pai1", 4)) return;
    uint32_t ncontent = *(volatile uint16_t *)(uintptr_t)(pai + 0xe), table = rd32(pai + 0x10);
    for (uint32_t i = 0; i < ncontent && i < 64; i++) {
        uint64_t c = pai + rd32(pai + table + 4 * i);
        if (strncmp((const char *)(uintptr_t)c, "Pa_SaveFile_04", 28)) continue;
        uint32_t ninfo = *(volatile uint8_t *)(uintptr_t)(c + 28);
        for (uint32_t j = 0; j < ninfo; j++) {
            uint64_t info = c + rd32(c + 32 + 4 * j);
            if (memcmp((const void *)(uintptr_t)info, "FLVI", 4)) continue;
            uint32_t ntarget = *(volatile uint8_t *)(uintptr_t)(info + 4);
            for (uint32_t k = 0; k < ntarget; k++) {
                uint64_t t = info + rd32(info + 8 + 4 * k);
                uint32_t nkeys = *(volatile uint16_t *)(uintptr_t)(t + 4);
                uint64_t keys = t + rd32(t + 8);
                for (uint32_t q = 0; q < nkeys && q < 64; q++)  // step keys: {float frame, u16 value, u16}
                    *(volatile uint16_t *)(uintptr_t)(keys + 8 * q + 4) = 0;
            }
        }
        return;
    }
}

// ---- The title menu's Achievements button: runtime/services/fs.c adds an eighth button part to the menu's layout
// (Pa_SaveFile_06, reading Achievements), and the game makes its button like the seven others' - with no id, as the
// menu knows of seven (its id stays 0: an id the menu doesn't know of would take its cursor). It goes above Options:
// each update moves its button before Options' in the menu's list (the cursor's order), puts it where Options is, and
// Options and the buttons after it 40 lower (from their own places in the layout, kept the first time: which buttons
// show depends on the saves, the downloadable content and the menu's variant). Pressed, it does what Options (0x6b)
// does - the Options screen - with the Achievements page as the one the screen opens on; B from there goes straight
// back to the menu.
// The menu's buttons are a list (head at title_options_state + 0x22c; a button's node at +8: prev, next) of 0x68-byte
// objects: +0x18 their pane's name, +0x44 the id. A pane (nn::ui2d::Pane) is found by its name, 0xb8 into it: from
// there, -0xa0 its parent's pane, -0x84 its y in its parent, -0x60 its flags (bit 0: shown), -0x2c its y on the
// screen.
const uint32_t TITLE_OPTIONS_BUTTON = 0x6b, TITLE_ACH_BUTTON = 0;
#define TITLE_ACH_PART "Pa_SaveFile_06"  // (runtime/services/fs.c)
const float TITLE_BUTTON_STEP = 40;
uint64_t g_title_ach;      // its Achievements button
uint64_t g_title_pressed;  // ... while its id reads as Options for a press (given back at the next update)
uint64_t g_title_head;     // the menu the places below are of
struct { uint64_t name; float y, put; } g_title_place[16];  // the buttons' own places (y in their parents), and ours
int g_title_places;
uint32_t g_title_shown;  // the buttons shown when the places were kept: the menu's variant (normal, Master Mode)

float rdf(uint64_t a) { float f; uint32_t v = rd32(a); memcpy(&f, &v, 4); return f; }
void wrf(uint64_t a, float f) { uint32_t v; memcpy(&v, &f, 4); wr32(a, v); }

bool pane_shown(uint64_t name) {  // (shown, and every pane it is in)
    for (int depth = 0; name && depth < 16; depth++) {
        if (!(rd32(name - 0x60) & 1)) return false;
        uint64_t parent = rd64(name - 0xa0);
        name = parent ? parent + 0xb8 : 0;
    }
    return true;
}

float own_place(uint64_t name) {  // (the y the layout and its animations give the pane)
    for (int i = 0; i < g_title_places; i++)
        if (g_title_place[i].name == name) return g_title_place[i].y;
    float y = rdf(name - 0x84);
    if (g_title_places < 16) g_title_place[g_title_places++] = {name, y, y};
    return y;
}

void title_put(uint64_t name, float y) {  // (moved by us: kept, so a variant change can tell our places from the game's)
    for (int i = 0; i < g_title_places; i++)
        if (g_title_place[i].name == name) g_title_place[i].put = y;
    wrf(name - 0x84, y);
}

bool is_ach(uint64_t b) {
    uint64_t name = rd64(b + 0x18);
    return name && !memcmp((const void *)(uintptr_t)name, TITLE_ACH_PART, sizeof TITLE_ACH_PART);
}

void title_ach_button(uint64_t menu) {
    uint64_t head = menu + g_site.title_options_state + 0x22c, ach = 0, options = 0;
    if (head != g_title_head) g_title_head = head, g_title_places = 0;
    int n = 0;
    for (uint64_t node = rd64(head + 8); node && node != head && n < 16; node = rd64(node + 8), n++) {
        uint64_t b = node - 8;
        if (is_ach(b)) ach = b;
        else if (rd32(b + 0x44) == TITLE_OPTIONS_BUTTON && !options) options = b;
    }
    g_title_ach = ach;
    {   // (the menu's buttons in the log as they change: which variant this is - normal or Master Mode - and its ids)
        static uint64_t sig;
        static int logged;
        uint64_t s = head;
        int k = 0;
        for (uint64_t node = rd64(head + 8); node && node != head && k < 16; node = rd64(node + 8), k++)
            s = s * 0x100000001b3ull ^ (node - 8) ^ rd32(node - 8 + 0x44) ^ (uint64_t)(rd64(node - 8 + 0x18) && pane_shown(rd64(node - 8 + 0x18))) << 40;
        if (s != sig && logged < 24) {
            sig = s, logged++;
            std::string line;
            k = 0;
            for (uint64_t node = rd64(head + 8); node && node != head && k < 16; node = rd64(node + 8), k++) {
                uint64_t b = node - 8, nm = rd64(b + 0x18);
                char one[96];
                snprintf(one, sizeof one, " %.24s=%#x%s(y %.0f, screen %.0f)", nm ? (const char *)(uintptr_t)nm : "?", rd32(b + 0x44),  // i18n-skip (the log)
                         nm && pane_shown(nm) ? "" : " hidden", nm ? rdf(nm - 0x84) : 0.f, nm ? rdf(nm - 0x2c) : 0.f);  // i18n-skip
                line += one;
            }
            fprintf(stderr, "[options] title menu buttons:%s\n", line.c_str());
        }
    }
    if (!ach || !options) return;
    // The menu's variant: Master Mode shows other buttons in other places, and no Options (#1259). The places kept were
    // the normal menu's, written back every update: Master Mode's New Game went under Play in Normal Mode, and the
    // Achievements button, still shown, took the cursor where New Game was. On a change of the buttons shown, a
    // button still where we put it goes back to its own place (one the game has moved stays), and they are kept again.
    uint32_t shown = 0;
    n = 0;
    for (uint64_t node = rd64(head + 8); node && node != head && n < 16; node = rd64(node + 8), n++) {
        uint64_t b = node - 8, name = rd64(b + 0x18);
        if (b != ach && name && pane_shown(name)) shown |= 1u << n;
    }
    if (shown != g_title_shown) {
        for (int i = 0; i < g_title_places; i++)
            if (rdf(g_title_place[i].name - 0x84) == g_title_place[i].put) wrf(g_title_place[i].name - 0x84, g_title_place[i].y);
        g_title_places = 0;
        g_title_shown = shown;
    }
    // Master Mode's menu (the byte at title_options_state - 3, as the game's button handler reads it) has no Options:
    // its 0x6b is New Game. No Achievements button there either, and nothing moved.
    bool no_options = *(const uint8_t *)(uintptr_t)(menu + g_site.title_options_state - 3) != 0;
    uint64_t oname0 = rd64(options + 0x18);
    if (no_options || !oname0 || !pane_shown(oname0)) {
        uint64_t an = rd64(ach + 0x18);
        if (an) wr32(an - 0x60, rd32(an - 0x60) & ~1u);
        return;
    }
    if (rd64(ach + 0x10) != options + 8) {  // (before Options in the list: out of it, in again)
        uint64_t prev = rd64(ach + 8), next = rd64(ach + 0x10);
        wr64(prev + 8, next), wr64(next, prev);
        prev = rd64(options + 8);
        wr64(ach + 8, prev), wr64(ach + 0x10, options + 8);
        wr64(prev + 8, ach + 8), wr64(options + 8, ach + 8);
    }
    // Options and what follows: 40 lower than their own places; the button: where Options' would be
    bool after = false;
    n = 0;
    for (uint64_t node = rd64(head + 8); node && node != head && n < 16; node = rd64(node + 8), n++) {
        uint64_t b = node - 8, name = rd64(b + 0x18);
        if (b == ach) { after = true; continue; }
        if (!name) continue;
        title_put(name, own_place(name) - (after ? TITLE_BUTTON_STEP : 0));
    }
    uint64_t name = rd64(ach + 0x18), parent = rd64(name - 0xa0), oname = rd64(options + 0x18);
    if (!parent || !oname || !pane_shown(oname)) return;
    float at = rdf(oname - 0x2c) - (rdf(oname - 0x84) - own_place(oname));  // (Options' place on the screen, unmoved)
    wrf(name - 0x84, at - rdf(parent + 0xb8 - 0x2c));  // (its place is in its parent's)
    wr32(name - 0x60, rd32(name - 0x60) | 1);
}

// The title menu's update (menu = the screen): 1 = open the Options screen again now (it has gone, a page is due).
// The quit question's answer is read here too.
extern "C" int rt_opt_title_tick(uint64_t menu) {
    if (g_title_pressed) wr32(g_title_pressed + 0x44, TITLE_ACH_BUTTON), g_title_pressed = 0;
    title_ach_button(menu);
    quit_poll();
    title_hide_dlc(menu);
    if (rd32(menu + g_site.title_options_state) != MENU_OPTIONS_ACTIVE) {  // (the Options button isn't active: next opening, first page)
        g_reopen = g_switching = false;
        return 0;
    }
    if (!g_reopen || options_screen()) return 0;
    g_reopen = false;
    return 1;
}

// The pause System page's Options state: 0 as usual, 2 wait (a page change: the screen is closing), 1 open it again
extern "C" int rt_opt_pause_tick(void) {
    if (!g_reopen) return 0;
    if (options_screen()) return 2;
    g_reopen = false;
    return 1;
}

// ---- The pause System page's Achievements button: the seventh button the page's setup adds when the Nintendo Switch 2
// Edition upgrade is offered (0x53, Pa_Btn_06, in the gap the layout leaves under Load; tools/patches.py
// _pause_upgrade has it added). Pressed, it does what Options (0x4f) does - the Options screen, which the System page
// waits on in its Options state - with the Achievements page as the one the screen opens on; B from there goes
// straight back to the System page.
const uint32_t PAUSE_OPTIONS_BUTTON = 0x4f, PAUSE_ACH_BUTTON = 0x53;

// The System page's setup: whether to add that button
extern "C" int rt_pause_ach_button(void) { return g_settings.achievements; }  // (none while they are off)

// ... and its text: at str ({char16_t *, u32 length}) the setup has "Nintendo Switch 2 Edition", a string of its code
extern "C" void rt_pause_ach_text(uint64_t str) {
    if (!rt_pause_ach_button()) return;
    std::u16string &t = g_text[MSG_PAUSE_ACH];
    t = utf16(tr("Achievements"));
    wr64(str, (uint64_t)(uintptr_t)t.c_str());
    wr32(str + 8, (uint32_t)t.size());  // (as the game counts it: the characters, not the terminator)
}

// The game's own Options screen, as before the Savage Wind menu: Configuration's Home > Use old UI (settings old_ui,
// read at each press so a change applies at once) or SAVAGEWIND_GAME_OPTIONS_SCREEN=1
static bool old_ui(void) {
    static int env = -1;
    if (env < 0) env = getenv("SAVAGEWIND_GAME_OPTIONS_SCREEN") && atoi(getenv("SAVAGEWIND_GAME_OPTIONS_SCREEN"));
    return env || g_settings.old_ui;
}

// The System page's button handler (id = the button pressed): the id it goes on with
extern "C" uint32_t rt_pause_button(uint32_t id) {
    // Options and Achievements open the F1 menu on its Gameplay / Achievements page instead of this screen: it has every
    // setting, the game's own options included (menu.mm tab_gameplay). An id the System page has no case for does
    // nothing there (its switch takes 0x4d..0x53). old_ui: the screen as before.
    if (!old_ui() && (id == PAUSE_OPTIONS_BUTTON || id == PAUSE_ACH_BUTTON)) {
        menu_open_page(id == PAUSE_OPTIONS_BUTTON ? 14 : 13);
        fprintf(stderr, "[options] pause menu %s: Savage Wind's menu\n", id == PAUSE_OPTIONS_BUTTON ? "Options" : "Achievements");
        return 0;
    }
    if (id != PAUSE_ACH_BUTTON) return id;
    g_next_page = P_ACHIEVEMENTS;
    g_switching = g_ach_direct = true;
    return PAUSE_OPTIONS_BUTTON;
}

// A message file's search by label (label: a C string; out: {char16_t *, u32 length}): the Options screen's title (LayoutMsg/OptionWindow_00 "T_OptionTitle_00") while it shows the Achievements page (the
// screen opens again on a page change, so the title is looked up once per page). SAVAGEWIND_LOG_PAUSE_MSG=1 logs the
// System page's labels as they're looked up.
extern "C" int rt_pause_msg(uint64_t label, uint64_t out) {
    const char *l = (const char *)(uintptr_t)label;
    if (!l) return 0;
    if (!strcmp(l, "T_OptionTitle_00")) {  // (looked up as the screen opens: the page it opens on is the one due)
        int page = g_switching ? g_next_page : g_cur_page;
        if (page != P_ACHIEVEMENTS) return 0;
        char title[96];
        snprintf(title, sizeof title, "%s  %d / %d", tr("Achievements"), ach_unlocked_total(), ach_total());
        put_text(MSG_ACH_TITLE, title, out);
        return 1;
    }
    if (strncmp(l, "Pa_Save_00-", 11)) return 0;
    static int log = -1;
    if (log < 0) log = getenv("SAVAGEWIND_LOG_PAUSE_MSG") && strcmp(getenv("SAVAGEWIND_LOG_PAUSE_MSG"), "0");
    if (log) fprintf(stderr, "[options] pause message %s\n", l);
    return 0;
}

extern "C" uint64_t rt_opt_screen(void) { return options_screen(); }

// (runtime/services/fs.c, which is C: the title menu's Achievements button text)
extern "C" const char *rt_tr(const char *en) { return tr(en); }

// SystemWindow_01's File button and confirmation use the native TextBox renderer.
extern "C" bool rt_native_history_panes(uint64_t layout, bool confirm, uint64_t out[4]) {
    uint64_t root = two_ptr(layout) ? rd64(layout + 0x18) : 0;
    if (confirm) root = two_pane(root, "N_FileCheck_00");
    out[0] = two_pane(root, "T_Day_00");
    out[1] = two_pane(root, "T_Place_00");
    out[2] = two_pane(root, "P_GameCapture_00");
    out[3] = two_pane(root, "N_AutoSave_00");
    for (unsigned i = 0; i < 2; i++) {
        if (!out[i] || !two_ptr(rd64(out[i])) || !two_ptr(rd64(rd64(out[i]) + 0x140))) return false;
    }
    return out[2] && out[3];
}

extern "C" void rt_native_history_draw(Cpu *cpu, const uint64_t panes[4], const ScLoadEntry *entry) {
    extern const char *g_romfs_dir;
    static std::string romfs, language;
    static std::unordered_map<std::string, std::string> places;
    const char *current = language_text_folder();
    if (g_romfs_dir && current && (romfs != g_romfs_dir || language != current)) {
        romfs = g_romfs_dir;
        language = current;
        places.clear();
        size_t slash = romfs.find_last_of("/\\\\");
        if (slash != std::string::npos) {
            std::string root = romfs.substr(0, slash);
            auto add = [](void *, const char *key, size_t size, const char *text) {
                places.emplace(std::string(key, size), text);
            };
            sc_history_place_names(root.c_str(), current, add, nullptr);
            if (places.empty() && language != "USen") sc_history_place_names(root.c_str(), "USen", add, nullptr);  // i18n-skip: locale folder name.
        }
    }

    struct tm tmv = {};
#ifdef _WIN32
    gmtime_s(&tmv, &entry->save.saved);
#else
    gmtime_r(&entry->save.saved, &tmv);
#endif
    char date[80], play[40] = "";
    size_t len = strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tmv);
    int64_t seconds = entry->save.play_seconds;
    if (seconds >= 0) {
        snprintf(play, sizeof play, tr("%d h %02d min"), (int)(seconds / 3600), (int)(seconds % 3600 / 60));
        snprintf(date + len, sizeof date - len, "   %s", play);
    }
    auto place = places.find(entry->save.region_key);
    if (place == places.end()) place = places.find(entry->save.location_key);
    const char *texts[] = {date, place == places.end() ? "" : place->second.c_str()};
    for (unsigned i = 0; i < 2; i++) {
        std::u16string text = utf16(ui_visual_order(texts[i]).c_str());
        Cpu call = *cpu;
        call.x[0] = panes[i];
        call.x[1] = (uintptr_t)text.c_str();
        call.x[2] = text.size();
        call.x[3] = 0;
        guest_call(&call, rd64(rd64(panes[i]) + 0x140));
    }
    // The confirmation's native animation can show the anchor slot's badge.
    // Hide its text independently when the displayed checkpoint is a manual save.
    two_show(panes[3], entry->automatic);
    if (uint64_t label = two_pane(panes[3], "T_AutoSave_00")) two_show(label, entry->automatic);
    if (uint64_t plate = two_pane(panes[3], "W_FileBase_00")) two_show(plate, entry->automatic);
}

// ---- Quit: the game's two-button dialog (screen 0x39, type 7) asks: desktop (upper button) or the start screen
// (lower). Its buttons write their answer to dialog_answer (1.8.2 0x7001c4b308; upper 0x5b: 0, lower 0x5a: 1;
// FUN_7100d46598) and leave the dialog up; B closes it without an answer (rt_quit_dialog_back).

// The title menu's button handler (id: the button pressed's, read before the handler reads it). The amiibo settings
// button is Quit: 1 (the figure is chosen in the overlay's amiibo tab). The Achievements button reads as Options for this press, with
// its page due.
extern "C" int rt_title_event(uint32_t id, int new_game) {
    // new_game: the menu's variant has no Options (Master Mode, or the game's flag): 0x6b is New Game there (#1259)
    if (new_game && id == TITLE_OPTIONS_BUTTON) return 0;
    // Options and Achievements: Savage Wind's menu on its Gameplay / Achievements page, as from the pause menu
    // (rt_pause_button); 2: the title menu does nothing with the press
    bool ach = id == TITLE_ACH_BUTTON && g_title_ach && rd32(g_title_ach + 0x44) == TITLE_ACH_BUTTON;
    if (!old_ui() && (id == TITLE_OPTIONS_BUTTON || ach)) {
        menu_open_page(ach ? 13 : 14);
        return 2;
    }
    if (ach) {  // (the only one)
        g_next_page = P_ACHIEVEMENTS;
        g_switching = g_ach_direct = true;
        wr32(g_title_ach + 0x44, TITLE_OPTIONS_BUTTON);
        g_title_pressed = g_title_ach;
    }
    return id == TITLE_AMIIBO_BUTTON;
}


extern "C" void rt_korok_label(uint64_t out) {
    put_text(MSG_KOROKS, tr("Koroks"), out);
}

static bool korok_pane_text(Cpu *cpu, uint64_t pane, const uint64_t message[2]) {
    uint64_t vt = pane ? rd64(pane) : 0;
    uint64_t setter = two_ptr(vt) ? rd64(vt + 0x140) : 0;
    const auto *text = (const char16_t *)(uintptr_t)message[0];
    uint32_t length = (uint32_t)message[1];
    if (!two_ptr(setter) || !text || !length) return false;
    if (!text[length - 1]) length--;

    Cpu call = *cpu;
    call.x[0] = pane;
    call.x[1] = message[0];
    call.x[2] = length;
    call.x[3] = 0;
    guest_call(&call, setter);
    return true;
}

// AppMap's Sensor icon is a parts pane with a layout of its own.
extern "C" bool rt_korok_map_label(Cpu *cpu, uint64_t root, bool koroks) {
    uint64_t part = two_pane(root, "Pa_SensorIcon_00");
    uint64_t layout = part ? rd64(part + 0xf0) : 0;
    uint64_t icon_root = two_ptr(layout) ? rd64(layout + 0x18) : 0;
    if (!two_ptr(icon_root)) return false;

    if (!koroks) return true;  // the native Compendium label refreshes when its actor changes
    uint64_t message[2] = {};
    rt_korok_label((uintptr_t)message);
    bool updated = false;
    for (const char *name : {"T_Name_00", "T_Name_01", "T_ItemName_00", "T_ItemName_01"}) {
        uint64_t pane = two_pane(icon_root, name);
        updated |= korok_pane_text(cpu, pane, message);
    }
    return updated;
}

extern "C" bool rt_korok_message(Cpu *cpu, uint64_t file, uint64_t label, uint64_t out) {
    if (!file || !label || !out) return false;
    const char *path = (const char *)(uintptr_t)rd64(file + 8);
    const char *key = (const char *)(uintptr_t)rd64(label + 8);
    if (!path || !key) return false;
    // The actor itself (the guide bar's key) and its name, which the game's own label refreshes look up as
    // ActorType/<profile> "<actor>_Name" (FUN_7000e84d90): unanswered, the map's sensor icon went blank after the
    // Hyrule Castle map refreshed it.
    if (!strcmp(key, KOROK_SENSOR_ACTOR) || !strcmp(key, KOROK_SENSOR_ACTOR "_Name")) {
        rt_korok_label(out);
        return true;
    }
    if (strcmp(path, "LayoutMsg/MainScreen_00") && strcmp(path, "LayoutMsg/AppSystemWindowNoBtn_00")) return false;
    if (!rt_korok_selected(cpu)) return false;
    if (!strcmp(path, "LayoutMsg/MainScreen_00") && (!strcmp(key, "0030") || !strcmp(key, "0053"))) {
        put_text(MSG_KOROK_NEARBY, tr("Korok Nearby"), out);
        fprintf(stderr, "[korok-sensor] Korok notification shown\n");
        return true;
    }
    if (!strcmp(path, "LayoutMsg/AppSystemWindowNoBtn_00") && (!strcmp(key, "0000") || !strcmp(key, "0001"))) {
        put_text(MSG_KOROK_SEARCHING, tr("Searching for Koroks."), out);
        return true;
    }
    return false;
}

// LayoutMsg/Title_00 lookups: "0003" (the amiibo settings button) reads Quit
extern "C" int rt_title_msg(uint64_t label, uint64_t out) {
    const char *l = label ? (const char *)(uintptr_t)rd64(label + 8) : nullptr;
    if (!l || strcmp(l, "0003")) return 0;
    put_text(MSG_TITLE_QUIT, tr("Quit"), out);
    return 1;
}

// owner: the screen asking; as the game's own handlers do after opening a screen, its input goes off ([+0x38]+0x38
// bit 1) until the question goes away
extern "C" uint64_t rt_quit_dialog_begin(uint64_t owner) {
    g_quit_dialog = screen_by_id(SCREEN_DIALOG);
    g_quit_texts = g_quit_dialog != 0;
    wr32(DIALOG_ANSWER, DIALOG_NO_ANSWER);
    if (g_quit_dialog && owner && rd64(owner + 0x38)) {
        g_quit_owner = owner;
        uint64_t in = rd64(owner + 0x38) + 0x38;
        wr32(in, rd32(in) & ~2u);
    }
    return g_quit_dialog;
}

extern "C" void rt_quit_dialog_texts(uint64_t msg, uint64_t left, uint64_t right) {
    if (!g_quit_texts) return;
    g_quit_texts = false;
    put_text(MSG_QUIT_QUESTION, tr("Quit to the desktop, or back to the Savage Wind start screen? Unsaved progress "
                                   "is lost."), msg);
    // (left: the lower button, 0x5a, the cursor's and B's; right: the upper one, 0x5b)
    put_text(MSG_QUIT_START, tr("Start screen"), left);
    put_text(MSG_QUIT_DESKTOP, tr("Desktop"), right);
}

extern "C" void rt_equip_set_text(uint64_t out) {
    put_text(MSG_EQUIP_SET, tr("Equip Set"), out);
}

extern "C" int rt_quit_dialog_back(void) { return g_quit_dialog != 0; }
