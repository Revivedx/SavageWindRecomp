// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef SW_METAL
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <string>
#include <vector>

#include "i18n.h"
#include "map_atlas.h"
#include "../place_display.h"
#include "quick_hint_font.h"
#include "imgui.h"
#include "gyro_drag.h"
#include "menu_chord.h"
#include "option_rows.h"
#include "ui_theme.h"
#include "mods_tab.h"
#include "saves_tab.h"
#include "../services/save_history_play.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "console.h"
#include "auto_quality_ui.h"
#include "benchmark_ui.h"
#ifdef SW_METAL
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
extern "C" bool vram_query_mb(int *total_mb, int *budget_mb);  // runtime/nvn/vulkan/vram.c
extern "C" void rec_queue_lock(void), rec_queue_unlock(void);  // (runtime/nvn/vulkan/record.c)
extern "C" const char *draw_trial_step(int);  // runtime/draw_distance.c (tests: SAVAGEWIND_DRAW_TRIAL)
extern "C" const char *vk_cache_dir(void);  // runtime/nvn/vulkan/shaders.c
#endif
extern "C" bool vk_feedback_once(void);  // runtime/nvn/vulkan/exec.c (Video > Scene copies; Vulkan only)

extern "C" {
#include "../amiibo.h"
#include "../codemods.h"
#include "../benchmark.h"
#include "../blood_moon.h"
#include "../bookmarks.h"
#include "../collectibles.h"
#include "../control.h"
#include "../control_places.h"
#include "../discord_rpc.h"
#include "../dualsense_speaker.h"
#include "../game_sites.h"
#include "../hle.h"
#include "../items.h"
#include "../kernel.h"
#include "../more_armor.h"
#include "../pouch_room.h"
#include "../motion.h"
#include "../settings.h"
bool rtr_supported(void);  // (nvn/vulkan/raytrace.h)
bool rtr_started_with(void);
#include "../gamelib.h"
#include "../quick_inventory_sort.h"
#include "../quick_drop.h"
#include "../map_pins.h"
#include "../tilinkbeats.h"
#include "tilinkbeats_ui.h"
#include "../ui/quick_inventory_layout.h"
#include "../nvn/glyphs.h"
#include "../color_grade.h"
#include "../looks.h"
#include "../light_colour.h"
#include "../dlss_fetch.h"
#include "../xess_fetch.h"
#include "../window_size.h"
extern "C" {
#include "../language.h"
#include "../framepace.h"
#include "../game_flags.h"
}
#include "menu.h"
void input_reset(void);
bool input_tilt_active(void);
void input_pc_escape(bool down);
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../perfmon.h"
#include "../sheikah_cursor.h"
#include "achievements_ui.h"  // (the Achievements page and the unlock toasts)
#include "../paths.h"
#include "../achievements.h"
#include "../services/save_convert.h"
#include "../services/save_profiles.h"
#include "../pc_cursor.h"
#include "../imageload.h"
#ifndef SW_METAL
extern "C" uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);  // runtime/nvn/vulkan/imgui_glue.cpp
extern "C" void vk_imgui_texture_free(uint64_t id);
#endif
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_window_apply{false};  // fullscreen or the window size changed
// (also from the game's Options screen, game_options.mm)
extern "C" void menu_request_window_apply(void) { g_want_window_apply.store(true); }
// The window size stepped through (left / right): applied once it stays put a moment, not at every size on the way
static std::atomic<uint64_t> g_size_apply_at{0};  // SDL_GetTicks() then (0: none)
extern "C" void menu_request_window_size_apply(void) { g_size_apply_at.store(SDL_GetTicks() + 600); }
extern "C" bool game_options_input_hold(void);  // game_options.mm: a binding capture from the game's Options screen

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT, FOCUS } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

bool menu_is_open(void) { return g_open.load(); }
static void set_open(bool open);
static constexpr int SAVE_HISTORY_PAGE = 16;
extern "C" void menu_test_close(void) { set_open(false); }  // (SAVAGEWIND_MENU_CLOSE_AT)
// From the game's thread (the pause menu's Options and Achievements buttons: runtime/ui/game_options.mm
// rt_pause_button): open the menu on that page; the presenting thread does it (menu_draws)
static std::atomic<int> g_page_open_request{-1};
extern "C" void menu_open_page(int id) { g_page_open_request.store(id); }
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("SAVAGEWIND_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("SAVAGEWIND_MENU_TAB")); }
}

// A and B swapped in the bindings (Controls > Confirm button at Bottom) when the menu opened: its confirm
// and back follow a swap from the next time it opens, so a swap made in the menu doesn't move its own buttons under
// the player (key_from_pad).
static std::atomic<bool> g_ab_swapped_open{false};
static std::atomic<int> g_open_serial{0};

static bool g_had_page_focus, g_restore_on_open;
void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    if (open) {
        if (fs_history_play_ready()) menu_open_page(SAVE_HISTORY_PAGE);
        g_ab_swapped_open.store(bind_ab_swapped() || g_settings.menu_xbox_ab);
        g_open_serial.fetch_add(1);
        g_open.store(true);
    }
    input_reset();  // clear stale inputs while the overlay still owns them
    if (!open) g_open.store(false);
    bind_capture_cancel();
    if (open) {
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        if (opened && g_settings.menu_remember_pos && g_had_page_focus)
            g_restore_on_open = true;
        else
            menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// Nintendo layout: the right face button (A) confirms, the bottom one (B) goes back. With A and B swapped the bottom
// one confirms and the right one goes back: in the menu as they were when it opened (g_ab_swapped_open), in the name
// entry and the console (the menu closed) as they are.
static ImGuiKey key_from_pad(Uint8 b) {
    bool swapped = g_open.load() ? g_ab_swapped_open.load() : (bind_ab_swapped() || g_settings.menu_xbox_ab);
    if (swapped && (b == SDL_GAMEPAD_BUTTON_EAST || b == SDL_GAMEPAD_BUTTON_SOUTH))
        b = b == SDL_GAMEPAD_BUTTON_EAST ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST;
    switch (b) {
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceDown;   // activate
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceRight; // cancel / back
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
// Window size's list over the game's Options screen (game_options.mm A_SIZE_LIST): up, and until when the press that
// closed it is kept from the game
static std::atomic<bool> g_sizes{false};
static std::atomic<uint64_t> g_sizes_hold{0};  // SDL_GetTicks()
static std::atomic<bool> g_sizes_eat_up{false};  // the list closed with the left button down: its release isn't the game's
extern "C" bool menu_size_list_up(void) { return g_sizes.load(); }
extern "C" void game_options_size_picked(void);  // game_options.mm (the row shows the new size)
extern "C" void menu_size_list_open(void) {
    input_reset();
    g_sizes = true;
}
static bool capturing() { return g_open.load() || g_kbd.load() == 1 || g_sizes.load() || console_is_open(); }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up, or a binding capture begun
// from the game's Options screen.
extern "C" bool menu_input_captured(void) {
    return capturing() || game_options_input_hold() || SDL_GetTicks() < g_sizes_hold.load();
}

// Esc opens the game's pause screen or backs out of a menu. F2 frees the mouse cursor; a click in the
// window holds it again (runtime/hle/input.c). F1 opens the overlay; SAVAGEWIND_OVERLAY=0 turns it off.
static bool overlay_enabled(void) {
    static const bool on = !getenv("SAVAGEWIND_OVERLAY") || *getenv("SAVAGEWIND_OVERLAY") != '0';
    return on;
}
static std::atomic<bool> g_cursor_free{false};
extern "C" bool menu_cursor_free(void) { return g_cursor_free.load() || pc_gyro_scene_active(); }

// The console (console.mm): ` (or F12 for a binding saved before Beta 1) opens and closes it; the game gets no input meanwhile (capturing)
static void set_console(bool open) {
    if (open == console_is_open()) return;
    console_set_open(open);
    input_reset();  // nothing held leaks into the game
}
// Ctrl+V: the system clipboard as typed text (ImGui has a clipboard of its own, which is not the system's). One line,
// at most 1000 bytes, in pieces that fit a text event, each ending on a whole character.
static void console_paste(void) {
    char *clip = SDL_GetClipboardText();
    if (!clip) return;
    const char *p = clip;
    int total = 0;
    while (*p && total < 1000) {
        QEvent q = {};
        q.kind = QEvent::TEXT;
        size_t n = 0;
        while (*p && n + 4 < sizeof q.text && total < 1000) {
            unsigned char c = (unsigned char)*p;
            size_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            if (strnlen(p, len) < len) { p += strnlen(p, len); break; }  // (cut off in the middle of a character)
            if (c < 0x20 || c == 0x7F) { if (n && q.text[n - 1] != ' ') q.text[n++] = ' '; p++; total++; continue; }
            memcpy(q.text + n, p, len);
            n += len; p += len; total += (int)len;
        }
        q.text[n] = 0;
        if (n) push(q);
    }
    SDL_free(clip);
}

// A short notice at the top of the screen for two seconds (F5's frame rate cap)
static char g_notice[512];
static std::atomic<uint64_t> g_notice_until{0};
static void menu_notice(const char *text, uint64_t ms = 2000) {
    snprintf(g_notice, sizeof g_notice, "%s", text);
    g_notice_until.store(SDL_GetTicks() + ms);
}
void menu_notice_show(const char *text, unsigned ms) { menu_notice(text, ms); }  // (ui/auto_quality_ui.mm)
extern "C" void rt_native_history_bad_checkpoint(void) {
    menu_notice(tr("The checkpoint could not be loaded."));
}

// A file of a save that the disk doesn't read (services/fs.c)
extern "C" void save_unreadable_notice(void) {
    menu_notice(tr("This checkpoint could not be read."), 10000);
}
extern "C" void save_disk_full_notice(void) {
    menu_notice(tr("The disk is full. Free some space to finish saving."), 1500);
}
extern "C" void save_disk_failing_notice(void) {
    menu_notice(tr("The disk is failing. The save will finish if it recovers."), 1500);
}
extern "C" void save_not_written_notice(void) {
    menu_notice(tr("Not saved: the save folder can't be written to."), 10000);
}

extern "C" bool boot_splash_active(void);
#ifndef SW_METAL
// Once, when the game's first frames show without the start picture over them: a game started with ray tracing says
// so. Its cost showed only from a later start than the one it was picked at, when nobody linked it to the slower frame
// rate any more (#1363).
static void rt_start_notice(void) {
    static int frames = -1;
    if (frames == -2) return;
    if (!rtr_started_with() || boot_splash_active()) { if (!rtr_started_with()) frames = -2; return; }
    if (++frames < 90) return;
    frames = -2;
    menu_notice(tr("Ray tracing is on: it lowers the frame rate. Too slow? Turn it off on the Savage Wind start screen."), 7000);
}
#endif
// A mod's code that was left out as it is for another version of the game (runtime/codemods.c), after any other notice
static void code_mods_notice(void) {
    static int frames;
    if (!codemods_left_out(NULL, 0)) return;
    if (boot_splash_active() || SDL_GetTicks() < g_notice_until.load()) { frames = 0; return; }
    if (++frames < 90) return;
    frames = 0;
    char names[256], text[512];
    codemods_left_out(names, sizeof names);
    snprintf(text, sizeof text, tr("%s: this mod's code is for another version of the game and was left out."), names);
    menu_notice(text, 10000);
}
// Once a start, with More memory for HD textures Off: textures haven't fitted in the game's memory for a minute (an HD texture
// pack's), and the player sees missing walls and red moons and not why (#1762). The game asks for a blood moon then
// (runtime/blood_moon.c): said once that and any loading are over.
static bool g_textures_told;
static bool textures_notice_due(void) { return !g_textures_told && blood_moon_textures_out() && kernel_memory_notice(g_settings.game_memory_mb); }
static void textures_notice(void) {
    static int frames;
    if (!textures_notice_due()) return;
    if (boot_splash_active() || framepace_title_ui() || framepace_loading_ui() || framepace_in_event() || framepace_paused() ||
        g_open.load() || SDL_GetTicks() < g_notice_until.load()) { frames = 0; return; }
    if (++frames < 90) return;
    g_textures_told = true;
    LOG("[textures] they haven't fitted in the game's memory for a minute: the player is told of More memory for HD textures\n");
    menu_notice(tr("Textures don't fit in the game's memory, so walls can be missing. Turn on Mods > More memory for HD textures "
                   "on the start screen."), 12000);
}
static void notice_draw(const ImGuiIO &io, float scale) {
    if (SDL_GetTicks() >= g_notice_until.load()) return;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *f = ImGui::GetFont();  // (the menu font, made the default font when the overlay starts)
    float fs = 30 * scale, pad = 14 * scale;
    float wrap = io.DisplaySize.x * 0.8f;  // (a long notice - a translation - wraps)
    ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, wrap, g_notice);
    ImVec2 a(io.DisplaySize.x * 0.5f - ts.x * 0.5f - pad, 28 * scale), b(a.x + ts.x + 2 * pad, a.y + ts.y + pad);
    dl->AddRectFilled(a, b, IM_COL32(0x13, 0x14, 0x17, 225), 8 * scale);
    dl->AddRect(a, b, UI_BORDER, 8 * scale, 0, 1.5f * scale);
    dl->AddText(f, fs, ImVec2(a.x + pad, a.y + pad * 0.5f), UI_TEXT, g_notice, NULL, wrap);
}

bool menu_handle_event(const SDL_Event *e) {
    static MenuChord chord;
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST || e->type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        chord = {};
        QEvent q = {};
        q.kind = QEvent::FOCUS;
        q.down = e->type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        push(q);
        return false;  // the input runtime also releases its cached controls
    }
    if (e->type == SDL_EVENT_GAMEPAD_REMOVED) menu_chord_removed(&chord, e->gdevice.which);
    // Fullscreen that the system made or ended (macOS's green button or its View menu):
    // taken as Video > Fullscreen, so the size set there applies. Before, the game took the whole screen's pixels as
    // its size (3420x2146 on a 15" MacBook Air: about 46 fps where 1080p is a locked 60) while Video said 1080p.
    // (Ours raise the same events; then the setting already agrees. An exclusive window that loses the focus is
    // minimised and leaves its mode (#224): not a choice, so only a focused, shown window counts. An event the window
    // no longer agrees with is one of ours gone by - Video > Monitor leaves fullscreen for the move and enters it again
    // - and is left alone.) macOS only: elsewhere the window manager leaves the game's fullscreen alone, and gamescope's
    // own fullscreen on a handheld (window_size.c: a window there) would fight the setting.
#ifdef __APPLE__
    if (e->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || e->type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
        bool entered = e->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
        SDL_Window *w = SDL_GetWindowFromID(e->window.windowID);
        SDL_WindowFlags f = w ? SDL_GetWindowFlags(w) : 0;
        if (entered != g_settings.fullscreen && entered == !!(f & SDL_WINDOW_FULLSCREEN) &&
            (f & SDL_WINDOW_INPUT_FOCUS) && !(f & SDL_WINDOW_MINIMIZED)) {
            g_settings.fullscreen = entered;
            g_want_window_apply.store(true);
            settings_save();
            LOG("[window] fullscreen %s by the system: Video > Fullscreen follows\n", entered ? "made" : "ended");
        }
        return false;
    }
#endif
    // a binding capture (Controls tab, or the game's Options screen) takes the press
    if (bind_capture_event(e)) return true;
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || console_is_open() || (g_open.load() && g_text_busy.load());
    if (!g_open.load() && !console_is_open() && bench_active() &&
        ((e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat && e->key.scancode == SDL_SCANCODE_ESCAPE) ||
         (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == g_bind_pad[BIND_B]))) {
        bench_cancel();
        return true;
    }
    if (e->type == SDL_EVENT_KEY_UP && e->key.scancode == SDL_SCANCODE_ESCAPE)
        input_pc_escape(false);
    if (pc_cursor_enabled() && !capturing() && !typing && !game_options_input_hold() &&
        (e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) && e->key.scancode == SDL_SCANCODE_ESCAPE) {
        if (!e->key.repeat) input_pc_escape(e->type == SDL_EVENT_KEY_DOWN);
        return true;
    }
    if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN && g_cursor_free.load() && !capturing() && !pc_cursor_active() && !pc_gyro_scene_active()) {
        g_cursor_free = false;  // (the click only takes the cursor back)
        return true;
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        {
            bool console_key = (g_bind_key[BIND_CONSOLE] > 0 && e->key.scancode == g_bind_key[BIND_CONSOLE]) ||
                               (g_bind_key2[BIND_CONSOLE] > 0 && e->key.scancode == g_bind_key2[BIND_CONSOLE]);
            if (!e->key.repeat && console_key && !g_open.load() && g_kbd.load() != 1 && !g_sizes.load()) {
                set_console(!console_is_open());
                return true;
            }
        }
        if (console_is_open()) {
            if (e->key.scancode == SDL_SCANCODE_ESCAPE) { if (!e->key.repeat) set_console(false); return true; }
            if (e->key.scancode == SDL_SCANCODE_V && (e->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI))) {
                if (!e->key.repeat) console_paste();
                return true;
            }
        }
        if (!e->key.repeat && pc_cursor_enabled() && e->key.scancode == SDL_SCANCODE_F2 && !typing) {
            g_cursor_free = !g_cursor_free.load();
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (!pc_cursor_enabled() && settings_kbm_allowed() && e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!overlay_enabled() || e->key.scancode == SDL_SCANCODE_ESCAPE) {  // (Esc keeps freeing the cursor)
                if (e->key.scancode == (pc_cursor_enabled() ? SDL_SCANCODE_F2 : SDL_SCANCODE_ESCAPE) && !typing) g_cursor_free = !g_cursor_free.load();
                return true;
            }
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F5 && !typing) {  // 30 fps until F5 again (#994)
            menu_notice(framepace_cap30_toggle() ? tr("30 fps until F5 again") : tr("Frame rate as set again"));
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F3 || e->key.scancode == SDL_SCANCODE_F4) && !typing) {
            if (const char *row = draw_trial_step(e->key.scancode == SDL_SCANCODE_F3 ? -1 : 1)) {
                menu_notice(row, 5000);
                return true;
            }
        }
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F10 && !typing) {  // performance overlay: off, FPS, full
            g_settings.perf_overlay = (g_settings.perf_overlay + 1) % 3;
            settings_save();
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !g_settings.fullscreen;
            g_want_window_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (g_sizes.load()) {  // Window size's list (in game): the keys bound to A, B and up / down work it too
            int sc = e->key.scancode;
            if (sc == g_bind_key[BIND_A]) k = ImGuiKey_Enter;
            else if (sc == g_bind_key[BIND_B]) k = ImGuiKey_Escape;
            else if (sc == g_bind_key[BIND_LS_UP] || sc == g_bind_key[BIND_UP]) k = ImGuiKey_UpArrow;
            else if (sc == g_bind_key[BIND_LS_DOWN] || sc == g_bind_key[BIND_DOWN]) k = ImGuiKey_DownArrow;
        }
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        if (console_is_open() && (!strcmp(e->text.text, "`") || !strcmp(e->text.text, "^") || !strcmp(e->text.text, "~") ||
                                  !strcmp(e->text.text, "\xC2\xB0")))
            return true;  // (the key that opens the console is no text; ^ is that key on a German keyboard)
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        // (a controller behind Steam Input gives its sensors only: Steam's virtual pad has its buttons, #1406)
        bool sensors_only = input_pad_id_sensor_only(e->gbutton.which);
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        unsigned half = e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK    ? MENU_CHORD_BACK
                        : e->gbutton.button == SDL_GAMEPAD_BUTTON_START ? MENU_CHORD_START : 0;
        // (a release always counts: a controller can go behind Steam Input with a button held)
        bool both = half && (!down || !sensors_only) && menu_chord_button(&chord, e->gbutton.which, half, down);
        if (sensors_only) return true;
        if (down && !typing && overlay_enabled() &&
            (both ||
             (g_settings.guide_menu_button && e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE))) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        // a release goes to the key its press went to: "Confirm button" changed with A swaps the mapping in between,
        // and its release must not leave the menu's A held
        static ImGuiKey pressed_as[SDL_GAMEPAD_BUTTON_COUNT];
        int b = e->gbutton.button;
        ImGuiKey k = key_from_pad(e->gbutton.button);
        if (g_sizes.load()) {  // Window size's list (in game): the buttons bound to A and B, wherever they are
            if (b == g_bind_pad[BIND_A]) k = ImGuiKey_GamepadFaceDown;
            else if (b == g_bind_pad[BIND_B]) k = ImGuiKey_GamepadFaceRight;
        }
        if (b >= 0 && b < SDL_GAMEPAD_BUTTON_COUNT) {
            if (down) pressed_as[b] = k;
            else if (pressed_as[b] != ImGuiKey_None) k = pressed_as[b], pressed_as[b] = ImGuiKey_None;
        }
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (input_pad_id_sensor_only(e->gaxis.which)) return true;  // (its sticks too: Steam's pad has them)
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing() && !pc_gyro_scene_active()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return capturing() || !input_tilt_active();  // the tilt binding needs the relative motion at an apparatus
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e->type == SDL_EVENT_MOUSE_BUTTON_UP && e->button.button == SDL_BUTTON_LEFT && g_sizes_eat_up.exchange(false) &&
            !capturing())
            return true;
        if (!capturing() && !pc_gyro_scene_active()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return pc_gyro_scene_active() && !input_tilt_active();
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    // (only while typing: text input brings up the Steam Deck's on-screen keyboard)
    bool want_text = g_kbd.load() == 1 || console_is_open() || (g_open.load() && g_text_busy.load());
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    char *copy;
    if (console_take_copy(&copy)) { SDL_SetClipboardText(copy); free(copy); }
    // (the window was made at its size and fullscreen mode: ui_window_init)
    uint64_t at = g_size_apply_at.load();
    if (at && SDL_GetTicks() >= at && g_size_apply_at.compare_exchange_strong(at, 0)) g_want_window_apply.store(true);
    if (g_want_window_apply.exchange(false)) winsize_apply(w);
    else winsize_refresh(w);  // (moved to another display, or its desktop size changed: other sizes are offered)
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_hint_font, *g_hint_buttons;
static bool g_hint_font_attempted;
static bool g_ach_game_fonts;  // the achievement toasts asked for the game's fonts (there was a romfs)
static uint32_t g_hint_generation;
static unsigned g_hint_names;  // (collectibles_names_generation: the region names whose letters the hint font has)
static ImFont *g_font, *g_font_big;
static ImFont *g_font_mono;  // the console (columns line up); NULL: the normal font
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (ui_theme.h's); everything else keeps g_font
static ImFont *g_menu_font_semi;                // (its semibold: buttons, emphasis)
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

// The menu's look: SWMM+'s (ui_theme.h), at 1080 p's sizes (menu_render scales them to the output)
static void style_init(void) { ui_theme_style(ImGui::GetStyle(), 2.0f); }


// The fonts, with the menu language's glyphs that Latin fonts lack merged in (runtime/ui/i18n.mm); made again when the
// menu language changes (fonts_follow_language).
static int g_fonts_lang = -1;
// The size the fonts are made at, times 1080 p's (#1316): the output's (and Menu text size's) up to 1.5, so a 1440 p or
// 4K window draws them sharp instead of stretching 1080 p's glyphs; past 1.5 they still scale up (ui_theme_fonts caps
// its unit at 3 = 1.5x: a CJK fallback any bigger would not fit the atlas). In quarter steps: a window being resized
// doesn't make them again on every frame.
static float g_font_bake = 1, g_font_bake_want = 1;
static float font_bake_for(float scale) {
    float k = ceilf(scale * 4 - 0.01f) / 4;
    return k < 1 ? 1 : k > 1.5f ? 1.5f : k;
}
// Gameplay > Sharper text: how much larger than the game's texels the game's letters drawn over the map are made (the
// largest, a region's name, shows at 1.35 times them at 1080 p: collect_panel); 1 with it off, as the game's text.
static int g_hint_scale = 1, g_hint_scale_want = 1;
static int hint_scale_for(float output_h) {
    if (!g_settings.sharper_text) return 1;
    int k = (int)ceilf(output_h / 1080 * 1.35f - 0.05f);
    return k < 2 ? 2 : k > 4 ? 4 : k;
}
static const char *text_cache_dir(void) {
#ifdef SW_METAL
    return NULL;
#else
    return vk_cache_dir();
#endif
}
static void load_fonts(void) {
    g_font_bake = g_font_bake_want, g_hint_scale = g_hint_scale_want;
    const float k = g_font_bake;
    uint32_t icons_generation = glyphs_font_generation();
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();
    g_font = g_font_big = g_menu_font = g_menu_font_big = g_font_mono = NULL;
    g_fonts_lang = ui_lang_generation() * 10007 + ui_dynamic_generation();
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    static const ImWchar latin_ext[] = {0x20, 0xFF, 0x0100, 0x017F, UI_PUNCT_RANGE, 0};
    auto add = [&](const char *path, float size, ImFontConfig c) {
        ImFont *f = io.Fonts->AddFontFromFileTTF(path, size, &c, latin_ext);
        if (f) ui_merge_fallback_font(io.Fonts, size, &cfg);
        return f;
    };
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = add(p, 34 * k, cfg);
        if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = add(p, 56 * k, b); }
    }
    const char *mono_paths[] = {"/System/Library/Fonts/Menlo.ttc", "C:/Windows/Fonts/consola.ttf",
                                "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
                                "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf"};
    for (const char *p : mono_paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);
        else continue;
        g_font_mono = add(p, 28 * k, cfg);
        if (g_font_mono) break;
    }
    // the menu window itself: SWMM+'s fonts and icons (ui_theme.h), as Savage Wind Configuration, at 1080 p's sizes;
    // the FPS counter, overlays and on-screen keyboard keep the fonts above
    UiFonts ui;
    if (ui_theme_fonts(io.Fonts, &ui, latin_ext, 2.0f * k))
        g_menu_font = ui.body, g_menu_font_semi = ui.semibold, g_menu_font_big = ui.bold;
    else {  // (none of its faces: Fira Sans, shipped)
        char med[1024], semi[1024];
        if (rt_resource("FiraSans-Medium.ttf", "third_party/fonts/FiraSans/FiraSans-Medium.ttf", med, sizeof med) &&
            rt_resource("FiraSans-SemiBold.ttf", "third_party/fonts/FiraSans/FiraSans-SemiBold.ttf", semi, sizeof semi)) {
            g_menu_font = add(med, 29 * k, cfg);
            g_menu_font_big = add(semi, 40 * k, cfg);
        }
    }
    // the achievement toasts' title: a book serif in bold (Palatino, Georgia, DejaVu Serif), else Fira's SemiBold
    ImFont *toast_title = NULL;
    const char *serif[] = {"C:/Windows/Fonts/palab.ttf", "C:/Windows/Fonts/georgiab.ttf",
                           "/System/Library/Fonts/Supplemental/Palatino.ttc",
                           "/System/Library/Fonts/Supplemental/Georgia Bold.ttf",
                           "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSerif-Bold.ttf"};
    for (const char *p : serif) {
        if (FILE *f = fopen(p, "rb")) fclose(f);
        else continue;
        if ((toast_title = add(p, 56 * k, cfg))) break;
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    if (!g_menu_font_semi) g_menu_font_semi = g_menu_font;
    ach_ui_fonts(toast_title ? toast_title : g_menu_font_big, g_menu_font);
    g_ach_game_fonts = ach_ui_game_fonts(io.Fonts);  // (their pixels: game_fonts_fill below, once the atlas is built)
    g_hint_font = g_hint_buttons = nullptr;
    g_hint_font_attempted = g_romfs_dir && (g_settings.quick_sort || g_settings.quick_drop || settings_quick_replace() ||
                                            settings_collectibles_map() || g_settings.map_pins);
    g_hint_names = collectibles_names_generation();  // (before the load: names that arrive during it make it again)
    if (g_hint_font_attempted) quick_hint_fonts_load(io.Fonts, &g_hint_font, &g_hint_buttons, g_hint_scale, text_cache_dir());
    game_fonts_fill(io.Fonts);
    g_hint_generation = icons_generation;
}

// Before a frame: another menu language may need other glyphs - the fonts and their texture are made again
extern "C" void vk_imgui_fonts_changed(void);  // (runtime/nvn/vulkan/imgui_glue.cpp)
extern "C" const char *vk_hdr_icc_description(void);  // (runtime/nvn/vulkan/device.c)
extern "C" const char *vk_hdr_output_name(void);
#ifdef SW_METAL
static bool vk_hdr_game_enabled(void) { return true; }  // (no looks there: runtime/looks.h)
#else
extern "C" bool vk_hdr_game_enabled(void);
#endif
// A look is on and used: the tone mapper and the LUT, which it replaces, are greyed
static bool look_used(void) { return g_settings.color_look && !vk_hdr_game_enabled(); }
static void fonts_follow_language(void) {
    bool hint_fonts = g_settings.quick_sort || g_settings.quick_drop || settings_quick_replace() || settings_collectibles_map() ||
                      g_settings.map_pins;
    bool need_hint_fonts = hint_fonts && g_romfs_dir && !g_hint_font_attempted;
    bool icons_changed = hint_fonts && g_hint_generation != glyphs_font_generation();
    // (Collectible hints on the map: the regions' names arrive from the game files after the fonts were made)
    bool names_changed = settings_collectibles_map() && g_hint_font_attempted &&
                         g_hint_names != collectibles_names_generation();
    bool need_ach_fonts = g_romfs_dir && !g_ach_game_fonts;  // (the achievement toasts' game fonts: the romfs is there now)
    int current_fonts_gen = ui_lang_generation() * 10007 + ui_dynamic_generation();
    bool others_same = g_fonts_lang == current_fonts_gen && !need_hint_fonts && !names_changed && !need_ach_fonts &&
        g_font_bake == g_font_bake_want && !(hint_fonts && (g_hint_scale != g_hint_scale_want || quick_hint_fonts_ready()));
    if (others_same && !icons_changed) return;
    uint32_t icons_generation = glyphs_font_generation();
    if (others_same && quick_hint_icons_redraw(ImGui::GetIO().Fonts)) g_hint_generation = icons_generation;
    else load_fonts();
#ifdef SW_METAL
    ImGui_ImplMetal_DestroyFontsTexture();  // (NewFrame makes it again)
#else
    vk_imgui_fonts_changed();
#endif
}

#ifdef SW_METAL
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    load_fonts();
    style_init();
#ifdef SW_METAL
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        case QEvent::FOCUS: io.AddFocusEvent(q.down); break;
        }
    }
}

// Section header: SWMM+'s (ui_theme.h) - the name in the semibold, a line under it
static void header(const char *t) {
    if (opt_collect_section(t)) return;
    ImGui::Dummy(ImVec2(0, ImGui::GetFontSize() * 0.3f));
    ImGui::PushFont(g_menu_font_semi ? g_menu_font_semi : g_font_big);
    if (g_menu_font_semi) ImGui::SetWindowFontScale(15.0f / 14);
    ImGui::TextUnformatted(tr(t));
    ImGui::SetWindowFontScale(1);
    ImGui::PopFont();
    ImGui::Separator();
    ImGui::Spacing();
}

static void hint(const char *t) {
    opt_collect_hint(t);
    if (opt_section_collapsed()) return;  // (its section is folded)
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr(t));
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    if (opt_collect_row(label, NULL)) return false;
    bool go = opt_goto_hit(label);  // (a result of the Search page)
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr(label));
    // SameLine()'s offset counts from the window's left edge: skip the content padding the page card puts there
    ImGui::SameLine(ImGui::GetCurrentWindow()->WindowPadding.x + ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    if (go) ImGui::SetKeyboardFocusHere(), ImGui::SetNavCursorVisible(true), ImGui::SetScrollHereY(0.35f);
    if (ImGui::BeginCombo("##c", tr(names[*value]))) {
        for (int i = 0; i < n; i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(tr(names[i]), i == *value)) { *value = i; changed = true; }
            ImGui::PopID();
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    return changed;
}

static bool toggle(const char *label, bool *v) {
    const char *names[] = {"Off", "On"};
    int i = *v;
    bool ch = choice(label, &i, names, 2);
    *v = i;
    return ch;
}

extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" void renderer_get_scene_scale(float *sx, float *sy);
extern "C" bool renderer_gpu_rtx(void);  // (vulkan/device.c, metal.m)
// Video > Upscaler mode's names, by UPQ_*, and their order on screen (largest render size first). Dynamic is last:
// it is a row the dynamic-resolution setting adds, so the list is one entry shorter while that setting is off.
static const char *const k_upscale_modes[UPQ_COUNT] = {"Ultra Quality", "Quality", "Balanced", "Performance",
                                                       "Ultra Performance", "Native", "Dynamic"};
static const int k_upscale_mode_order[UPQ_COUNT] = {
    UPQ_NATIVE, UPQ_ULTRA, UPQ_QUALITY, UPQ_BALANCED, UPQ_PERFORMANCE, UPQ_ULTRA_PERFORMANCE, UPQ_DYNAMIC};
extern "C" {
#include "../nvn/output_scale.h"
}
// a mode's name: Native is DLAA with DLSS (NVIDIA's name for its 1x)
static const char *upscale_mode_name(int q) {
    return upscale_mode_is_dlaa(q) ? "DLAA" : k_upscale_modes[q];
}

#ifndef SW_METAL
// Colour (runtime/color_grade.h; vulkan/exec.c scene_post), the Video tab's last section: a preset sets the sliders,
// which then show "Custom" when they match none
static void tab_colour(void) {
    opt_section("Colour");
    {
        static std::string names_buf[16];
        const char *names[16];
        bool avail[16];
        int n = g_color_preset_count;
        for (int i = 0; i <= n && i < 16; i++) {
            names_buf[i] = tr(i < n ? g_color_presets[i].name : "Custom");
            names[i] = names_buf[i].c_str();
            avail[i] = i < n;
        }
        static int shown = -1;
        int v = color_preset_current();
        if (v < 0) v = n;  // (custom: shown, never picked)
        if (opt_choice_avail("Colour preset", &v, &shown, names, avail, n + 1, 0,
                             "Ready-made looks for the 3D image, made from the sliders below: Natural is the game's "
                             "own colours, Warm and Cool shift the light, Vivid and Cinematic add contrast, Muted "
                             "calms the colours. The HUD and menus keep their colours.") && v < n)
            color_preset_apply(v);
    }
    float ev = g_settings.color_exposure / 10.0f;
    if (opt_slider("Exposure", &ev, -2, 2, 0.1f, 0, "%+.1f EV",
                   "Makes the 3D image brighter or darker, in stops: +1 EV is twice as bright."))
        g_settings.color_exposure = (int)lroundf(ev * 10);
    opt_int("Contrast", &g_settings.color_contrast, -50, 50, 5, 0, "%+d",
            "More (or less) difference between dark and bright areas. Shadows and highlights keep their detail.");
    opt_int("Saturation", &g_settings.color_saturation, -100, 100, 5, 0, "%+d",
            "How strong the colours are. -100: black and white.");
    opt_int("Temperature", &g_settings.color_temperature, -100, 100, 5, 0, "%+d",
            "The colour of the light: below 0 cooler (bluer), above 0 warmer (more orange).");
    opt_int("Tint", &g_settings.color_tint, -100, 100, 5, 0, "%+d",
            "Below 0 toward green, above 0 toward magenta: evens out a colour cast.");
    // Clarity (runtime/looks.h): in place of the game's tone map and the LUT; the names are their makers' own
    bool look = look_used();
    {
        const char *names[LOOK_MOST + 1];
        int n = look_count();
        for (int i = 0; i < n; i++) names[i] = i ? look_name(i) : tr("Off");
        bool picked, hdr = vk_hdr_game_enabled();
        if (hdr) opt_disable_next();
        opt_list("Clarity", &g_settings.color_look, names, n, 0,
                 hdr ? tr("A look ends at white, so it isn't used while the picture is HDR.")
                     : tr("A whole look for the 3D image, from the presets of Cemu's Clarity pack, by the players who made them. "
                          "It brings its own tone mapper and takes the LUT's place. Bloom and the sliders above still count."),
                 &picked);
    }
    {   // LUT: None, the shipped ones, the player's own (listed again every couple of seconds while shown)
        static int n;
        static uint64_t at;
        if (!n || SDL_GetTicks() - at > 2000) n = color_lut_list(), at = SDL_GetTicks();
        static std::string none;
        none = tr("None");
        const char *names[COLOR_LUT_MAX];
        for (int i = 0; i < n; i++) names[i] = i ? color_lut_name(i) : none.c_str();
        int cur = color_lut_index(g_settings.color_lut);
        char desc[1500];
        snprintf(desc, sizeof desc,
                 tr("A look-up table (LUT) that recolours the 3D image. Savage Wind's own are listed first. Your own LUTs "
                    "go in this folder: .cube files (up to 64 x 64 x 64) and ReShade-style .png strips (1024 x 32, "
                    "4096 x 64). They are listed by file name.\n\n%s"), color_lut_folder());
        bool picked;
        if (look) {
            opt_disable_next();
            snprintf(desc, sizeof desc, "%s", tr("Not used while Clarity is on. Your choice is kept."));
        }
        if (opt_list("LUT", &cur, names, n, 0, desc, &picked))
            snprintf(g_settings.color_lut, sizeof g_settings.color_lut, "%s", color_lut_id(cur));
    }
    opt_indent(1);
    if (!g_settings.color_lut[0] || look) opt_disable_next();
    opt_int("LUT intensity", &g_settings.color_lut_strength, 0, 100, 5, 100, "%d%%",
            "How much of the LUT's look is used: 100% is all of it, 0% none.");
    opt_indent(-1);
    static const char *const filter[FILTER_COUNT] = {
        "Off", "CRT television", "Scanlines", "Composite video", "Old tape", "Black and white TV",
        "LCD grid", "Dot matrix", "Four greens", "Four greys", "Early colour screen", "Mosaic", "216 colours", "Smooth pixels",
        "3D glasses, red and cyan"};
    opt_choice("Screen filter", &g_settings.screen_filter, filter, FILTER_COUNT, 0,
               "Shows the picture as other kinds of screens do: old televisions, handhelds, pixels or 3D glasses. The 3D glasses filter needs glasses with one red and one cyan lens, red on the left eye. Cinema glasses don't work.");
    int f = g_settings.screen_filter;
    opt_indent(1);
    if (!f) opt_disable_next();
    opt_int("Filter strength", &g_settings.screen_filter_strength, 0, 100, 5, 100, "%d%%",
            "How much of the screen filter is used. With 3D glasses, how deep the picture is.");
    if (!filter_is_blocks(f)) opt_disable_next();
    opt_int("Pixel size", &g_settings.screen_filter_size, 2, 24, 1, 5, "%d",
            "How big the pixels of the handheld and pixel filters are.");
    if (!filter_is_tv(f)) opt_disable_next();
    opt_int("Screen curve", &g_settings.screen_filter_curve, 0, 100, 5, 0, "%d%%",
            "How much the glass of the television filters bulges. 0%: flat.");
    if (!f || f == FILTER_GLASSES) opt_disable_next();
    static const char *const hud[] = {"Automatic", "On", "Off"};
    opt_choice("Filter the HUD too", &g_settings.screen_filter_hud, hud, 3, 0,
               "The screen filter also changes the HUD and the menus. Automatic: only the television filters do, because the others make small text hard to read. 3D glasses always leave them flat.");
    opt_indent(-1);
    // Light colours (runtime/light_colour.h): a colour for each kind of light the game draws, live
    opt_section("Light colours");
    if (opt_section_collapsed()) return;
    static const char *const title[LIGHT_KIND_COUNT][4] = {
        {"Lamps and lanterns", "Lamp hue", "Lamp saturation", "Lamp strength"},
        {"Torches and fires", "Fire hue", "Fire saturation", "Fire strength"},
        {"Motorcycle headlight", "Headlight hue", "Headlight saturation", "Headlight strength"}};
    static const char *const desc[LIGHT_KIND_COUNT] = {
        "The colour of the light that lamps and lanterns throw. Their glass, paper lanterns and windows keep their own colour. Game's own: unchanged.",
        "The colour of campfires and standing torches: the flames, the sparks and their light. Embers, fire arrows, other fires and blue flames keep their own colour. A torch carried in hand changes with them. Game's own: unchanged.",
        "The colour of the motorcycle's headlight. Game's own: unchanged."};
    static std::string cnames[16];
    const char *names[16];
    for (int i = 0; i < g_light_colour_count && i < 16; i++) cnames[i] = tr(g_light_colours[i].name), names[i] = cnames[i].c_str();
    for (int k = 0; k < LIGHT_KIND_COUNT; k++) {
        int *f = light_colour_fields(k);
        int c = f[0];
        if (opt_choice(title[k][0], &c, names, g_light_colour_count, 0, desc[k])) light_colour_pick(k, c);
        opt_indent(1);
        if (opt_int(title[k][1], &f[1], 0, 355, 5, 30, "%d\xC2\xB0",  // i18n-skip
                    "The colour, around the colour wheel: 0 red, 120 green, 240 blue. Moving it makes the colour Custom."))
            f[0] = LIGHT_COLOUR_CUSTOM;
        if (opt_int(title[k][2], &f[2], 0, 200, 10, 100, "%d%%",
                    "How strong the colour is: 0% is white light. Moving it makes the colour Custom."))
            f[0] = LIGHT_COLOUR_CUSTOM;
        opt_int(title[k][3], &f[3], 25, 300, 25, 100, "%d%%", "How bright the light is. 100%: the game's.");
        opt_indent(-1);
    }
    if (opt_button("Reset light colours", "All lights back to the game's own colours.")) light_colour_reset(-1);
}
#endif

// Estimate expected GPU VRAM usage in MB from the active video settings so players can see how each option scales
// memory before applying or raising settings above the console baseline.
static int vram_estimate_mb(void) {
    static const int rscale_pct[RSCALE_COUNT] = {50, 75, 100, 125, 150, 200};
    int rs = g_settings.render_scale >= 0 && g_settings.render_scale < RSCALE_COUNT ? rscale_pct[g_settings.render_scale] : 100;
    float up_scale = 1.0f;
    if (g_settings.upscaler != UPSCALE_OFF) {
        static const float up_mul[UPQ_COUNT] = {0.77f, 0.67f, 0.59f, 0.50f, 0.33f, 1.0f, 0.85f};
        int uq = g_settings.upscale_quality >= 0 && g_settings.upscale_quality < UPQ_COUNT ? g_settings.upscale_quality : UPQ_QUALITY;
        up_scale = up_mul[uq];
    }
    float px = (rs / 100.0f) * up_scale;
    int rt_mb = (int)lroundf(260.0f * px * px);
    static const int shadow_mb[SHADOW_COUNT] = {24, 45, 100, 400, 6};  // Console, High, Ultra, Extreme(Savage), Potato
    int sm = g_settings.shadow_res >= 0 && g_settings.shadow_res < SHADOW_COUNT ? shadow_mb[g_settings.shadow_res] : 24;
    int aa_mb = g_settings.antialias == AA_TAA ? 80 : g_settings.antialias == AA_SMAA ? 30 : 0;
    int fg_mb = g_settings.frame_gen ? 150 : 0;
    int text_mb = g_settings.sharper_text == 4 ? 160 : g_settings.sharper_text == 2 ? 40 : 0;
    int menu_mb = g_settings.sharper_menus == 4 ? 120 : g_settings.sharper_menus == 2 ? 30 : 0;
    static const int dd_mb[DRAWDIST_COUNT] = {0, 80, 125, -80};
    int dd = g_settings.draw_distance >= 0 && g_settings.draw_distance < DRAWDIST_COUNT ? dd_mb[g_settings.draw_distance] : 0;
    int grass_mb = !g_settings.grass ? -30 : (g_settings.grass_distance == GRASS_DIST_HIGH ? 30 : 0);
    int hdr_mb = g_settings.hdr == HDR_ON ? 60 : 0;
    // Ray tracing (vulkan/raytrace.c): its buffers (the meshes' vertices and indices, their structures, the build
    // scratch: about 820 MB), the colour cache, and the reflection images at the scene's size
    int ray_mb = 0;
#ifndef SW_METAL
    if (g_settings.rt && rtr_supported())
        ray_mb = 820 + (g_settings.rt_offscreen ? 170 : 0) + (int)lroundf((g_settings.rt_resolution == 1 ? 90.0f : 45.0f) * px * px);
#endif
    int total = 1350 + rt_mb + sm + aa_mb + fg_mb + text_mb + menu_mb + dd + grass_mb + hdr_mb + ray_mb;
    return total < 512 ? 512 : total;
}

static void draw_vram_bar(void) {
    if (opt_section_collapsed()) return;  // (its section is folded)
    int est_mb = vram_estimate_mb();
    int total_mb = 0, budget_mb = 0;
#ifndef SW_METAL
    vram_query_mb(&total_mb, &budget_mb);
#endif
    if (total_mb <= 0) {
        PerfStats ps = {};
        perfmon_snapshot(&ps);
        if (ps.vram_total_mb > 0) total_mb = (int)lroundf(ps.vram_total_mb);
    }
    int cap_mb = budget_mb > 0 ? budget_mb : total_mb;
    float frac = cap_mb > 0 ? (float)est_mb / (float)cap_mb : 0.0f;
    float bar = frac > 1.0f ? 1.0f : frac < 0.0f ? 0.0f : frac;
    ImVec4 fill = frac > 0.90f ? ImVec4(0.86f, 0.24f, 0.20f, 1.0f)
                : frac > 0.70f ? ImVec4(0.90f, 0.66f, 0.18f, 1.0f)
                               : ImVec4(0.24f, 0.72f, 0.42f, 1.0f);
    char label[128];
    if (cap_mb > 0)
        snprintf(label, sizeof label, tr("Estimated VRAM: %d / %d MB (%d%%)"), est_mb, cap_mb, (int)lroundf(frac * 100.0f));
    else
        snprintf(label, sizeof label, tr("Estimated VRAM: ~%d MB"), est_mb);
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, fill);
    ImGui::ProgressBar(cap_mb > 0 ? bar : 0.0f, ImVec2(-FLT_MIN, 0.0f), label);
    ImGui::PopStyleColor();
    if (cap_mb > 0 && frac > 0.90f)
        ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.36f, 1.0f), "%s",
                           tr("Near or above available video memory; lower Shadow resolution or Render scale if performance drops."));
    ImGui::Spacing();
}

static bool g_page_in_game;  // (page_body) the page is drawn in game (the F1 menu), not on the start screen
static bool g_page_game_running;  // (menu_page_draw) Configuration is open beside a running game

// Ray tracing's cost, in orange under the rows that turn it on (the start screen): it only showed at a later start,
// when nobody linked it to the slower frame rate any more (#1363)
static void rt_cost_note(void) {
    if (g_page_in_game || !g_settings.rt || !rtr_supported() || opt_section_collapsed()) return;
    ImGui::TextColored(ImVec4(0.95f, 0.62f, 0.25f, 1.0f), "%s",
                       tr("Ray tracing is heavy: on many graphics cards it costs a lot of frame rate, around half on "
                          "mid-range ones. If the game runs too slowly, turn it off here or pick a preset without RT."));
}

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    // The preset and the video memory estimate above the sections, which all start folded: the player picks a preset,
    // and opens a section to change one setting of it
    opt_fold_sections(false);
    {   // Graphics preset (settings.c k_gpreset): Custom (matching no preset) is shown, never picked
        const char *names[GPRESET_COUNT + 1];
        // (in game only the presets of the kind the game started with: ray tracing is set on the start screen, #1363)
        const int kind = g_page_in_game ? (int)rtr_started_with() : -1, np = graphics_preset_count(kind);
        for (int i = 0; i < np; i++) names[i] = g_gpreset_names[graphics_preset_id(i, kind)];
        names[np] = auto_quality_row_name();
        int p = graphics_preset_row(graphics_preset_current(), kind), cur = p < 0 ? np : p;
        const char *desc = "Sets the draw distance, shadows, upscaler, anti-aliasing, texture filtering and the Advanced "
                           "options at once. Potato: for weak PCs (nearer, smaller shadows, FSR 1, the effects off). "
                           "Original: as on the console. High and Savage: further and sharper, for faster PCs. Console RT, "
                           "High RT and Savage RT: the same with ray tracing, on graphics cards that have it; heavy.";
        const int def = graphics_preset_row(rtr_started_with() && g_page_in_game ? GPRESET_CONSOLE_RT : GPRESET_ORIGINAL, kind);
        if (g_page_in_game) {  // (Custom is only shown: it can't be picked)
            static int shown = -1;
            bool avail[GPRESET_COUNT + 1];
            for (int i = 0; i < np; i++) avail[i] = true;
            avail[np] = false;
            static std::string d2;
            d2 = tr(desc);
            if (rtr_supported()) d2 = d2 + "\n\n" + tr("Ray tracing is changed on the Savage Wind start screen, with the game closed.");
            if (cur == np && auto_quality_shown() >= 0) opt_value_set_next();
            if (opt_choice_avail("Graphics preset", &cur, &shown, names, avail, np + 1, def, d2.c_str(), false))
                graphics_preset_apply(graphics_preset_id(cur, kind));
        } else if (opt_choice("Graphics preset", &cur, names, np + 1, def, desc, false))
            graphics_preset_apply(graphics_preset_id(cur, kind));
        rt_cost_note();
        if (g_page_in_game && auto_quality_row()) set_open(false);
    }
    draw_vram_bar();
    opt_toggle("Transparent graphics menu", &g_settings.transparent_gfx_menu, false,
               "Keep the game visible behind the in-game menu while adjusting Video, Colour, and HDR settings.");
    opt_section("Display");
    bool fs = g_settings.fullscreen;
    if (opt_toggle("Fullscreen", &fs, false, "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
        g_settings.fullscreen = fs;
        g_want_window_apply.store(true);
    }
    {   // Fullscreen mode (settings.h FSMODE_*; runtime/window_size.c winsize_apply)
        static const char *const names[FSMODE_COUNT] = {"Automatic", "Borderless", "Exclusive"};
        int cur = g_settings.fullscreen_mode;
        opt_indent(1);
        if (opt_choice("Fullscreen mode", &cur, names, FSMODE_COUNT, FSMODE_AUTO,
                       "Automatic: borderless at your display's own size, the display switched to the size chosen at "
                       "any other.\n\nBorderless: never switches the display; another size is scaled to the screen. "
                       "Quick to switch away from.\n\nExclusive: the display switched to the size chosen, at its "
                       "highest refresh rate, its own size too.")) {
            g_settings.fullscreen_mode = cur;
            if (g_settings.fullscreen) g_want_window_apply.store(true);
        }
        opt_indent(-1);
    }
    {   // Monitor (runtime/window_size.c): Automatic, then the displays connected (and the one set, while it isn't)
        WinDisplay ds[WINDISPLAY_MAX];
        static char names_buf[WINDISPLAY_MAX + 2][96];
        const char *names[WINDISPLAY_MAX + 2];
        int n = windisplay_list(ds), cur = windisplay_target(), gone = -1;
        names[0] = "Automatic";
        for (int i = 0; i < n; i++) {
            windisplay_name(&ds[i], i + 1, tr("primary"), names_buf[i + 1], sizeof names_buf[i + 1]);
            names[i + 1] = names_buf[i + 1];
        }
        if (g_settings.display > 0 && !cur) {
            snprintf(names_buf[n + 1], sizeof names_buf[n + 1], tr("%s (not connected)"), g_settings.display_name);
            names[n + 1] = names_buf[n + 1];
            cur = gone = n + 1;
        }
        int pick = cur;
        if (opt_choice("Monitor", &pick, names, n + 1 + (gone >= 0), 0,
                       "The monitor the game is shown on, in a window or fullscreen. Automatic: where the window is "
                       "(the primary monitor at start). A monitor that isn't connected is Automatic until it is.") &&
            pick != gone) {
            windisplay_set(pick);
            g_want_window_apply.store(true);
        }
    }
    {   // Window size (runtime/window_size.c): the sizes the display can show, its own first, then grouped by shape
        WinSize list[WINSIZE_MAX];
        static char names_buf[WINSIZE_MAX][64];
        const char *names[WINSIZE_MAX];
        int n = winsize_list(list, g_settings.fullscreen), cur = 0, def = 0;
        WinSize e = winsize_effective(g_settings.fullscreen), d = winsize_default(g_settings.fullscreen);
        WinSize desk = winsize_desktop();
        for (int i = 0; i < n; i++) {
            winsize_name(list[i], tr("native"), names_buf[i], sizeof names_buf[i]);
            names[i] = names_buf[i];
            if (list[i].w == e.w && list[i].h == e.h) cur = i;
            if (list[i].w == d.w && list[i].h == d.h) def = i;
        }
        char desc[600];
        snprintf(desc, sizeof desc, tr("The size of the game's window, or of the screen in fullscreen. Only the sizes your "
                                       "display can show: its own first, then grouped by shape. Any shape other than 16:9 "
                                       "is filled with Fill wide screens on; off, it keeps 16:9 with bars.\n\nYour display: %d x %d."), desk.w, desk.h);
        bool picked;
        if (opt_list("Window size", &cur, names, n, def, desc, &picked)) {  // (past either end: the other one)
            g_settings.window_w = list[cur].w, g_settings.window_h = list[cur].h;
            if (picked) g_want_window_apply.store(true);
            else menu_request_window_size_apply();  // (stepping: the size where it stops)
        }
        static char size_buf[32];
        static int synced_w, synced_h;
        if (!opt_text_editing("Custom window size") && (synced_w != e.w || synced_h != e.h)) {
            snprintf(size_buf, sizeof size_buf, "%dx%d", e.w, e.h);  // (i18n-skip: format)
            synced_w = e.w, synced_h = e.h;
        }
        if (opt_text("Custom window size", size_buf, sizeof size_buf, tr("e.g. 1920x1080"),
                     "Enter a custom width and height (e.g. 2560x1080) for any resolution or aspect ratio.")) {
            int w = 0, h = 0;
            char trailing = 0;
            if (sscanf(size_buf, " %d %*[xX*] %d %c", &w, &h, &trailing) == 2 &&  // (i18n-skip: format)
                w >= 320 && h >= 240 && w <= 16384 && h <= 16384) {
                g_settings.window_w = w;
                g_settings.window_h = h;
                synced_w = w, synced_h = h;
                snprintf(size_buf, sizeof size_buf, "%dx%d", w, h);  // (i18n-skip: format)
                g_want_window_apply.store(true);
                settings_save();
            } else {
                snprintf(size_buf, sizeof size_buf, "%dx%d", e.w, e.h);  // (i18n-skip: format)
            }
        }
    }
    {   // Fill wide screens (runtime/nvn/output_scale.c rt_persp)
        bool wv = g_settings.wide_view;
        if (opt_toggle("Fill wide screens", &wv, true,
                       "On a window or screen that isn't 16:9 the game shows more of the world instead of black bars: "
                       "to the sides when it's wider (21:9, 32:9), above and below when it's taller (16:10, 4:3). "
                       "The HUD stays 16:9 in the middle; the pause menu, the map and the start screen are shown "
                       "16:9."))
            g_settings.wide_view = wv;
    }
    opt_toggle("Cutscenes at 16:9", &g_settings.cutscenes_16_9, false,
               "Keeps in-engine cutscenes at 16:9 with bars instead of filling wider or taller screens.");
    {   // Field of view (runtime/nvn/output_scale.c rt_persp)
        static const int fov[] = FOV_CHOICES;
        enum { NV = sizeof fov / sizeof fov[0] };
        static char names_buf[NV][16];
        const char *names[NV];
        int cur = 0, def = 0;
        for (int i = 0; i < NV; i++) {
            snprintf(names_buf[i], sizeof names_buf[i], "%d%%", fov[i]);
            names[i] = names_buf[i];
            if (fov[i] == g_settings.fov) cur = i;
            if (fov[i] == 100) def = i;
        }
        if (opt_choice("Field of view", &cur, names, NV, def,
                       "How much of the world the camera shows in play: 100% is the game's own. Cutscenes and "
                       "conversations keep theirs.", false))
            g_settings.fov = fov[cur];
    }
    {
        float tsz = (float)g_settings.menu_text_size;
        if (opt_slider("Overlay text size", &tsz, 80, 150, 5, 100, "%g%%",
                       "Scale of the text and controls in this F1 overlay."))
            g_settings.menu_text_size = (int)lroundf(tsz);
    }
    opt_toggle("Remember menu position", &g_settings.menu_remember_pos, false,
               "Keep the selected option and scroll position when reopening this F1 overlay.");
    {   // Menu cursor speed
        static const int speeds[] = MENU_SPEED_CHOICES;
        enum { NV = sizeof speeds / sizeof speeds[0] };
        static char names_buf[NV][16];
        const char *names[NV];
        int cur = 0, def = 0;
        for (int i = 0; i < NV; i++) {
            snprintf(names_buf[i], sizeof names_buf[i], "%d%%", speeds[i]);
            names[i] = names_buf[i];
            if (speeds[i] == 100) def = i;
        }
        cur = def;
        for (int i = 0; i < NV; i++)
            if (speeds[i] == g_settings.menu_speed) cur = i;
        if (opt_choice("Menu cursor speed", &cur, names, NV, def,
                       "How fast the cursor and transitions move in menus, inventory, and the map.", false))
            g_settings.menu_speed = speeds[cur];
    }
    {   // Draw distance (runtime/draw_distance.c)
        // (Potato first, the nearest: order maps a row to DRAWDIST_*)
        static const char *const names[DRAWDIST_COUNT] = {"Potato", "Original", "High", "Savage"};  // (ini: medium, high)
        static const int order[DRAWDIST_COUNT] = {DRAWDIST_POTATO, DRAWDIST_ORIGINAL, DRAWDIST_MEDIUM, DRAWDIST_HIGH};
        int cur = 1;
        for (int i = 0; i < DRAWDIST_COUNT; i++)
            if (order[i] == g_settings.draw_distance) cur = i;
        if (opt_choice("Draw distance", &cur, names, DRAWDIST_COUNT, 1,
                       "How far out grass, trees, rocks, buildings and enemies appear. Higher costs more CPU and GPU time. "
                       "Potato: nearer than on the console, for weak PCs. "
                       "Savage: rocks, buildings and creatures from further away than High, distant landmarks from twice "
                       "as far as on the console, and objects fade in instead of popping up. It costs a little more GPU "
                       "time; for a stronger PC.",
                       true))
            g_settings.draw_distance = order[cur];
    }
    {   // Frame rate (runtime/hle/framepace.c)
        const int *fps;
        const int NF = fps_choices(&fps);
        static char names_buf[FPS_CHOICES_MAX][32];
        const char *names[FPS_CHOICES_MAX + 1];  // (the rates, then Match display; a handheld has only the rates)
        int cur = 0, def = 0;
        for (int i = 0; i < NF; i++) {
            if (fps[i]) snprintf(names_buf[i], sizeof names_buf[i], tr("%d FPS"), fps[i]);
            names[i] = fps[i] ? names_buf[i] : "Off";
            if (fps[i] == g_settings.fps_limit) cur = i;
            if (fps[i] == FPS_DEFAULT) def = i;
        }
        names[NF] = "Match display";
        if (g_settings.fps_display) cur = NF;
        std::string desc = tr("How many pictures a second the game draws. The game itself runs at the same speed at "
                              "every rate (the console runs it at 30). Higher rates need a faster computer. Menus, "
                              "cutscenes and conversations use it too, and videos play at their own speed. Off: as "
                              "many as the computer can draw.");
        int hz = (int)lroundf(winsize_refresh_rate());
        if (hz > 0) {
            char line[200];
            snprintf(line, sizeof line, tr("Your display refreshes %d times a second: a rate above that shows no more "
                                           "pictures, and one that divides it evenly is the smoothest."), hz);
            desc += std::string("\n\n") + line;
        }
        if (opt_choice("Frame rate", &cur, names, NF + (settings_handheld() ? 0 : 1), def, desc.c_str(), false)) {
            g_settings.fps_display = cur == NF;
            if (g_settings.fps_display) settings_fps_for_display(winsize_refresh_rate());
            else g_settings.fps_limit = fps[cur];
        }
    }
    {   // VSync (settings.h VSYNC_*: runtime/nvn/vulkan/device.c, runtime/hle/framepace.c)
        static const char *const names[VSYNC_COUNT] = {"On", "Fast", "Adaptive", "Off"};
        std::string desc = tr("On: no tearing; the game waits for the display. With G-SYNC or FreeSync the display "
                              "waits for the game instead: each frame shows as soon as it's ready, and the frame rate "
                              "stays a little under the display's refresh rate. Fast: no tearing and no waiting: each "
                              "refresh shows the newest frame. Adaptive: as On, but a frame that comes late shows at "
                              "once and may tear. Off: each frame shows at once: the least delay, but it tears.");
        float hz = winsize_refresh_rate();
        if (hz >= 30) {
            char line[200];
            snprintf(line, sizeof line,
                     tr("With On and Adaptive, the frame rate on this display goes up to about %d FPS."),
                     (int)lroundf(hz - hz * hz / 3600));
            desc += std::string("\n\n") + line;
        }
        opt_choice("VSync", &g_settings.vsync, names, VSYNC_COUNT, VSYNC_DEFAULT, desc.c_str(), false);
    }
    static const char *const perf_names[] = {"Off", "FPS", "Full"};
    opt_choice("Performance overlay", &g_settings.perf_overlay, perf_names, 3, PERF_OFF,
               "FPS: the frame rate and frame time. Full: also CPU, memory and GPU load and temperatures, a "
               "frame time graph and Link's coordinates. F10 switches between them while you play.");

    opt_section("Rendering");
    {   // Upscaler: Off, this OS's spatial upscaler (its modes on the row below), DLSS where NGX runs, and FSR 3 still
        // to come. Values that can't be picked are shown greyed; stepping onto them keeps the one in use.
        // The modes wait for render-target scaling (upscale_modes_available): until then the upscaler brings the
        // game's own 1920 x 1080 image to a bigger window.
        std::string fsr3 = upscaler_available(UPSCALE_FSR3) ? std::string(tr("AMD FSR 3"))
                                                            : std::string(tr("FSR 3")) + " " + tr("(coming soon)");
        std::string fsr4 = upscaler_available(UPSCALE_FSR4)
                               ? std::string(tr("AMD FSR 4"))
                               : std::string(tr("FSR 4")) + " " + tr(fsr4_why_not());
        std::string dlss = upscaler_available(UPSCALE_DLSS) ? std::string(tr("DLSS")) :
                           std::string(tr("DLSS")) + " " +
                               tr(dlss_fetch_missing() ? "(download it in Savage Wind Configuration)" : "(NVIDIA RTX only)");
        std::string xess = upscaler_available(UPSCALE_XESS) ? std::string(tr("Intel XeSS")) :
                           std::string(tr("Intel XeSS")) + " " +
                               tr(xess_fetch_missing() ? "(download it in Savage Wind Configuration)" : "(libxess.dll needed)");
#ifdef SW_METAL
        const char *ups[] = {"Off", "MetalFX"};
        static const int ups_value[] = {UPSCALE_OFF, UPSCALE_METALFX};
        const char *ud = "How the game's image (1920 x 1080) is scaled up to a bigger window. Off: plain (bilinear) "
                         "scaling. MetalFX: Apple's upscaler, sharper.\n\nRendering below the window's size (the modes "
                         "below) is coming in a later version.";
#else
        const char *ups[] = {"Off", "AMD FSR 1", fsr3.c_str(), fsr4.c_str(), dlss.c_str(), xess.c_str()};
        static const int ups_value[] = {UPSCALE_OFF, UPSCALE_FSR1, UPSCALE_FSR3, UPSCALE_FSR4, UPSCALE_DLSS, UPSCALE_XESS};
        // (the FSR 3 paragraph on its own: the first one keeps its translations)
        static std::string uds;
        uds = std::string(tr("Off: the 3D image renders at the window's resolution. AMD FSR 1: it renders smaller (the mode "
                             "below), then FSR 1's edge-aware upscaling and sharpening bring it to the window. The HUD and "
                             "menus always render at the window's resolution.")) + "\n\n" +
              (upscaler_available(UPSCALE_FSR3)
                   ? tr("AMD FSR 3: it renders smaller and builds the full-resolution image from the frames before, "
                        "following the game's motion: sharper and steadier than FSR 1, and anti-aliased (Anti-aliasing "
                        "has no effect with it). Sharpening sets its own sharpening.")
                   : tr("AMD FSR 3 is coming in a later version."));
        if (upscaler_available(UPSCALE_FSR4))  // (its own paragraph: the ones above keep their translations)
            uds += std::string("\n\n") + tr("AMD FSR 4: like FSR 3, but AMD's machine learning rebuilds the image. For AMD Radeon "
                                              "graphics cards on Windows. Sharpening sets its own sharpening.");
        uds += std::string("\n\n") + tr("NVIDIA DLSS: like FSR 3, but NVIDIA's machine learning rebuilds the image. For NVIDIA "
                                          "RTX graphics cards on Windows and Linux, with NVIDIA's DLSS library, which Savage Wind "
                                          "Configuration downloads.") +
               " " + tr("Its DLAA mode keeps the full resolution and only smooths edges.");  // (own key: the one above keeps its translations)
        if (upscaler_available(UPSCALE_XESS))  // (its own paragraph: the ones above keep their translations)
            uds += std::string("\n\n") + tr("Intel XeSS: like FSR 3, but Intel's machine learning rebuilds the image. It runs on "
                                              "every graphics card with DP4a (any recent GPU), with libxess.dll next to the game. "
                                              "Sharpening has no effect with it.");
        const char *ud = uds.c_str();
#endif
        enum { NU = sizeof ups_value / sizeof ups_value[0] };
        bool avail[NU];
        int ui = 0;
        for (int i = 0; i < NU; i++) {
            avail[i] = upscaler_available(ups_value[i]);
            if (ups_value[i] == g_settings.upscaler) ui = i;
        }
        static int shown = -1;
        int udef = 0;  // (the reset value: UPSCALE_DEFAULT)
        for (int i = 0; i < NU; i++) if (ups_value[i] == UPSCALE_DEFAULT) udef = i;
        if (opt_choice_avail("Upscaler", &ui, &shown, ups, avail, NU, udef, ud))
            g_settings.upscaler = ups_value[ui], render_scale_fit();  // (FSR 3 / 4, XeSS, DLSS: up to 100%)
        // The highlight can sit on a greyed technology that was not stored. The mode row follows that highlight:
        // Off and grey while we don't have it; its presets once an enabled one is chosen.
        int preview = shown >= 0 && shown < NU ? ups_value[shown] : g_settings.upscaler;
        bool tech_on = upscale_modes_available() && preview != UPSCALE_OFF && upscaler_available(preview);
        bool modes_ok = tech_on;
        const int nm = UPQ_COUNT;
        std::string mode_names[UPQ_COUNT];
        const char *mn[UPQ_COUNT];
        bool mavail[UPQ_COUNT];
        int mi = 2, mdef = 2;  // UPQ_QUALITY's position in k_upscale_mode_order
        for (int i = 0; i < nm; i++) {
            int q = k_upscale_mode_order[i];
            mode_names[i] = modes_ok ? tr(upscale_mode_name(q))
                                     : std::string(tr(upscale_mode_name(q))) + " " + tr("(coming soon)");
            int rw, rh, bw, bh;  // (the size this mode renders, next to its name, against the window)
            if (modes_ok && upscale_mode_pixels(q, &rw, &rh, &bw, &bh)) {
                char extra[64];
                if (rw == bw && rh == bh) snprintf(extra, sizeof extra, "  (%d x %d)", rw, rh);
                else snprintf(extra, sizeof extra, "  (%d x %d / %d x %d)", rw, rh, bw, bh);
                mode_names[i] += extra;
            }
            mn[i] = mode_names[i].c_str();
            mavail[i] = modes_ok && upscale_mode_offered(q);
            if (q == g_settings.upscale_quality) mi = i;
            if (q == UPQ_QUALITY) mdef = i;
        }
        int rw, rh, bw, bh;  // the mode now chosen, against Video > Window size (not the scene's last frame)
        char rendering[160];
        if (modes_ok && upscale_mode_pixels(g_settings.upscale_quality, &rw, &rh, &bw, &bh))
            snprintf(rendering, sizeof rendering, tr("Renders at %d x %d of the %d x %d window."), rw, rh, bw, bh);
        else
            snprintf(rendering, sizeof rendering, "%s", "");
        // (the first mode by the name the row gives it: DLAA with DLSS)
        std::string md = std::string(upscale_mode_is_dlaa(UPQ_NATIVE)
                                         ? tr("How much smaller the game renders before the upscaler brings it to the "
                                              "window, on each side: DLAA 1x, Ultra Quality 1.3x, Quality 1.5x, Balanced "
                                              "1.7x, Performance 2x, Ultra Performance 3x. Smaller is faster and softer.")
                                         : tr("How much smaller the game renders before the upscaler brings it to the "
                                              "window, on each side: Native 1x (FSR 3, FSR 4 and XeSS), Ultra Quality "
                                              "1.3x, Quality 1.5x, Balanced 1.7x, Performance 2x, Ultra Performance 3x. "
                                              "Smaller is faster and softer.")) +
                         "\n\n" + tr("Dynamic: renders the 3D scene smaller when frames are slow, sharper when they "
                                     "aren't; stays full size where that gains nothing.") +
                         (!modes_ok ? std::string("\n\n") + tr("Coming in a later version.")
                                    : rendering[0] ? std::string("\n\n") + rendering : std::string());
        opt_indent(1);
        static int mshown = -1, mode_for = -2;
        if (mode_for != preview) mode_for = preview, mshown = -1;  // (the list changes: DLAA appears with DLSS)
        if (!tech_on) {
            const char *off_names[] = {"Off"};
            bool off_avail = false;
            int z = 0;
            opt_disable_next();
            opt_choice_avail("Upscaler mode", &z, &mshown, off_names, &off_avail, 1, 0,
                             "Only with an upscaler: choose one above first.");
        } else if (opt_choice_avail("Upscaler mode", &mi, &mshown, mn, mavail, nm, mdef, md.c_str()))
            g_settings.upscale_quality = k_upscale_mode_order[mi], render_scale_fit();  // (Native, DLAA: 100%)
        if (!g_page_in_game) {
            static const char *const presets[DLSS_PRESET_OPT_COUNT] = {"Auto", "CNN (E)", "Transformer (K)"};
            bool disabled = g_page_game_running || g_settings.upscaler != UPSCALE_DLSS;
            const char *desc = g_page_game_running
                ? "Close the game to change the DLSS model. It is read once when the game starts."
                : "Auto picks CNN (E) on RTX 20/30 and Transformer (K) on RTX 40+. Transformer costs more on RTX 20/30 cards (e.g. 5.1 ms vs 2.0 ms in 4K Quality on RTX 3060).";
            if (disabled) opt_disable_next();
            opt_choice("DLSS preset", &g_settings.dlss_preset, presets, DLSS_PRESET_OPT_COUNT, DLSS_PRESET_OPT_AUTO, desc);
        }
        opt_indent(-1);
    }
#ifdef SW_METAL
    static const char *aa[] = {"Off", "SMAA"};
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, 2, AA_OFF,
               "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and "
               "blends only along them, so textures stay sharp. Most useful with an upscaler.");
#else
    {   // (the TAA sentence on its own: the first one keeps its translations)
        static const char *aa[] = {"Off", "FXAA", "SMAA", "TAA"};  // (settings.h AA_ROW_*)
        static std::string d;
        d = std::string(tr("FXAA: the game's own, as on the console: cheap, a little soft.")) + " " + std::string(tr("Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the "
                           "edges and blends only along them, so textures stay sharp. Most useful with an upscaler.")) +
            " " + tr("TAA: blends each frame with the ones before it, following the game's motion, so edges stay "
                     "smooth and stop shimmering; slightly softer, use it with Sharpening.");
        if (rt_temporal_upscaler()) {  // (FSR 3 / 4, XeSS, DLSS smooth edges themselves: the row shows the upscaler, greyed)
            const char *one[] = {rt_temporal_upscaler_name()};
            int z = 0;
            d += std::string(" ") + tr("Off while FSR 3, FSR 4, XeSS or DLSS is on: they smooth edges themselves.");
            opt_disable_next();
            opt_choice("Anti-aliasing", &z, one, 1, 0, d.c_str());
        } else {
            int row = settings_aa_row();
            if (opt_choice("Anti-aliasing", &row, aa, AA_ROW_COUNT, AA_ROW_FXAA, d.c_str())) settings_aa_row_set(row);
        }
    }
    // the wet lighting passes' sun glare (maxwell/translate.c maxwell_wet_lighting)
    opt_toggle("Wet grass fix", &g_settings.wet_fix, false,
               "In rain with the sun out, the game's wet lighting blows grass and roofs out to white. On: most of that "
               "glare goes, and the grass keeps its colour and a soft sheen. Applies from the next start.");
    {   // the night sky's stars (maxwell/translate.c maxwell_stars): their translations, made at the start
        static const char *const stars[STARS_COUNT] = {"Original", "Bright", "Brighter", "Brightest"};
        opt_choice("Stars", &g_settings.stars, stars, STARS_COUNT, STARS_BRIGHTEST,
                   "How bright the night sky's stars are. Original: as the game draws them. From the next start.", false);
    }
    {   // supersampling (nvn/output_scale.c): applies at once
        // (FSR 3 / 4, XeSS, DLSS: up to 100%, in Native and DLAA 100%: output_scale.c render_scale_offered; the sentence
        //  on its own, the first keeps its translations)
        static const char *const rscale[] = {"50%", "75%", "100%", "125%", "150%", "200%"};
        render_scale_fit();  // (a value stored before shows as the 100% it runs at)
        bool ravail[RSCALE_COUNT];
        for (int i = 0; i < RSCALE_COUNT; i++) ravail[i] = render_scale_offered(i);
        std::string rd = tr("Below 100% the game renders at a lower resolution than the window and is scaled up to it: "
                            "faster, but blurrier (50% is a quarter of the pixels, for weak graphics cards). Above 100% "
                            "it renders at a higher resolution and is scaled down to it, the cleanest way to smooth edges "
                            "and shimmer. 200% is 4x the pixels: for fast graphics cards.");
        if (rt_temporal_upscaler())
            rd += std::string(" ") + tr("With FSR 3, FSR 4, XeSS or DLSS it stops at 100%, because they can't use an "
                                        "image bigger than the window. In Native and DLAA modes it's always 100%.");
        static int rshown = -1;
        if (opt_choice_avail("Render scale", &g_settings.render_scale, &rshown, rscale, ravail, RSCALE_COUNT, RSCALE_100,
                             rd.c_str(), false))
            render_scale_chosen();
    }
#ifndef SW_METAL
    {   // Anisotropic filtering and sharpening (Vulkan: vulkan/textures.c sampler_aniso, vulkan/exec.c scene_post)
        static const char *const aniso[] = {"Off", "2x", "4x", "8x", "16x"};
        opt_choice("Anisotropic filtering", &g_settings.anisotropy, aniso, 5, 1,
                   "Keeps the textures of ground, paths and walls sharp where you look along them into the distance. "
                   "Off: the game's own filtering, as on the console. 16x is the sharpest and costs very little on a PC "
                   "graphics card.", false);
        static const char *const tex_lod[] = {"Default", "Sharp", "Sharper", "Ultra"};
        opt_choice("Texture sharpness", &g_settings.tex_lod_bias, tex_lod, TEX_LOD_COUNT, 0,
                   "Pulls forward mipmap levels on 3D textures for increased clarity on surfaces and distant objects. "
                   "Sharp uses a -0.5 bias, Sharper uses -1.0, and Ultra uses -1.5.", false);
        static const char *const sharp[] = {"Off", "10%", "20%", "30%", "40%", "50%", "60%", "70%", "80%", "90%", "100%"};
        opt_choice("Sharpening (AMD CAS)", &g_settings.sharpening, sharp, 11, 0,
                   "AMD FidelityFX CAS sharpens the 3D image after the upscaler (or at the window's resolution with the "
                   "upscaler off), before the HUD is drawn over it: edges get crisper without halos. Most useful with "
                   "AMD FSR 1.", false);
        // Frame generation: AMD FSR 3 (vulkan/framegen.cpp) or NVIDIA DLSS (vulkan/dlss.c, greyed off RTX 40
        // and later); the frame rate counts the presented frames (framepace.c)
        std::string fg_dlss = frame_gen_available(FG_DLSS) ? std::string(tr("NVIDIA DLSS")) :
                              std::string(tr("NVIDIA DLSS")) + " " +
                                  tr(dlss_fetch_missing() ? "(download it in Savage Wind Configuration)" : "(NVIDIA RTX 40 and later)");
        const char *fgn[] = {"Off", "AMD FSR 3", fg_dlss.c_str()};
        bool fg_avail[FG_COUNT];
        for (int i = 0; i < FG_COUNT; i++) fg_avail[i] = frame_gen_available(i);
        static int fg_shown = -1;
        std::string fg_desc = tr("Makes a frame between each two the game draws: about twice the frames on screen. The "
                         "frame rate above counts them all, so the game itself draws half of it (60 with 120) and the "
                         "controls answer as at that rate, a little later. In play only: the menus and the map show "
                         "the game's own frames. AMD FSR 3 runs on any graphics card; fast moves can leave faint "
                         "smears around Link and what moves on its own. NVIDIA DLSS: NVIDIA's AI frame generation, "
                         "on NVIDIA RTX 40 and later graphics cards.");
        if (dynamic_fg_no_gain())  // (not the upscaler's Dynamic mode: this is a hint, nothing is switched off)
            fg_desc += std::string("\n\n") + tr("It is not adding frames here: the upscaler's Dynamic mode would "
                                                "switch it off automatically.");
        else if (dynamic_fg_disabled())
            fg_desc += std::string("\n\n") + tr("The upscaler's Dynamic mode switched it off: it had no net gain.");
        opt_choice_avail("Frame generation", &g_settings.frame_gen, &fg_shown, fgn, fg_avail, FG_COUNT, FG_OFF,
                         fg_desc.c_str());
        // DLSS's multi frame generation: 3x and 4x where the GPU makes that many (RTX 50); greyed with the others
        const char *multn[] = {"2x", "3x", "4x"};
        bool mult_avail[FG_MULT_MAX - FG_MULT_MIN + 1];
        for (int i = 0; i <= FG_MULT_MAX - FG_MULT_MIN; i++) mult_avail[i] = frame_gen_mult_available(FG_DLSS, FG_MULT_MIN + i);
        int mi = (g_settings.frame_gen_mult >= FG_MULT_MIN ? g_settings.frame_gen_mult : FG_MULT_MIN) - FG_MULT_MIN;
        static int mult_shown = -1;
        if (g_settings.frame_gen != FG_DLSS) opt_disable_next();
        if (opt_choice_avail("Frame generation multiplier", &mi, &mult_shown, multn, mult_avail,
                             FG_MULT_MAX - FG_MULT_MIN + 1, 0,
                             "NVIDIA DLSS only: the frames on screen for each the game draws. 3x and 4x (NVIDIA RTX 50 "
                             "and later) make two or three frames between each two: the game draws a third or a "
                             "quarter of the frame rate above (40 or 30 with 120), and the controls answer at that "
                             "rate. Best with a high refresh rate display."))
            g_settings.frame_gen_mult = FG_MULT_MIN + mi;
        static const int fg_base_vals[] = FG_BASE_FPS_CHOICES;
        static const int fg_base_n = (int)(sizeof fg_base_vals / sizeof *fg_base_vals);
        static char fg_base_buf[fg_base_n][32];
        const char *fg_base_names[fg_base_n];
        int fg_bi = 0;
        for (int i = 0; i < fg_base_n; i++) {
            if (fg_base_vals[i]) snprintf(fg_base_buf[i], sizeof fg_base_buf[i], tr("%d FPS"), fg_base_vals[i]);
            fg_base_names[i] = fg_base_vals[i] ? fg_base_buf[i] : "Automatic";
            if (fg_base_vals[i] == g_settings.fg_base_fps) fg_bi = i;
        }
        if (g_settings.frame_gen == FG_OFF) opt_disable_next();
        if (opt_choice("Frame generation base FPS", &fg_bi, fg_base_names, fg_base_n, 0,
                       "Caps the game's internal frame rate while Frame generation is on (e.g. 60 internal FPS "
                       "generated up to 120), saving power and avoiding high-FPS physics quirks. Automatic scales down "
                       "from the target frame rate."))
            g_settings.fg_base_fps = fg_base_vals[fg_bi];
        // NVIDIA Reflex (vulkan/reflex.c): greyed where the driver has no VK_NV_low_latency2
        static const char *const reflexn[] = {"Off", "On", "On + Boost"};
        std::string reflex_desc = tr("NVIDIA's low latency mode: the game waits at the start of each frame instead of "
                                     "after it, so what you press reaches the screen sooner, most when the graphics card "
                                     "is the limit or with frame generation. It can cost a few frames per second and "
                                     "make frame times less even, most with frame generation, so it is off by default. "
                                     "On + Boost also keeps the graphics card's clocks up.");
        if (!reflex_available())
            reflex_desc += std::string("\n\n") + tr("Your graphics card or driver doesn't offer NVIDIA Reflex.");
        if (!reflex_available()) opt_disable_next();
        opt_choice("NVIDIA Reflex", &g_settings.reflex, reflexn, REFLEX_COUNT, REFLEX_OFF, reflex_desc.c_str());
    }
#endif
    opt_toggle("Asynchronous shaders", &g_settings.async_shaders, true,
               "On (default): the game never waits for a new shader to compile: what needs one still compiling is "
               "left out until it is ready, usually one frame (an effect pops in a frame late). Pictures the game "
               "draws only once (the save file's screenshot, the pause menu's background, terrain tiles) still wait "
               "for theirs. Off: every draw waits for its shader, a short stutter the first time an effect appears.");
    // shadow resolution (its own block)
    // (Potato first, the smallest: order maps a row to SHADOW_*)
    static const char *shadow[] = {"Potato (448)", "Console (896)", "High (2048)", "Ultra (4096)", "Savage (8192)"};
    static const int shadow_order[SHADOW_COUNT] = {SHADOW_POTATO, SHADOW_CONSOLE, SHADOW_HIGH, SHADOW_ULTRA, SHADOW_EXTREME};
    int shadow_row = 1;
    for (int i = 0; i < SHADOW_COUNT; i++)
        if (shadow_order[i] == g_settings.shadow_res) shadow_row = i;
    opt_choice("Shadow resolution", &shadow_row, shadow, SHADOW_COUNT, 1,
               "The size of the maps the sun's shadows are drawn from. Console: the game's own, 896 x 896. High (2048), "
               "Ultra (4096) and Savage (8192) give sharper shadow edges (Link, trees, buildings) for more GPU time "
               "and video memory (Ultra: about 100 MB, Savage: about 400 MB). Savage is very heavy where there is a lot "
               "of foliage: in a forest it can cut the frame rate to a third, even on a fast GPU. Ultra or lower suits "
               "most GPUs. Potato (448): softer edges, for weak GPUs.");
    g_settings.shadow_res = shadow_order[shadow_row];
    {   // the game's font sheets enlarged (runtime/nvn/text_upscale.c): read when the game starts
        static const char *text[] = {"Off", "2x", "4x"};
        int cur = g_settings.sharper_text / 2;
        if (opt_choice("Sharper text", &cur, text, 3, 0,
                       "Makes the game's letters sharper on 1440p and 4K screens. It takes effect the next time you start "
                       "the game. This is an upscale made on your computer from the game's own letters, not Nintendo's "
                       "original art: the shapes are kept, but they aren't exactly as drawn. 4x takes a moment longer to "
                       "start and uses more video memory.", false))
            g_settings.sharper_text = cur * 2;
    }
    {   // the menus' one-channel textures enlarged the same way (runtime/nvn/text_upscale.c): read when the game starts
        static const char *menus[] = {"Off", "2x", "4x"};
        int cur = g_settings.sharper_menus / 2;
        if (opt_choice("Sharper menus", &cur, menus, 3, 0,
                       "Makes the shapes and frames of the game's menus (panels, borders, icons drawn in one colour) "
                       "sharper on 1440p and 4K screens. It takes effect the next time you start the game. This is an "
                       "upscale made on your computer from the game's own art, not Nintendo's original art.", false))
            g_settings.sharper_menus = cur * 2;
    }
    // Advanced (vulkan/exec.c: bloom's and the distance blur's draws; CMD_REPORT_COUNTER: dynamic resolution)
    {   // Ray tracing (vulkan/raytrace.c), as the game's Options screen's rows; a section of its own after Rendering's rows
        // (in the middle of them, the folding sections put Render scale to Sharper menus under it)
        // In game (the F1 menu) every row is greyed: the game runs with ray tracing as it started; the start screen
        // changes it, and PLAY then starts the game again with it (main.c, #1363)
        bool can = rtr_supported() && !g_page_in_game;
        const char *no = !rtr_supported() ? "Your graphics card doesn't support ray tracing."
                                          : "Ray tracing is changed on the Savage Wind start screen, with the game closed.";
        opt_section("Ray tracing");
        rt_cost_note();
        if (!can) opt_disable_next();
        opt_toggle("Ray tracing", &g_settings.rt, false,
                   can ? "Traces rays for the effects below. Needs a graphics card with ray tracing; heavy. From the next start." : no);
        bool sub = can && g_settings.rt;
        if (!sub) opt_disable_next();
        opt_toggle("Ray-traced shadows", &g_settings.rt_shadows, true,
                   can ? "The sun's shadows traced: sharp where things touch, soft further away. From the next start." : no);
        if (!sub) opt_disable_next();
        opt_toggle("Ray-traced reflections", &g_settings.rt_reflections, true, can ? "Water reflects the world around it, and Link. From the next start." : no);
        if (!sub) opt_disable_next();
        opt_toggle("Reflections on opaque surfaces", &g_settings.rt_opaque, true, can ? "Shiny materials the game gives no reflection, such as metal gear, reflect what is around them. Turning it on: from the next start." : no);
        if (!sub) opt_disable_next();
        opt_toggle("Ray-traced indirect light", &g_settings.rt_indirect, true, can ? "Light bounces off nearby surfaces: sunlit walls and ground tint and brighten the shade around them. Turning it on: from the next start." : no);
        if (!sub) opt_disable_next();
        opt_toggle("Ray-traced lamp and torch shadows", &g_settings.rt_local, true, can ? "Lamps, torches and fires cast shadows: their light no longer passes through walls, characters and objects. From the next start." : no);
        if (!sub) opt_disable_next();
        opt_toggle("Ray-traced ambient occlusion", &g_settings.rt_ao, true, can ? "Corners, gaps and the ground under characters and objects get darker, from traced rays. Turning it on: from the next start." : no);
        if (!sub) opt_disable_next();
        opt_toggle("Off-screen reflections", &g_settings.rt_offscreen, true,
                   can ? "Also reflects what the camera saw before and no longer shows. About 170 MB of video memory. Turning it on: from the next start." : no);
        static const char *const samples[4] = {"1", "2", "4", "8"};
        if (!sub) opt_disable_next();
        opt_choice("Ray tracing samples", &g_settings.rt_samples, samples, 4, 0, can ? "Rays per pixel for the traced shadows and reflections. More: smoother, slower." : no, false);
        static const char *const res[2] = {"Half size", "Full size"};
        if (!sub) opt_disable_next();
        opt_choice("Ray tracing resolution", &g_settings.rt_resolution, res, 2, 0, can ? "The size the reflections are traced at. Full size: sharper, with four times the rays. From the next start." : no, false);
        static const char *const dist[3] = {"Near", "Medium", "Far"};
        if (!sub) opt_disable_next();
        opt_choice("Ray tracing distance", &g_settings.rt_distance, dist, 3, 2,
                   can ? "How far from the camera the effects are traced. Beyond it, the game's own shadows and reflections. Nearer: faster." : no, false);
    }
#endif
    opt_section("Advanced");
    // HDR options (settings.h HDR_*: runtime/nvn/vulkan/device.c hdr_wanted): the switch and everything it sets,
    // folded away until opened
    static bool hdr_open;
    if (opt_button(hdr_open ? "HDR options (hide)" : "HDR options (show)",
                   "HDR on or off, brightness, the tone mapper, colour and presets."))
        hdr_open = !hdr_open;
    if (hdr_open) {
        opt_indent(1);
        {   // HDR (settings.h HDR_*: runtime/nvn/vulkan/device.c hdr_wanted)
            static const char *const base[HDR_COUNT] = {"Automatic", "On", "Off"};
            static char labels[HDR_COUNT][48];
            const char *names[HDR_COUNT];
            char output[64];
            snprintf(output, sizeof output, tr("Output: %s."), vk_hdr_output_name());
            for (int i = 0; i < HDR_COUNT; i++) {
                if (i == g_settings.hdr)
                    snprintf(labels[i], sizeof labels[i], "%s  (%s)", tr(base[i]), vk_hdr_output_name());
                else
                    snprintf(labels[i], sizeof labels[i], "%s", tr(base[i]));
                names[i] = labels[i];
            }
            std::string hdr_desc = std::string(tr("Automatic: HDR while your display is in HDR; the scene keeps detail "
                                                  "brighter than white. On: always HDR. Off: always standard (SDR). HDR "
                                                  "setting changes apply immediately; switching HDR itself takes effect "
                                                  "after a restart.")) +
                                   " " + output;
            opt_choice("HDR", &g_settings.hdr, names, HDR_COUNT, HDR_AUTO, hdr_desc.c_str(), false);
            const bool hdr_off = g_settings.hdr == HDR_OFF;
            auto hdr_sub = [hdr_off]() { if (hdr_off) opt_disable_next(); };
            opt_indent(1);
            static const char *const tm_names[] = {"Vanilla", "RenoDX (PsychoV)"};
            hdr_sub();
            int tm = g_settings.hdr_tonemapper == 0 ? 0 : 1;
            if (opt_choice("HDR tone mapper", &tm, tm_names, 2, 1,
                           "RenoDX: keeps colour and detail in very bright areas instead of letting them clip to white. "
                           "Vanilla: the game's original tonemap, where anything above white is clipped.", false))
                g_settings.hdr_tonemapper = tm;
            const bool psy_off = hdr_off || g_settings.hdr_tonemapper == 0;
            auto psy_sub = [psy_off]() { if (psy_off) opt_disable_next(); };
            std::string peak_desc = "The brightest your display can show. The scene, flashes, particles, HUD and menus "
                                    "are capped to it. ";
            peak_desc += vk_hdr_icc_description();
            peak_desc += " Moves in 10-nit steps.";
            hdr_sub();
            float p = g_settings.hdr_peak_nits ? (float)g_settings.hdr_peak_nits : 1000.0f;
            if (opt_slider("HDR peak brightness", &p, 80, 10000, 10, 1000, "%g nits", peak_desc.c_str())) {
                g_settings.hdr_peak_nits = (int)lroundf(p);
                hdr_look_init_peak();  // (a default preset slot keeps the newly known peak)
            }
            hdr_sub();
            float g = g_settings.hdr_game_nits ? (float)g_settings.hdr_game_nits : 203.0f;
            if (opt_slider("HDR game brightness", &g, 80, 1000, 1, 203, "%g nits",
                           "How bright the 3D scene's normal white is. 203 nits is the standard HDR white; higher makes "
                           "the scene brighter against the HUD, up to the peak."))
                g_settings.hdr_game_nits = (int)lroundf(g);
            hdr_sub();
            float u = g_settings.hdr_ui_nits ? (float)g_settings.hdr_ui_nits
                                             : g_settings.hdr_game_nits ? (float)g_settings.hdr_game_nits : 203.0f;
            if (opt_slider("HDR UI brightness", &u, 80, 1000, 1, 203, "%g nits",
                           "How bright the HUD and this menu's white is. 203 nits is the standard HDR white; capped by the peak."))
                g_settings.hdr_ui_nits = (int)lroundf(u);
            {   // (the colour and preset controls)
                opt_indent(1);
                psy_sub();
                float exposure = (float)g_settings.hdr_exposure;
                if (opt_slider("HDR exposure", &exposure, 50, 200, 5, 100, "%g %%",
                               "Overall brightness of the 3D scene. 100% is the game's own brightness."))
                    g_settings.hdr_exposure = (int)lroundf(exposure);
                psy_sub();
                float highlights = (float)g_settings.hdr_highlights;
                if (opt_slider("HDR highlights", &highlights, 0, 100, 1, 50, "%g %%",
                               "How much bright areas stand out. 50% is neutral; higher brightens highlights, lower "
                               "tones them down."))
                    g_settings.hdr_highlights = (int)lroundf(highlights);
                psy_sub();
                float shadows = (float)g_settings.hdr_shadows;
                if (opt_slider("HDR shadows", &shadows, 0, 100, 1, 50, "%g %%",
                               "How much dark areas stand out. 50% is neutral; higher lifts shadows (more detail), lower "
                               "deepens them."))
                    g_settings.hdr_shadows = (int)lroundf(shadows);
                psy_sub();
                float contrast = (float)g_settings.hdr_contrast;
                if (opt_slider("HDR contrast", &contrast, 0, 100, 1, 50, "%g %%",
                               "Contrast around the middle brightness. 50% is neutral; higher is punchier, lower is flatter."))
                    g_settings.hdr_contrast = (int)lroundf(contrast);
                psy_sub();
                float saturation = (float)g_settings.hdr_saturation;
                if (opt_slider("HDR saturation", &saturation, 0, 100, 1, 50, "%g %%",
                               "Colour strength. 50% is neutral; 0% is black and white, 100% is twice as colourful."))
                    g_settings.hdr_saturation = (int)lroundf(saturation);
                psy_sub();
                float highlight_saturation = (float)g_settings.hdr_highlight_saturation;
                if (opt_slider("HDR highlight saturation", &highlight_saturation, 0, 100, 1, 50, "%g %%",
                               "How much colour very bright areas keep. Below 50% fades them toward white, above 50% "
                               "keeps more colour; 50% is neutral."))
                    g_settings.hdr_highlight_saturation = (int)lroundf(highlight_saturation);
                psy_sub();
                float flare = (float)g_settings.hdr_flare;
                if (opt_slider("HDR flare", &flare, 0, 100, 1, 0, "%g %%",
                               "Compensates for glare in very bright scenes. 0% is off."))
                    g_settings.hdr_flare = (int)lroundf(flare);
                psy_sub();
                static const char *const gamma_names[] = {"None", "2.2", "BT.1886"};
                int gamma = g_settings.hdr_gamma;
                if (opt_choice("HDR gamma correction", &gamma, gamma_names, 3, 0,
                               "Fits the highlight fade to the display gamma. None: normal HDR output (default). 2.2: "
                               "standard PC gamma. BT.1886: the 2.4 gamma used by many TVs. It changes how highlights "
                               "fade near the top, not the peak brightness.",
                               false))
                    g_settings.hdr_gamma = gamma;
                psy_sub();
                float hue = (float)g_settings.hdr_hue;
                if (opt_slider("HDR highlight hue correction", &hue, 0, 100, 5, 70, "%g %%",
                               "How much very bright colours (fire, sparks, magic) fade toward the game's original "
                               "yellow-white instead of staying deep red. 0% keeps them fully saturated; 70% is the "
                               "recommended default."))
                    g_settings.hdr_hue = (int)lroundf(hue);
                psy_sub();
                float blowout = (float)g_settings.hdr_blowout;
                if (opt_slider("HDR highlight blowout", &blowout, 0, 100, 1, 65, "%g %%",
                               "How much very bright colours fade to white, as they do in the game's original picture. "
                               "65% is the recommended default; higher fades more, lower keeps more colour."))
                    g_settings.hdr_blowout = (int)lroundf(blowout);
                psy_sub();
                float sdr_blend = (float)g_settings.hdr_sdr_blend;
                if (opt_slider("HDR SDR blend", &sdr_blend, 0, 60, 1, 18, "%g %%",
                               "How early bright tones leave the game's original brightness curve and start extending "
                               "toward the HDR peak. 18% is the recommended default; higher keeps the original look "
                               "longer, lower adds more HDR range."))
                    g_settings.hdr_sdr_blend = (int)lroundf(sdr_blend);
                hdr_sub();
                float vanilla_sat = (float)g_settings.hdr_vanilla_saturation;
                if (opt_slider("HDR vanilla saturation", &vanilla_sat, 0, 100, 1, 100, "%g %%",
                               "How much of the game's original colour saturation is applied. 100% is the game's own look."))
                    g_settings.hdr_vanilla_saturation = (int)lroundf(vanilla_sat);
                hdr_sub();
                float bloom = (float)g_settings.hdr_bloom;
                if (opt_slider("HDR bloom strength", &bloom, 0, 200, 5, 100, "%g %%",
                               "How much glow around bright objects is kept. 100% is the game's own bloom; above it, stronger; 0% removes it."))
                    g_settings.hdr_bloom = (int)lroundf(bloom);
                psy_sub();
                static const char *const clamp_names[] = {"BT.709", "BT.2020"};
                int clamp = g_settings.hdr_clamp == 1 ? 1 : 0;
                if (opt_choice("HDR gamut clamp", &clamp, clamp_names, 2, 0,
                               "The colour range the final picture is fitted into. BT.709 is the game's original TV "
                               "range (default); BT.2020 is the wider HDR range, which can keep more vivid colours.",
                               false))
                    g_settings.hdr_clamp = clamp;
                hdr_sub();
                static const char *const look_names[] = {"Preset Off", "Preset 1", "Preset 2", "Preset 3", "Custom"};
                static const bool look_avail[] = {true, true, true, true, false};  // (Custom is only shown)
                static int look_shown = -1;  // (the row keeps its shown value across frames, like Colour preset)
                int look = hdr_look_current();
                if (opt_choice_avail("HDR preset", &look, &look_shown, look_names, look_avail, 5, 1,
                                     "Preset Off returns to a plain HDR picture: the game's original tonemap, standard "
                                     "203-nit brightness and neutral colour settings. Preset 1-3 store your own full "
                                     "HDR setup, including every setting and brightness. Save writes the current settings "
                                     "into the last selected preset. Changes apply immediately.")) {
                    hdr_look_apply(look);
                    settings_save();
                }
                hdr_sub();
                if (opt_button("Save HDR preset",
                               "Save the current HDR settings into the last selected preset (Preset 1 if none is selected).")) {
                    hdr_look_store(g_settings.hdr_preset >= 1 && g_settings.hdr_preset <= 3 ? g_settings.hdr_preset : 1);
                    settings_save();
                }
                opt_indent(-1);
            }
            opt_indent(-1);
        }
        opt_indent(-1);
    }
    opt_int("Bloom", &g_settings.bloom, 0, 200, 10, 100, "%d%%", "How much glow around bright objects is kept. 100% is the game's own bloom; above it, stronger; 0% removes it.");
    opt_toggle("Depth of field", &g_settings.depth_of_field, true, "The game blurs the far distance a little. Off: sharp "
               "out to the horizon, a little faster.");
    opt_toggle("Map zoom blur", &g_settings.map_zoom_blur, true,
               "Blurs the map for a moment when it opens and after each zoom. Off: sharp straight away.");
    opt_toggle("Quick menu blur", &g_settings.menu_blur, true,
               "Blurs the world while you choose a weapon, a shield, a bow or a rune. Off: it stays sharp.");
    opt_toggle("Ambient occlusion", &g_settings.ambient_occlusion, true, "Soft contact shadows in corners and foliage. "
               "Off: cleaner image, a little faster.");
    {   // (from the least work to the most: not the order of the saved values)
        static const char *const names[FINER_AO_COUNT] = {"Off", "Half size", "Full size"};
        int cur = g_settings.finer_ao == FINER_AO_FULL ? 2 : g_settings.finer_ao == FINER_AO_HALF ? 1 : 0;
        if (opt_choice("Finer ambient occlusion", &cur, names, FINER_AO_COUNT, 0,
                       "Adds screen-space horizon-based ambient occlusion (GTAO) from the scene depth for crisp contact shadows "
                       "in corners, under grass and around objects. Half size: nearly the same picture, faster.", false))
            g_settings.finer_ao = cur == 2 ? FINER_AO_FULL : cur == 1 ? FINER_AO_HALF : FINER_AO_OFF;
    }
    {   // Sun contact shadows (vulkan/contact.c): percent strength; the ini takes any value, the row the nearest of three
        static const char *const names[3] = {"Off", "50%", "100%"};
        int cur = g_settings.contact_shadows <= 0 ? 0 : g_settings.contact_shadows < 75 ? 1 : 2;
        if (opt_choice("Sun contact shadows", &cur, names, 3, 0,
                       "Small sun shadows where things touch: under Link, props and stones. Off: the game's shadows only.", false))
            g_settings.contact_shadows = cur == 2 ? 100 : cur == 1 ? 50 : 0;
    }
    opt_toggle("Debanding", &g_settings.debanding, false,
               "Smooths colour banding in the sky and distant fog without blurring textures or affecting the HUD.");
    opt_toggle("Vignette", &g_settings.vignette, false,
               "Subtle darkening around the corners of the 3D scene without affecting the HUD.");
    opt_toggle("Film grain", &g_settings.film_grain, false,
               "Adds subtle animated film grain to the 3D scene without affecting the HUD.");
    opt_toggle("Grass", &g_settings.grass, true, "Grass blades and ground cover. Off: bare terrain, faster.");
    {
        static const char *const gd_names[GRASS_DIST_COUNT] = {"Follow draw distance", "Potato", "Original", "Medium", "High"};
        opt_indent(1);
        if (!g_settings.grass) opt_disable_next();
        opt_toggle("Ground cover", &g_settings.grass_quads, true,
                   "Distant grass ground-cover layer. Off: keeps near grass blades only.");
        if (!g_settings.grass) opt_disable_next();
        opt_toggle("Cut grass", &g_settings.cut_grass, true,
                   "Weapons and bombs cut the grass. Off: it stays standing.");
        if (!g_settings.grass) opt_disable_next();
        opt_choice("Grass distance", &g_settings.grass_distance, gd_names, GRASS_DIST_COUNT, GRASS_DIST_FOLLOW,
                   "How far out grass blades and ground cover are drawn. Follow draw distance matches Draw distance; "
                   "High extends grass to about 2.45x without raising actor limits.", false);
        opt_indent(-1);
    }
    opt_int("Wind strength", &g_settings.wind_strength, WIND_STRENGTH_MIN, WIND_STRENGTH_MAX, 10, 100, "%d%%",  // (wind.c)
            "How strongly the wind moves hair, clothes, grass and trees. Only what you see changes: gliding, arrows and "
            "fire stay the same. 100%: the game's. No measured cost in fps.");
    opt_toggle("Lens flare", &g_settings.lens_flare, true, "Sun glare and lens flare. Off: no sun flare.");
    opt_toggle("Light shafts", &g_settings.light_shafts, true, "Beams of sunlight through trees and openings. Off: no beams.");
    opt_toggle("Lamp and torch light", &g_settings.local_lights, true,
               "The light lamps, torches and fires cast around them. Off: the flames still glow, faster at night.");
    bool look = look_used();
    if (look) opt_disable_next();
    opt_toggle("Tone mapper", &g_settings.tone_mapper, true,
               look ? "Not used while Clarity is on. Your choice is kept."
                    : "Filmic tone mapping and colour grade. Off: raw linear output without highlight compression.");
    if (gamelib_compat())  // (runtime/gamelib.h: a CPU without FMA instructions; simd.h simd_fma_unfused)
        opt_toggle("Fast math", &g_settings.fast_fma, true, "Your CPU has no FMA instructions, so the game's math runs "
                   "in software. On: about 10% faster; some results round a tiny bit differently from the console, "
                   "which doesn't show in play. Off: exact, as on the console.");
#ifndef SW_METAL  // (the Metal renderer)
    if (vk_feedback_once()) {  // (vulkan/exec.c resolve_feedback: graphics cards without feedback loops only)
        static const char *const names[SCENE_COPIES_COUNT] = {"Automatic", "Fast", "Exact"};
        opt_choice("Scene copies", &g_settings.scene_copies, names, SCENE_COPIES_COUNT, SCENE_COPIES_AUTO,
                   "Your graphics card can't read the picture it is drawing, so water, waterfalls, rain and glass "
                   "refract a copy of it. Automatic and Fast: a new copy once a frame for each effect. Exact: a new "
                   "copy whenever more was drawn in between, much slower (on a Mac at 1080p, 36 instead of 60 frames "
                   "a second in the open world). Try it if water or a waterfall looks wrong.", false);
    }
#ifdef _WIN32
    {
        static const char *const names[SPARSE_HEAP_COUNT] = {"Automatic", "On", "Off"};
        opt_choice("Use less RAM", &g_settings.sparse_heap, names, SPARSE_HEAP_COUNT, SPARSE_HEAP_AUTO,
                   "Automatic: on by itself only on AMD and Intel integrated graphics short of shared memory. "
                   "On: the game takes about 1 GB less RAM and runs a little slower. Try it if your PC runs out of "
                   "memory, above all with integrated graphics. If your graphics driver can't do it, it turns itself off. "
                   "From the next start.", false);
    }
#endif
#endif
    {   // the air's haze (services/fs.c haze_patch): the game reads it at the start
        static const int haze[] = HAZE_CHOICES;
        enum { NH = sizeof haze / sizeof haze[0] };
        static char buf[NH][16];
        const char *names[NH];
        int cur = 2;  // 100%
        for (int i = 0; i < NH; i++) {
            snprintf(buf[i], sizeof buf[i], "%d%%", haze[i]);
            names[i] = buf[i];
            if (haze[i] == g_settings.haze) cur = i;
        }
        if (opt_choice("Haze", &cur, names, NH, 2, "How hazy the air is. Lower: clearer distances; above 100%: denser "
                       "atmosphere. It takes effect the next time you start the game.", false))
            g_settings.haze = haze[cur];
    }
    opt_toggle("Volumetric fog", &g_settings.volumetric_fog, false,
               "A haze that grows with distance and is thicker low down, in the colours of the game's own sky and sun. "
               "Light shafts on: faint beams towards the sun.");
#ifndef SW_METAL
    tab_colour();
#endif
    {   // (Accessibility > Colour vision of the game's Options screen: runtime/ui/game_options.mm)
        void game_items_f1_rows(int which);
        opt_section("Colour vision");
        game_items_f1_rows(2);
    }
    opt_end();
}

// Gameplay > Armor look (runtime/services/armor_look.c). The pieces come from the game's files, so there are no rows
// before the game has opened them.
static void armor_look_rows(void) {
    enum { MAX_LOOKS = 128 };
    static const struct { const char *label; char (*value)[64]; } rows[] = {
        {"Armor look: head", &g_settings.look_head},
        {"Armor look: body", &g_settings.look_upper},
        {"Armor look: legs", &g_settings.look_lower}};
    static const GameItem *looks[3][MAX_LOOKS];
    static int nlooks[3], from;
    if (from != items_count()) {
        from = items_count();
        items_names_drawn();
        for (int r = 0; r < 3; r++) nlooks[r] = items_armor_looks(r, looks[r], MAX_LOOKS);
    }
    for (int r = 0; r < 3; r++) {
        if (!nlooks[r]) continue;
        const char *names[MAX_LOOKS + 1] = {tr("As worn")};
        int cur = 0;
        for (int i = 0; i < nlooks[r]; i++) {
            names[i + 1] = looks[r][i]->name;
            if (!strcmp(looks[r][i]->actor, *rows[r].value)) cur = i + 1;
        }
        bool picked;
        if (opt_list(rows[r].label, &cur, names, nlooks[r] + 1, 0,
                     tr("What Link wears there looks like this piece, and keeps its own defense, effects and price. As worn: "
                        "the game's own look. It takes effect the next time you start the game."), &picked))
            snprintf(*rows[r].value, sizeof *rows[r].value, "%s", cur ? looks[r][cur - 1]->actor : "");
    }
}

// Gameplay > Up to 160 armors. Turning it on or off opens a box that says what it does and where the copy of the saves
// goes; only its button changes the setting, once the copy is made. In the game's own menu the row only tells.
static void more_armor_row(void) {
    static MoreArmorSaves saves;
    static bool to, failed;
    auto gap = [] { ImGui::Dummy(ImVec2(0, ImGui::GetFontSize() * 0.4f)); };
    const bool closed = !g_page_in_game && !g_page_game_running;
    bool v = g_settings.more_armor;
    // (tests: SAVAGEWIND_LAUNCHER_SHOT=<frame>:settings:14:askarmor opens the box, :askarmoryes presses its button too)
    static const char *const ask = getenv("SAVAGEWIND_LAUNCHER_SHOT") ? strstr(getenv("SAVAGEWIND_LAUNCHER_SHOT"), ":askarmor") : NULL;
    static bool shot = ask != NULL, press = ask && !strcmp(ask, ":askarmoryes");
    if (!closed) opt_disable_next();
    // (the number is ARMOR_MORE_MAX, so the texts have a %d for it)
    auto with = [](const char *text) { char b[2048]; snprintf(b, sizeof b, text, ARMOR_MORE_MAX); return std::string(b); };
    const std::string name = with(tr("Up to %d armors"));
    const std::string about = with(tr("Room for up to %d pieces of armor instead of the game's 100, on more pages of the pouch. "
                                      "Past 100, the more armor Link has, the fewer meals fit. Turning it on or off asks first and "
                                      "copies your saves. From the next start."));
    if (opt_toggle(name.c_str(), &v, false,
                   closed ? about.c_str()
                   : pouch_room_mod() ? "One of your mods already makes room for more armor, so the mod's own limit is used instead of this one."
                          : "Close the game to change this, in Savage Wind Configuration. It is read once when the game starts.") ||
        (shot && !opt_collecting())) {
        if (shot) v = !g_settings.more_armor, shot = false;
        if (!closed || v == g_settings.more_armor) return;
        more_armor_look(&saves);
        to = v, failed = false;
        ImGui::OpenPopup("##morearmor");
    }
    if (opt_collecting() ||
        !ImGui::BeginPopupModal("##morearmor", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) return;
    ImGui::PushTextWrapPos(fminf(ImGui::GetFontSize() * 34, ImGui::GetIO().DisplaySize.x * 0.7f));
    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "%s",
                       to ? with(tr("Turn on up to %d armors?")).c_str() : tr("Go back to 100 armors?"));
    gap();
    if (to) {
        ImGui::TextWrapped("%s", with(tr("Link can carry up to %d pieces of armor instead of 100, on more pages of the pouch. Past "
                                         "100, armor and meals share the room that is left: when it is full, new ones are refused, as "
                                         "the game does at 100 today. Weapons, materials and key items always keep their room.")).c_str());
        gap();
        ImGui::TextWrapped("%s", tr("A save with more than 100 pieces needs this option from then on. Without it, or in an older "
                                    "version, only the first 100 in the pouch are loaded. The rest are gone for good once what "
                                    "Link carries changes and the game is saved, which it also does by itself."));
    } else {
        ImGui::TextWrapped("%s", tr("The game has room for 100 pieces of armor again, as in older versions. From a save with "
                                    "more, only the first 100 in the pouch are loaded. The rest are gone for good once what Link "
                                    "carries changes and the game is saved, which it also does by itself."));
        if (saves.most > ARMOR_GAME_MAX) {
            gap();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.5f, 0.4f, 1));
            ImGui::TextWrapped(tr("The most armor in one of your saves: %d pieces."), saves.most);
            ImGui::PopStyleColor();
        }
        if (saves.unread)
            ImGui::TextWrapped("%s", tr("Some saves could not be read, so their armor is not counted."));
    }
    gap();
    if (saves.profiles) {
        ImGui::TextWrapped("%s", tr("Your saves are copied to this folder first:"));
        const bool abs = saves.backup[0] == '/' || saves.backup[0] == '\\' || saves.backup[1] == ':';
        ImGui::TextDisabled("%s", (abs ? std::string(saves.backup) : std::string(rt_data_root()) + "/" + saves.backup).c_str());
        if (saves.profiles > 1)
            ImGui::TextWrapped("%s", tr("The other profiles' saves are copied too, each beside its own folder."));
    } else {
        ImGui::TextWrapped("%s", tr("You have no saves yet, so there is nothing to back up."));
    }
    if (failed) {
        gap();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.5f, 0.4f, 1));
        ImGui::TextWrapped("%s", tr("The saves could not be copied, so nothing was changed. Is the game running, or the disk full?"));
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    gap();
    const ImVec2 size(ImGui::GetFontSize() * 9, 0);
    const bool yes = ImGui::Button(to ? tr("Turn on") : tr("Turn off"), size) || press;
    press = false;
    ImGui::SameLine();
    const bool no = ImGui::Button(tr("Cancel"), size) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                    ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    ImGui::SetItemDefaultFocus();
    if (no) ImGui::CloseCurrentPopup();
    else if (yes) {
        char where[1100];
        if (more_armor_backup(&saves, where, sizeof where)) {
            g_settings.more_armor = to;
            settings_save();
            LOG("[saves] more armors %s; copy of the saves: %s\n", to ? "on" : "off", saves.profiles ? saves.backup : "none to copy");
            ImGui::CloseCurrentPopup();
        } else {
            LOG("[saves] more armors left as it was: no copy of %s\n", where);
            more_armor_look(&saves);  // (the copy counts anew: the box goes on saying what there is)
            failed = true;
        }
    }
    ImGui::EndPopup();
}

// Gameplay: the game's own options (the console game's pause menu > System > Options: runtime/game_flags.c, in the
// game's memory at once and in option.sav) and Savage Wind's gameplay settings. The game's Options button opens it
// (runtime/ui/game_options.mm rt_pause_button).
static bool gopt_toggle(const char *label, int id, const char *desc) {
    bool v = game_opt_get(id) != 0;
    if (!opt_toggle(label, &v, game_opt_default(id) != 0, desc)) return false;
    game_opt_set(id, v);
    return true;
}

// The HUD rows (the Gameplay page, as the game's Options screen has them: runtime/ui/game_options.mm P_GAMEPLAY)
static void hud_rows(void) {
    {   // HUD at edges
        bool he = g_settings.hud_edges;
        if (opt_toggle("HUD at edges", &he, false,
                       "On windows taller than 16:9 with Fill wide screens, anchors the top and bottom HUD to the window edges."))
            g_settings.hud_edges = he;
    }
    {   // HUD size (runtime/nvn/hud_scale.h)
        static const int sizes[] = HUD_SIZE_CHOICES;
        enum { NV = sizeof sizes / sizeof sizes[0] };
        static char names_buf[NV][16];
        const char *names[NV];
        int cur = 0, def = 0;
        for (int i = 0; i < NV; i++) {
            if (sizes[i] == 0) names[i] = tr("Off");
            else {
                snprintf(names_buf[i], sizeof names_buf[i], "%d%%", sizes[i]);
                names[i] = names_buf[i];
            }
            if (sizes[i] == 100) def = i;
        }
        cur = def;
        for (int i = 0; i < NV; i++)
            if (sizes[i] == g_settings.hud_size) cur = i;
        if (opt_choice("HUD size", &cur, names, NV, def,
                       "How big the hearts, stamina, minimap and the rest of the HUD are. Each part stays in its corner.", false))
            g_settings.hud_size = sizes[cur];
    }
    opt_toggle("Dynamic HUD", &g_settings.dynamic_hud, false,
               "Hides the HUD while exploring and shows it for 5 seconds when Link takes damage.");
    opt_section("Hide HUD elements");
    opt_toggle("Hide hearts", &g_settings.hud_hide_hearts, false, "Hides the heart containers on the HUD.");
    opt_toggle("Hide stamina wheel", &g_settings.hud_hide_stamina, false, "Hides the stamina wheel.");
    opt_toggle("Hide champion abilities", &g_settings.hud_hide_abilities, false, "Hides the champion ability icons under the hearts.");
    opt_toggle("Hide minimap", &g_settings.hud_hide_minimap, false, "Hides the minimap during play while keeping the full map.");
    opt_toggle("Hide sensors & weather", &g_settings.hud_hide_sensors, false,
               "Hides the Sheikah Sensor, sound meter, temperature gauge, weather and clock.");
    opt_toggle("Hide enemy health bars", &g_settings.hud_hide_enemy_bars, false, "Hides enemy health bars.");
    opt_toggle("Hide enemy awareness", &g_settings.hud_hide_awareness, false,
               "Hides the enemy alert indicators (? and !) above enemies.");
    opt_toggle("Hide action prompts", &g_settings.hud_hide_prompts, false, "Hides the on-screen button prompts during play.");
    opt_toggle("Hide Master Mode emblem", &g_settings.hud_hide_master_mode, false, "Hides the triforce emblem Master Mode shows on the HUD.");
}

static int64_t current_play_seconds(void) {
    int64_t live = ach_live_play_seconds();
    if (live >= 0) return live;
    static int cached_serial = -1;
    static int64_t cached_sec = -1;
    int cur = g_open_serial.load();
    if (cur != cached_serial) {
        cached_serial = cur;
        char dir[1100];
        sp_active_save_dir(NULL, dir, sizeof dir);
        size_t n = strlen(dir);
        while (n > 1 && (dir[n - 1] == '/' || dir[n - 1] == '\\')) dir[--n] = 0;
        std::string save0 = std::string(dir) + "/save_0";
        cached_sec = sc_latest_play_seconds(save0.c_str());
    }
    return cached_sec;
}

static void tab_gameplay(void) {
    void game_items_f1_rows(int which);
    opt_begin("##gameplay", ImGui::GetFontSize() / 34);
    opt_fold_sections();  // (a long page: its sections fold)
    opt_section("The game's options");
    gopt_toggle("Invert vertical camera", GOPT_INVERT_Y, "Up on the stick or the mouse looks down, and down looks up.");
    gopt_toggle("Invert horizontal camera", GOPT_INVERT_X, "Left on the stick or the mouse turns right, and right turns left.");
    {
        static const char *const names[] = {"Very slow", "Slow", "Normal", "Fast", "Very fast"};
        int v = game_opt_get(GOPT_CAMERA_SPEED);
        if (opt_choice("Camera sensitivity", &v, names, 5, game_opt_default(GOPT_CAMERA_SPEED),
                       "How fast the camera turns with the stick.", false))
            game_opt_set(GOPT_CAMERA_SPEED, v);
    }
    gopt_toggle("Swap jump and cancel", GOPT_JUMP_SWAP,
                "Jump goes to the cancel button and cancel to the jump button (B and X on a Nintendo layout).");
    gopt_toggle("Aim with motion controls", GOPT_MOTION_AIM,
                "Tilting the controller aims the bow and the runes, on a controller with motion sensors.");
    gopt_toggle("Fix minimap to north", GOPT_MINIMAP_NORTH, "The minimap keeps north up instead of turning with Link.");
    {
        static const char *const names[] = {"Normal", "Pro"};
        int v = game_opt_get(GOPT_HUD_PRO);
        if (opt_choice("HUD mode", &v, names, 2, game_opt_default(GOPT_HUD_PRO),
                       "Pro leaves out the minimap, temperature, time, weather and noise: only the hearts, the stamina "
                       "and what you hold."))
            game_opt_set(GOPT_HUD_PRO, v);
    }
    {
        static const char *const names[] = {"Regular", "Opaque"};
        int v = game_opt_get(GOPT_MESSAGE_OPAQUE) - 1;
        if (opt_choice("Message window", &v, names, 2, game_opt_default(GOPT_MESSAGE_OPAQUE) - 1,
                       "Opaque: the text boxes hide what is behind them."))
            game_opt_set(GOPT_MESSAGE_OPAQUE, v + 1);
    }
    gopt_toggle("Use amiibo", GOPT_AMIIBO, "The amiibo rune in the Sheikah Slate.");
    const char *lang = language_text_folder();
    if (lang && !strncmp(lang, "JP", 2))  // (furigana: the game offers it with Japanese text only)
        gopt_toggle("Furigana", GOPT_RUBY, "Readings over the kanji in the game's Japanese text.");
    if (opt_button("Restore the game's defaults", "Sets these options back to the game's own defaults."))
        game_opt_defaults();
    opt_section("Savage Wind");
    armor_look_rows();
    more_armor_row();
    if (g_page_in_game) {
        int64_t ps = current_play_seconds();
        if (ps >= 0) {
            char pbuf[48];
            snprintf(pbuf, sizeof pbuf, tr("%d h %02d min"), (int)(ps / 3600), (int)(ps % 3600 / 60));
            opt_disable_next();
            opt_action("Save play time", pbuf, "Total play time recorded in the active save.");
        }
    }
    game_items_f1_rows(0);
    {
        static char discord_id_buf[32];
        if (!opt_text_editing("Discord application ID"))
            snprintf(discord_id_buf, sizeof discord_id_buf, "%s", g_settings.discord_app_id);
        if (opt_text("Discord application ID", discord_id_buf, sizeof discord_id_buf, tr("Default"),
                     "Optional custom Discord application ID for Rich Presence (from the Discord Developer Portal, to "
                     "set your own app name and icon). Leave blank for the default; takes effect on next start.")) {
            char *p = discord_id_buf;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            size_t len = strlen(p);
            while (len && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n'))
                p[--len] = 0;
            if (!len) {
                g_settings.discord_app_id[0] = 0;
                settings_save();
            } else if (discord_app_id_valid(p)) {
                snprintf(g_settings.discord_app_id, sizeof g_settings.discord_app_id, "%s", p);
                settings_save();
            }
            snprintf(discord_id_buf, sizeof discord_id_buf, "%s", g_settings.discord_app_id);
        }
    }
    opt_section("HUD");
    hud_rows();
    opt_section("Accessibility");  // (the Options screen's Accessibility assists: runtime/assists.c)
    game_items_f1_rows(3);
    opt_section("Glitches");  // (runtime/assists.c rt_blss)
    opt_toggle("Bow Lift Smuggle Slide (BLSS)", &g_settings.blss, false,
               "Brings back the speedrun glitch that version 1.8.0 of the game removed: Link slides along with the "
               "object he holds.");
    opt_end();
}

// Under both DualSense speaker rows (Audio, Controls)
static void ds_speaker_main_row(void) {
    const int mode = g_settings.dualsense_speaker_mode;
    float v = (float)dualsense_speaker_main_shown(mode, g_settings.dualsense_speaker_main);
    if (mode == DS_SPEAKER_OFF) opt_disable_next();
    if (opt_slider("Also on main speakers", &v, 0, 100, 5, (float)dualsense_speaker_main_own(mode), "%g%%",
                   "How loud the sounds the controller plays (Sheikah Slate, sensor, runes, heart alert) stay on the main speakers. 0%: only on the controller. Full volume whenever the controller isn't playing them. To start with: 50% in Layered, 25% in Focused (the sensor lower)."))
        g_settings.dualsense_speaker_main = dualsense_speaker_main_stored(mode, (int)lroundf(v));
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    float sensor_pct = (float)g_settings.shrine_sensor_volume;
    if (opt_slider("Shrine sensor volume", &sensor_pct, 0, 100, 10, 100, "%g%%",
                   "Volume of the Sheikah Slate sensor beeps. 0% silences the sensor.")) {
        g_settings.shrine_sensor_volume = (int)lroundf(sensor_pct);
    }
    float music_pct = (float)g_settings.music_volume;
    if (opt_slider("Music volume", &music_pct, 0, 100, 10, 100, "%g%%",
                   "Volume of the game's music. Sound effects and voices keep their volume. 0% turns the music off.")) {
        g_settings.music_volume = (int)lroundf(music_pct);
    }
    float voice_pct = (float)g_settings.voice_volume;
    if (opt_slider("Voice volume", &voice_pct, 0, 100, 10, 100, "%g%%",
                   "Volume of the game's voices. Music and sound effects keep their volume. 0% mutes voices.")) {
        g_settings.voice_volume = (int)lroundf(voice_pct);
    }
    float sfx_pct = (float)g_settings.sfx_volume;
    if (opt_slider("Sound effects volume", &sfx_pct, 0, 100, 10, 100, "%g%%",
                   "Volume of the game's sound effects. Music and voices keep their volume. 0% mutes sound effects.")) {
        g_settings.sfx_volume = (int)lroundf(sfx_pct);
    }
    {
        static const char *const ds_spk_modes[DS_SPEAKER_COUNT] = {"Off", "Layered", "Focused"};
        opt_choice("DualSense speaker", &g_settings.dualsense_speaker_mode, ds_spk_modes, DS_SPEAKER_COUNT, DS_SPEAKER_OFF,
                   "On a DualSense with a USB cable, play Sheikah Slate cues, bow twang and rain on the controller's speaker. Layered keeps the main audio fuller; Focused lowers handheld cues more on the main speakers. Disabled automatically when headphones are routed through the controller.");
        if (g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF) opt_disable_next();
        float sv = (float)g_settings.dualsense_speaker_volume;
        if (opt_slider("DualSense speaker volume", &sv, DS_SPEAKER_VOL_MIN, DS_SPEAKER_VOL_MAX, 5, DS_SPEAKER_VOL_DEFAULT, "%g%%",
                       "Loudness of the DualSense controller's built-in speaker."))
            g_settings.dualsense_speaker_volume = (int)lroundf(sv);
        ds_speaker_main_row();
    }
    static const char *const audio_out[AUDIO_OUT_COUNT] = {"Stereo", "Surround 5.1", "3D Headphones"};
    opt_choice("Audio output", &g_settings.audio_output, audio_out, AUDIO_OUT_COUNT, AUDIO_OUT_STEREO,
               "Stereo: two-channel mix. Surround 5.1: all six channels (front, centre, subwoofer and rear) for a 5.1 "
               "speaker setup. 3D Headphones: binaural spatial mix of the six channels for headphones. Surround 5.1 is untested on real 5.1 speakers.");
    opt_toggle("Room reverb", &g_settings.reverb, true,
               "The game's echo in caves, dungeons and big rooms.");
    opt_toggle("Movie audio", &g_settings.movie_audio, true,
               "Sound in the game's movies (the opening and the ending). Applies the next time a movie starts.");
    opt_toggle("Mute in background", &g_settings.mute_unfocused, false,
               "Mute audio while the game window is in the background or minimized.");
    // Tilink Beats, the Master Cycle Zero's radio (runtime/tilinkbeats.c): every station is off until turned on here
    opt_section("Tilink Beats (experimental)");
    opt_toggle("Hyrule FM", &g_settings.tilinkbeats_fm, false,
               "A radio station for the Master Cycle Zero: the game's own music in random order, from your game files. "
               "While riding, hold R to choose a station; press R to skip a track.");
    float radio_pct = (float)g_settings.tilinkbeats_volume;
    if (opt_slider("Radio volume", &radio_pct, 0, 100, 10, 40, "%g%%",
                   "Volume of the stations. While one plays, numpad + and - change it, and 5 and 6 change the track."))
        g_settings.tilinkbeats_volume = (int)lroundf(radio_pct);
    {
        static bool on;   // (the folder is only made and read once the station is on, or its row was seen on)
        on |= g_settings.tilinkbeats_files;
        int n = on ? st_own_count() : 0;
        char desc[1500];
        int at = snprintf(desc, sizeof desc, "%s\n\n%s", tr("A station that plays your own music in random order: put your files (mp3, ogg, opus, flac, wav, m4a) in this folder, or in folders inside it."),
                          st_own_folder());
        if (on && at > 0 && at < (int)sizeof desc) {
            snprintf(desc + at, sizeof desc - (size_t)at, "\n");
            snprintf(desc + at + 1, sizeof desc - (size_t)at - 1, tr("Files found: %d"), n);
        }
        opt_toggle("My Music", &g_settings.tilinkbeats_files, false, desc);
    }
    if (!st_media_supported()) opt_disable_next();
    opt_toggle("YouTube Music", &g_settings.tilinkbeats_ytm, false,
               "A station that plays your YouTube Music. You need Google Chrome or Microsoft Edge, signed in to "
               "music.youtube.com: Savage Wind opens it minimized in its own window and sends play, pause and next. "
               "The music is played by your browser, not by the game. Windows only for now.");
    if (!st_media_supported() || !g_settings.tilinkbeats_ytm) opt_disable_next();
    opt_toggle("SheikaTunes", &g_settings.tilinkbeats_list, false,
               "A station that plays the playlist below in YouTube Music. Needs the YouTube Music station on.");
    if (!st_media_supported() || !g_settings.tilinkbeats_ytm) opt_disable_next();
    // (the whole link only while it is typed: a row shows the playlist's id, which fits)
    static char playlist_short[48];
    const char *list_at = strstr(g_settings.tilinkbeats_playlist, "list=");
    snprintf(playlist_short, sizeof playlist_short, "%.40s", list_at ? list_at + 5 : g_settings.tilinkbeats_playlist);
    bool playlist_edit = opt_text_editing("SheikaTunes playlist");
    opt_text("SheikaTunes playlist", playlist_edit ? g_settings.tilinkbeats_playlist : playlist_short,
             playlist_edit ? sizeof g_settings.tilinkbeats_playlist : sizeof playlist_short,
             "https://music.youtube.com/playlist?list=...",
             "The link of a public YouTube Music playlist (Share > Copy link).");
    opt_toggle("Keep playing on foot", &g_settings.tilinkbeats_on_foot, false,
               "The station goes on after Link gets off the Master Cycle Zero. Off: it pauses until the next ride.");
    opt_end();
}

// Cheats: what hands the player things or changes the world (the game's own menus keep to options and assists, so
// these are only here). The same as the developer console commands next to them (rupees: runtime/rupees.c;
// weather: runtime/weather.c). Free sprint: runtime/free_sprint.c. Improved horse controls, menu only:
// runtime/improved_horse.c and runtime/sure_footed.c.
// The assists (God mode, damage, stamina, weapon wear, arrows: runtime/assists.c) are every player's, on the Gameplay
// page (tab_gameplay), not here: Cheats is developer mode only. The hour is the console's `time`
// (runtime/services/test_warp.c), the blood moon its `bloodmoon` (runtime/blood_moon.c).
extern "C" bool rupees_set(int32_t count);
extern "C" bool hearts_set(int32_t count);
extern "C" void test_warp_set_hour(float hour);
extern "C" void test_warp_hold_hour(float hour);
extern "C" float test_warp_hour(bool *held);

// The cheat rows, in sections by what they change (tab_cheats adds the Map and Add items sections after them)
static void cheats_options(void) {
    opt_section("Link");
    {
        static char heart_buf[16];
        if (opt_text("Set hearts", heart_buf, sizeof heart_buf, "",
                     "Sets your heart containers to an exact number (3 to 30).")) {
            char *end;
            long n = strtol(heart_buf, &end, 10);
            if (heart_buf[0] && end != heart_buf && !*end && n >= 3 && n <= 30 && hearts_set((int32_t)n)) {
                ach_cheat_used();
                std::string s = std::to_string(n);
                memcpy(heart_buf, s.c_str(), s.size() + 1);
            } else
                heart_buf[0] = 0;
        }
    }
    opt_toggle("Silent Link", &g_settings.silent_link, false,
               "Link stays quiet, so enemies do not hear him.");
    opt_toggle("Free sprint out of combat", &g_settings.free_sprint, false,
               "Sprinting takes no stamina while no enemy is fighting you. Once the battle music starts, sprinting "
               "costs stamina again.");
    {
        static const int vals[] = MOVE_SPEED_CHOICES;
        static const char *const names[] = {"50%", "75%", "100%", "125%", "150%", "200%", "300%"};
        static_assert(IM_ARRAYSIZE(vals) == IM_ARRAYSIZE(names));
        static const struct { const char *title; int *pct; } speeds[] = {{"Running speed", &g_settings.run_speed},
                                                                         {"Sprinting speed", &g_settings.sprint_speed},
                                                                         {"Climbing speed", &g_settings.climb_speed},
                                                                         {"Swimming speed", &g_settings.swim_speed}};
        for (const auto &s : speeds) {
            int i = 0;
            while (i + 1 < IM_ARRAYSIZE(vals) && vals[i] < *s.pct) i++;
            if (opt_dropdown(s.title, &i, names, IM_ARRAYSIZE(vals), 2,
                             s.pct == &g_settings.sprint_speed
                                 ? "On top of Running speed, only while Link sprints. 100% is the game's own."
                                 : "100% is the game's own. Armor and meals that make Link faster still count on top."))
                *s.pct = vals[i];
        }
    }
    opt_toggle("No slipping in the rain", &g_settings.no_rain_slip, false, "Link climbs wet walls as if they were dry.");
    opt_toggle("Runes no cooldown", &g_settings.rune_no_cd, false,
               "The Sheikah Slate's runes (the bombs and stasis) can be used again at once, with no recharge.");
    {
        static const int vals[] = CRYONIS_CHOICES;
        static const char *const names[] = {"3", "5", "10", "20"};
        static_assert(IM_ARRAYSIZE(vals) == IM_ARRAYSIZE(names));
        int i = 0;
        while (i + 1 < IM_ARRAYSIZE(vals) && vals[i] < g_settings.cryonis_blocks) i++;
        if (opt_dropdown("Cryonis blocks", &i, names, IM_ARRAYSIZE(vals), 0,
                         "How many blocks of ice can stand at once. The game's own is 3. One more breaks the oldest."))
            g_settings.cryonis_blocks = vals[i];
    }
    if (strcmp(g_game_version, "1.9.0")) opt_disable_next();  // (the timers' offsets are 1.9.0's)
    opt_toggle("Champion abilities no cooldown", &g_settings.champion_no_cd, false,
               "The champion abilities you have can be used again at once, with no recharge. Needs version 1.9.0 of the "
               "game.");
    {   // the four champion abilities: a row that opens to their four switches
        static bool open = false;
        if (opt_action("Unlock champion abilities", open ? "-" : "+",
                       "The four champion abilities stay usable everywhere, from the start of the game. They cannot be "
                       "switched off in the pause menu.", true))
            open = !open;
        if (open) {
            opt_indent(1);
            opt_toggle("Revali's Gale", &g_settings.hero_soul_wind, false,
                       "Also usable in shrines and in the Trial of the Sword.");
            opt_toggle("Urbosa's Fury", &g_settings.hero_soul_electric, false,
                       "Also usable in shrines and in the Trial of the Sword.");
            opt_toggle("Daruk's Protection", &g_settings.hero_soul_fire, false,
                       "Also usable in shrines and in the Trial of the Sword.");
            opt_toggle("Mipha's Grace", &g_settings.hero_soul_water, false,
                       "Also usable in shrines and in the Trial of the Sword.");
            opt_indent(-1);
        }
    }

    opt_section("Protection");
    static const char *const as_worn = "Link has this protection at its highest level, whatever he wears.";
    opt_toggle("Heatproof", &g_settings.resist_heat, false, as_worn);
    opt_toggle("Coldproof", &g_settings.resist_cold, false, as_worn);
    opt_toggle("Fireproof", &g_settings.resist_fire, false, as_worn);
    opt_toggle("Freezeproof", &g_settings.resist_ice, false, as_worn);
    opt_toggle("Shockproof", &g_settings.resist_shock, false, as_worn);

    opt_section("Rupees and pickups");
    opt_toggle("Infinite rupees", &g_settings.infinite_rupees, false,
               "Keeps your wallet at 9999 rupees, topped up every few seconds.");
    {
        static char rupee_buf[16];
        if (g_settings.infinite_rupees) opt_disable_next();
        if (opt_text("Set rupees", rupee_buf, sizeof rupee_buf, "",
                     "Sets your wallet to an exact number of rupees (0 to 999999). Turn off Infinite rupees first.")) {
            char *end;
            long n = strtol(rupee_buf, &end, 10);
            if (rupee_buf[0] && end != rupee_buf && !*end && n >= 0 && n <= 999999 && rupees_set((int32_t)n)) {
                ach_cheat_used();
                std::string s = std::to_string(n);
                memcpy(rupee_buf, s.c_str(), s.size() + 1);
            } else
                rupee_buf[0] = 0;
        }
    }
    static const char *const mults[] = {"Off", "2x", "4x", "8x"};
    static const int mult_vals[] = {1, 2, 4, 8};
    int mult_idx = g_settings.item_multiplier == 8 ? 3 : g_settings.item_multiplier == 4 ? 2 : g_settings.item_multiplier == 2 ? 1 : 0;
    opt_dropdown("Item pickup multiplier", &mult_idx, mults, 4, 0,
                 "Multiplies stackable items you pick up (materials, monster parts, arrows).");
    g_settings.item_multiplier = mult_vals[mult_idx];

    opt_section("World");
    static const char *const weather[WEATHER_COUNT] = {"Automatic", "No rain", "No thunderstorms", "Clear", "Cloudy",
                                                       "Rain", "Heavy rain", "Snow", "Heavy snow", "Thunderstorm",
                                                       "Thunder rain", "Rain in sunshine"};  // (settings.h weather)
    opt_dropdown("Weather", &g_settings.weather, weather, WEATHER_COUNT, 0,
                 "Holds the weather you pick, or keeps out rain or thunderstorms. Cutscenes keep theirs.");
    {   // the hour, as the console's `time`: the game's clock, read every frame (it runs on while the menu is up)
        bool held = false;
        float now = test_warp_hour(&held);
        if (now < 0) opt_disable_next();
        float hour = now < 0 ? 12 : floorf(now);
        if (opt_slider("Time of day", &hour, 0, 23, 1, 12, "%g:00",
                       "Sets the game's clock to that hour. The day goes on from there unless Freeze time is on.") &&
            now >= 0)
            test_warp_set_hour(hour);
        if (now < 0) opt_disable_next();
        bool freeze = held;
        if (opt_toggle("Freeze time", &freeze, false, "Stops the game's clock at the hour it is. Off: the day goes on.") &&
            now >= 0)
            test_warp_hold_hour(freeze ? now : -1.0f);
    }
    opt_toggle("Enemies chase farther", &g_settings.enemies_chase_far, false,
               "Enemies follow you far beyond their territory and don't lose sight of you as soon.");
    {   // the game's own blood moon (runtime/blood_moon.c): it waits for this menu to close
        static int told;  // 1: asked for, 2: not in the open world
        if (opt_button("Blood moon now", "The game's own blood moon: its cutscene, and the monsters and materials come "
                                         "back. It starts once you close this menu, in the open world only."))
            if ((told = blood_moon_request() ? 1 : 2) == 1) ach_cheat_used();
        if (told == 1 && !blood_moon_pending()) told = 0;
        if (told) hint(tr(told == 1 ? "The blood moon starts once you close this menu."
                                    : "A blood moon can only start in the open world."));
    }

    opt_section("Travel");
    opt_toggle("Call your horse from anywhere", &g_settings.horse_call_anywhere, false,
               "Whistle and your horse comes from any distance with any saddle, as it does with the Ancient Saddle.");
    opt_toggle("Improved horse controls", &g_settings.improved_horse, false,
               "The horse answers the stick at once, small nudges included, and turns sharper at a canter and gallop"
               " without losing speed. It no longer stops dead and rears when it runs into something, or at cliff edges.");
    opt_toggle("Ride the Master Cycle Zero on water", &g_settings.cycle_on_water, false,
               "The Master Cycle Zero floats and drives on water instead of vanishing in it. "
               "Link can get off out there, but not back on: he swims ashore and calls it again.");
}

// Case-insensitive: does s contain needle (an empty needle matches)
static bool has_text(const char *s, const char *needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; s[i]; i++) {
        size_t k = 0;
        while (k < n && tolower((unsigned char)s[i + k]) == tolower((unsigned char)needle[k])) k++;
        if (k == n) return true;
    }
    return n == 0;
}

// The amiibo tab (runtime/amiibo.h): the figure on the virtual reader. When the game looks for a figure (the amiibo
// rune), the one chosen here is the one it finds; none, and it finds none. Only the player's own dumps (.bin) are read.
// A collection can be big (a folder per series): a search and the series narrow the list, as on the Cheats tab.
static void tab_amiibo(void) {
    static char search[64];
    static int series;  // 0: all
    opt_begin("##amiibo", ImGui::GetFontSize() / 34);
    opt_section("Virtual reader");
    int n = amiibo_count(), on = amiibo_on_reader();
    const Amiibo *cur = amiibo_at(on);
    char desc[1400];
    snprintf(desc, sizeof desc, tr("The figure the game's reader finds when it looks for an amiibo (the amiibo rune). None: it finds no figure. The figures are the dumps (.bin) in the folder %s."), amiibo_folder());
    opt_action("On the reader", cur ? cur->name : tr("None"), desc);
    if (cur && amiibo_area_exists(cur) &&
        opt_action("Reset saved figure data", tr("Reset"),
                   "Clears Savage Wind's saved copy of this figure's game data so the next scan reads it from the dump again (for example, Wolf Link's 20 hearts after adding key_retail.bin). Your dump file is not touched."))
        amiibo_area_reset(cur);
    opt_toggle("Unlimited amiibo usage", &g_settings.unlimited_amiibo, false,
               "Scan the same amiibo as many times as you like in one day.");
    auto choose = [](int i) {
        char key[256] = "";
        if (i >= 0) amiibo_key(i, key, sizeof key);
        snprintf(g_settings.amiibo_reader, sizeof g_settings.amiibo_reader, "%s", key);
        settings_save();
    };
    if (!n) {
        snprintf(desc, sizeof desc, tr("No figure dumps yet. Put the dumps (.bin) in the folder %s, then choose one here."), amiibo_folder());
        hint(desc);
    }
    if (!amiibo_has_keys()) {
        snprintf(desc, sizeof desc, tr("Without the keys (key_retail.bin in the folder %s), figures give no game data: no nickname, no hearts."), amiibo_folder());
        hint(desc);
    }
    if (n) {
        std::vector<const char *> names = {tr("All")};  // (the figures come sorted by series)
        for (int i = 0; i < n; i++)
            if (amiibo_at(i)->series[0] && strcmp(names.back(), amiibo_at(i)->series)) names.push_back(amiibo_at(i)->series);
        opt_text("Search", search, sizeof search, "", "Only the figures whose name or series contains this text.");
        opt_choice("Series", &series, names.data(), (int)names.size(), 0, "The figures of one series.", false);
        if (opt_action("None", on < 0 ? tr("On the reader") : "", "The figure the game's reader finds when it looks for an amiibo (the amiibo rune). None: it finds no figure.", false))
            choose(-1);
        for (int i = 0; i < n; i++) {
            const Amiibo *f = amiibo_at(i);
            if (series > 0 && series < (int)names.size() && strcmp(f->series, names[series])) continue;
            if (search[0] && !has_text(f->name, search) && !has_text(f->series, search)) continue;
            std::string d;
            if (ImGui::IsRectVisible(ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 1.9f))) {  // (only a row on screen can show it)
                char id[17];
                for (int k = 0; k < 8; k++) snprintf(id + 2 * k, 3, "%02x", f->id[k]);
                d = std::string(f->name) + "\n" + tr("Series") + ": " + f->series + "\n" + tr("amiibo ID") + ": " + id;
            }
            ImGui::PushID(i);  // (two series can have a figure of the same name)
            if (opt_action(f->name, i == on ? tr("On the reader") : "", d.c_str(), false)) choose(i);
            ImGui::PopID();
        }
    }
    opt_end();
}

extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_GAME = 1, RT_REBOOT_TITLE = 2)

// Text and voice languages (runtime/language.c). The game reads both when it starts: in game they apply after
// Quit > Start screen and Play.
static void tab_language(bool in_game) {
    opt_begin("##language", ImGui::GetFontSize() / 34);
    opt_section("Language");
    static const char *tnames[32], *vnames[32];
    for (int i = 0; i < g_ntext_languages && i < 32; i++) tnames[i] = g_text_languages[i].name;
    for (int i = 0; i < g_nvoice_languages && i < 32; i++) vnames[i] = g_voice_languages[i].name;
    const char *later = in_game ? tr("\n\nApplies the next time the game starts: Restart now below, or Quit > Start "
                                     "screen, then Play.") : "";
    char d1[600], d2[800];
    snprintf(d1, sizeof d1, tr("The language of the game's texts and of these menus. Auto: your system's language "
                               "(English if the game doesn't have it).%s"), later);
    snprintf(d2, sizeof d2, tr("The language the characters speak. Same as text: the voices the game picks for the text "
                               "language (Japanese for Korean and Chinese, English for the other languages it has no "
                               "voices for). Any other: those voices with any text language.%s"), later);
    int text = language_text_index();  // (of the languages the game files have: Thai from 1.9.0 on)
    if (opt_choice("Text", &text, tnames, language_text_count(), 0, d1, false)) g_settings.text_language = text;
    opt_choice("Voices", &g_settings.voice_language, vnames, g_nvoice_languages, 0, d2, false);
    if (in_game && language_pending() &&
        opt_action_button("Restart now", "", "Starts the game again with these languages. Progress since your last save is lost.",
                          OPT_BUTTON_PRIMARY)) {
        settings_save();
        rt_request_reboot(1);  // (RT_REBOOT_GAME: boot again at once)
    }
    opt_end();
}

// Quit: back to the start screen (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? tr("\n\nProgress since your last save is lost.") : "";
    char d1[400], d2[400];
    snprintf(d1, sizeof d1, tr("Leaves the game and goes back to the Savage Wind start screen.%s"), lost);
    snprintf(d2, sizeof d2, tr("Closes Savage Wind.%s"), lost);
    opt_begin("##quit", scale);
    opt_section("Quit");
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action("Quit to Start Screen", "", in_game ? d1 : "You're on the start screen.")) ask = 1;
        if (opt_action("Quit to Desktop", "", d2)) ask = 2;
    } else {
        // (in game it loses the progress since the last save: red, as a delete)
        if (opt_action_button(ask == 1 ? "Yes, quit to Start Screen" : "Yes, quit to Desktop", "", ask == 1 ? d1 : d2,
                              in_game ? OPT_BUTTON_DANGER : OPT_BUTTON_PRIMARY)) {
            settings_save();
            if (ask == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
        if (opt_action("Cancel", "", "Stays where you are.")) ask = 0;
    }
    opt_end();
}

// An item's picture for the description pane: made when its row is first hovered or selected (only is_shown: the
// list's other rows offer theirs if they have one) and kept, the last 64 of them.
struct ItemIcon { int item, w, h; unsigned long long tex; };
static const ItemIcon *item_icon(int i, bool is_shown) {
    static std::vector<ItemIcon> icons;  // (most recently made last)
    for (const ItemIcon &c : icons)
        if (c.item == i) return &c;
    if (!is_shown) return NULL;
    ItemIcon c = {i, 0, 0, 0};
    if (unsigned char *px = items_icon(i, &c.w, &c.h)) {
        c.tex = ui_texture_rgba(px, c.w, c.h);
        free(px);
    }
    if (icons.size() >= 64) {
        if (icons[0].tex) ui_texture_free(icons[0].tex);
        icons.erase(icons.begin());
    }
    icons.push_back(c);
    return &icons.back();
}

// What the pouch tells of an item: its name, its values and its actor (the name the give command takes)
static std::string item_desc(const GameItem *it) {
    std::string d = it->name;
    auto row = [&](const char *label, const std::string &value) { d += std::string("\n") + tr(label) + ": " + value; };
    if (it->cat <= ITEMCAT_BOW || (it->cat == ITEMCAT_ARROW && it->attack)) row("Attack power", std::to_string(it->attack));
    if (it->cat == ITEMCAT_SHIELD) row("Guard", std::to_string(it->guard));
    if (it->cat == ITEMCAT_ARMOR) row("Defense", std::to_string(it->defense));
    if (it->durability) row("Durability", std::to_string(it->durability));
    if (it->hearts > 0) {  // (in quarter hearts)
        char v[32];
        snprintf(v, sizeof v, "%g", it->hearts / 4.0);
        row("Hearts", v);
    }
    static const char *const fx[ITEMFX_COUNT] = {
        "", "Attack up", "Defense up", "Climb speed up", "Sword beam up", "Stealth up", "Guardian resist up",
        "Flame guard", "Cold resistance", "Shock resistance", "Unfreezable", "Heat resistance", "Lightning proof",
        "Sand speed up", "Snow speed up", "Swim speed up", "Extra stamina", "Fireproof",
        "Stamina recovery", "Extra hearts", "Speed up",
    };
    for (int e = 0; e < 2; e++)
        if (it->effect[e]) row("Effect", tr(fx[it->effect[e]]));
    if (it->cat == ITEMCAT_MATERIAL && it->price > 0) row("Selling price", std::to_string(it->price));  // (gear can't be sold)
    return d + "\n\n" + it->actor;
}

// Cheats > Collectible hints on the map (runtime/collectibles.h): the switch. The hints themselves are drawn over the
// game's map (collect_map_draw) while D-pad Down is held.
static void cheats_collectibles(void) {
    bool map_ok = !strcmp(g_game_version, "1.9.0");  // (the map's offsets are 1.9.0's)
    int key = g_bind_key[BIND_DOWN];  // (the keyboard's key for D-pad Down, as bound in Controls)
    char desc_k[768], desc_s[768], desc_b[768], desc_c[768];
    if (key) {
        const char *kname = tr(bind_key_label(key));
        snprintf(desc_k, sizeof desc_k,
                 tr("Hold D-pad Down or %s on the game's map to see faint circles around the Korok seeds you haven't "
                    "found yet, and how many the region under the cursor has. Only in regions whose tower you have "
                    "activated."),
                 kname);
        snprintf(desc_s, sizeof desc_s,
                 tr("Hold D-pad Down or %s on the game's map to see faint circles around the shrines you haven't "
                    "found yet, and how many the region under the cursor has. Only in regions whose tower you have "
                    "activated."),
                 kname);
        snprintf(desc_c, sizeof desc_c,
                 tr("Hold D-pad Down or %s on the game's map to see faint circles around the treasure chests you haven't "
                    "opened yet, and how many the region under the cursor has. Only in regions whose tower you have "
                    "activated."),
                 kname);
        snprintf(desc_b, sizeof desc_b,
                 tr("Hold D-pad Down or %s on the game's map to see faint circles around the mini-bosses you haven't "
                    "defeated yet, and how many the region under the cursor has. Only in regions whose tower you have "
                    "activated."),
                 kname);
    }
    if (!map_ok) opt_disable_next();
    opt_toggle("Korok hints on the map", &g_settings.collectibles_map_koroks, false,
               !map_ok ? "Faint circles around the Korok seeds you haven't found yet, on the game's map. "
                         "Needs version 1.9.0 of the game."
               : key ? desc_k
                     : "Hold D-pad Down on the game's map to see faint circles around the Korok seeds you haven't "
                       "found yet, and how many the region under the cursor has. Only in regions whose tower you "
                       "have activated.");
    if (!map_ok) opt_disable_next();
    opt_toggle("Shrine hints on the map", &g_settings.collectibles_map_shrines, false,
               !map_ok ? "Faint circles around the shrines you haven't found yet, on the game's map. "
                         "Needs version 1.9.0 of the game."
               : key ? desc_s
                     : "Hold D-pad Down on the game's map to see faint circles around the shrines you haven't "
                       "found yet, and how many the region under the cursor has. Only in regions whose tower you "
                       "have activated.");
    if (!map_ok) opt_disable_next();
    opt_toggle("Mini-boss hints on the map", &g_settings.collectibles_map_bosses, false,
               !map_ok ? "Faint circles around the mini-bosses you haven't defeated yet, on the game's map. "
                         "Needs version 1.9.0 of the game."
               : key ? desc_b
                     : "Hold D-pad Down on the game's map to see faint circles around the mini-bosses you haven't "
                       "defeated yet, and how many the region under the cursor has. Only in regions whose tower you "
                       "have activated.");
    if (!map_ok) opt_disable_next();
    opt_toggle("Treasure chest hints on the map", &g_settings.collectibles_map_chests, false,
               !map_ok ? "Faint circles around the treasure chests you haven't opened yet, on the game's map. "
                         "Needs version 1.9.0 of the game."
               : key ? desc_c
                     : "Hold D-pad Down on the game's map to see faint circles around the treasure chests you haven't "
                       "opened yet, and how many the region under the cursor has. Only in regions whose tower you "
                       "have activated.");
}

// The Cheats tab (in game only): any of the game's items, in any amount, into the pouch through the game's own item
// get (runtime/items.h; the console's give command does the same). Cheats, and labelled so: the game's own menus
// stay as they are.
static void tab_cheats(void) {
    static char search[64];
    static int cat;  // the row of cats below: 0 none chosen yet
    static float amount = 1;
    static char notice[160];
    static unsigned waiting;  // the request the notice waits to tell the result of
    static bool waiting_remove;
    static int mode;          // 0 add, 1 remove unequipped armor
    opt_begin("##cheats", ImGui::GetFontSize() / 34);
    cheats_options();
    opt_section("Map");
    cheats_collectibles();
    if (strcmp(g_game_version, "1.9.0")) opt_disable_next();
    opt_toggle("Interactive map", &g_settings.map_atlas, false,
               "Press D-pad Down on the game's map to show or hide the exact places of what there is to find, done and left. "
               "On the keyboard: 4 (Controls can change it), then the arrow keys and Enter, or the mouse, to choose what is shown. "
               "Zoomed far out, a number says how many are left around there. The hints above aren't drawn while this is on. "
               "Needs version 1.9.0 of the game.");
    if (!g_settings.map_atlas || strcmp(g_game_version, "1.9.0")) opt_disable_next();
    opt_toggle("Interactive map: every region", &g_settings.map_atlas_all, false,
               "The interactive map also shows the places in the regions whose tower you haven't activated.");
    // every place the map has a marker for (runtime/place_display.c: its count, travel bit and colour)
    opt_toggle("Show shrines and towers", &g_settings.show_all_places, false,
               "Shows every shrine, tower, stable and ancient lab on the map, and makes the shrines, towers and "
               "labs travel destinations (a stable is shown but never travelled to). Nothing is saved and no "
               "tower is activated, so the map fog stays as it is.");
    static const char *const pins[] = {"Off", "On the map", "On the map and in the world"};
    if (strcmp(g_game_version, "1.9.0")) opt_disable_next();
    opt_choice("More light beacons", &g_settings.map_pins, pins, 3, 0,
               "Up to 200 light beacons besides the game's five. Press D-pad Up on the game's map to place one at the cursor, "
               "or to take away the one under it. They are kept next to your save, which isn't changed. Needs version 1.9.0 of "
               "the game.");
    opt_toggle("More map stamps", &g_settings.more_stamps, false,
               "Up to 99,999 stamps on the map instead of 100. Those you placed stay when you turn it off. The game "
               "without Savage Wind only keeps 100 of them.");
    if (opt_collecting()) return;  // (the Search page finds options, not the game's items)
    opt_section("Add items");
    hint(tr("These are cheats: they put items in your pouch. The list comes from your game files; nothing of the game is shipped."));
    if (!items_available()) {
        hint(tr("Items are added in game only."));
        opt_end();
        return;
    }
    items_names_drawn();
    // A dropdown of kinds, none open at first: the whole list at once was too long to find anything in. Critters and
    // fairies are materials to the game (Animal_Insect_*), listed apart here.
    enum { C_NONE, C_WEAPON, C_BOW, C_SHIELD, C_ARROW, C_ARMOR, C_MATERIAL, C_CRITTER, C_ALL, C_COUNT };
    static const char *cats[C_COUNT] = {"Choose a category", "Weapons", "Bows", "Shields", "Arrows", "Armour", "Materials",
                                        "Critters and fairies", "All"};
    bool can_remove = items_remove_available();
    if (can_remove) {
        static const char *const modes[] = {"Add", "Remove armor"};
        opt_choice(tr("Action"), &mode, modes, 2, 0,
                   tr("Add items to the pouch, or remove one unequipped piece of armor (useful for duplicate or quest armor)."));
    } else
        mode = 0;
    opt_text(tr("Search"), search, sizeof search, "", tr("Only the items whose name, actor or pinyin contains this text ('luyu' finds 鲈鱼)."));
    if (mode == 0) {
        opt_dropdown(tr("Category"), &cat, cats, C_COUNT, C_NONE, tr("The items of one kind."));
        opt_slider(tr("Amount"), &amount, 1, 99, 1, 1, "%g",
                   tr("How many the Add button puts in the pouch. Stacks (arrows, materials) take them at once."));
    }
    if (waiting) {
        ItemResult done = items_last_result();
        if (done.seq >= waiting) {
            waiting = 0;
            bool was_remove = waiting_remove;
            waiting_remove = false;
            const GameItem *got = items_at(done.item);
            if (!got) notice[0] = 0;
            else if (was_remove && done.added > 0) snprintf(notice, sizeof notice, tr("Removed one unequipped %s from the pouch."), got->name);
            else if (was_remove) snprintf(notice, sizeof notice, tr("No unequipped copy of %s found in the pouch."), got->name);
            else if (done.added == done.asked) snprintf(notice, sizeof notice, tr("Added %d x %s to the pouch."), done.added, got->name);
            else snprintf(notice, sizeof notice, tr("No room in the pouch: added %d of %d x %s."), done.added, done.asked, got->name);
        }
    }
    if (notice[0]) ImGui::TextDisabled("%s", notice);
    if (mode == 0 && cat == C_NONE && !search[0]) hint(tr("Choose a category, or type in Search, to see the items."));
    for (int i = 0, n = items_count(); i < n && (mode == 1 || cat != C_NONE || search[0]); i++) {
        const GameItem *it = items_at(i);
        if (mode == 1) {
            if (it->cat != ITEMCAT_ARMOR || it->stack) continue;
        } else {
            bool critter = !strncmp(it->actor, "Animal_Insect", 13);
            int c = critter ? C_CRITTER : it->cat == ITEMCAT_WEAPON ? C_WEAPON : it->cat == ITEMCAT_BOW ? C_BOW
                  : it->cat == ITEMCAT_SHIELD ? C_SHIELD : it->cat == ITEMCAT_ARROW ? C_ARROW
                  : it->cat == ITEMCAT_ARMOR ? C_ARMOR : C_MATERIAL;
            if (cat != C_NONE && cat != C_ALL && c != cat) continue;
        }
        if (search[0] && !items_matches(i, search)) continue;
        // (only a row on screen can be hovered or selected: the list is long, its other rows need no description)
        bool seen = ImGui::IsRectVisible(ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 1.9f));
        if (opt_action(it->name, tr(mode == 1 ? "Remove" : "Add"), seen ? item_desc(it).c_str() : NULL, false)) {
            bool queued = mode == 1 ? items_request_remove(i) : items_request(i, (int)amount);
            if (queued) {
                ach_cheat_used();
                waiting = items_requested();
                waiting_remove = mode == 1;
                if (mode == 1) snprintf(notice, sizeof notice, tr("Waiting until you are in play: remove %s."), it->name);
                else snprintf(notice, sizeof notice, tr("Waiting until you are in play: %d x %s."), (int)amount, it->name);
            } else
                snprintf(notice, sizeof notice, "%s", tr("Too many requests waiting; try again in a moment."));
        }
        bool shown = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible);
        const ItemIcon *icon = item_icon(i, shown);
        if (icon && icon->tex) opt_desc_image(icon->tex, icon->w, icon->h);
    }
    opt_end();
}

static void tp_send(float x, float y, float z, const char *name, char *notice, size_t n, bool *active) {
    if (control_tp_request(x, y, z)) {
        ach_cheat_used();
        *active = true;
        snprintf(notice, n, tr("Teleporting to %s..."), name);
    } else {
        snprintf(notice, n, "%s", tr("A teleport is already in progress."));
    }
}

// The Teleport tab (in game only): saved bookmarks (runtime/bookmarks.h) and named places (runtime/control_places.h),
// teleporting through control_tp_request().
static void tab_teleport(void) {
    static char bm_name[BOOKMARK_NAME_MAX];
    static char search[64];
    static int cat;  // 0 none, 1..6 PlaceKind, 7 all
    static bool del_mode;
    static char notice[200];
    static bool tp_active;
    opt_begin("##teleport", ImGui::GetFontSize() / 34);
    float cur[3] = {0};
    if (!control_tp_link_pos(cur)) {
        hint(tr("Teleport is available in play only."));
        opt_end();
        return;
    }
    char tp_msg[200] = "";
    int st = control_tp_status(tp_msg, sizeof tp_msg);
    if (st == 1) {
        tp_active = true;
        snprintf(notice, sizeof notice, "%s", tr(tp_msg));
    } else if (tp_active) {
        tp_active = false;
        snprintf(notice, sizeof notice, "%s", tp_msg[0] ? tp_msg : tr("Arrived"));
    }
    if (notice[0]) ImGui::TextDisabled("%s", notice);

    opt_section(tr("Bookmarks"));
    opt_text(tr("Bookmark name"), bm_name, sizeof bm_name, tr("Current spot"),
             tr("Name for a new bookmark at Link's current position."));
    char cur_desc[96];
    snprintf(cur_desc, sizeof cur_desc, "%.1f, %.1f, %.1f", cur[0], cur[1], cur[2]);
    if (opt_action(tr("Bookmark current position"), tr("Save"), cur_desc, false)) {
        if (bookmarks_add(bm_name, cur[0], cur[1], cur[2])) {
            snprintf(notice, sizeof notice, tr("Saved bookmark at %.1f, %.1f, %.1f."), cur[0], cur[1], cur[2]);
            bm_name[0] = 0;
        } else {
            snprintf(notice, sizeof notice, "%s", tr("Bookmark list is full."));
        }
    }
    int nb = bookmarks_count();
    if (nb > 0) {
        opt_toggle("Delete bookmarks", &del_mode, false,
                   "When on, selecting a saved bookmark removes it instead of teleporting.");
        for (int i = 0; i < nb; i++) {
            const Bookmark *b = bookmarks_at(i);
            if (!b) continue;
            char desc[96];
            snprintf(desc, sizeof desc, "%.1f, %.1f, %.1f", b->x, b->y, b->z);
            if (opt_action(b->name, del_mode ? tr("Delete") : tr("Teleport"), desc, false)) {
                if (del_mode) {
                    bookmarks_remove(i);
                    snprintf(notice, sizeof notice, "%s", tr("Bookmark removed."));
                    break;
                }
                tp_send(b->x, b->y + 1.0f, b->z, b->name, notice, sizeof notice, &tp_active);
            }
        }
    }

    opt_section(tr("Places"));
    enum { P_NONE, P_SHRINE, P_TOWER, P_STABLE, P_VILLAGE, P_LANDMARK, P_KOROK, P_ALL, P_COUNT };
    static const char *cats[P_COUNT] = {"Choose a category", "Shrines", "Towers", "Stables",
                                        "Villages", "Landmarks", "Koroks", "All"};
    opt_text(tr("Search"), search, sizeof search, "", tr("Only the places whose name matches this text."));
    opt_dropdown(tr("Category"), &cat, cats, P_COUNT, P_NONE, tr("The places of one kind."));
    if (cat == P_NONE && !search[0]) hint(tr("Choose a category, or type in Search, to see places."));
    if (cat != P_NONE || search[0]) {
        int kind = cat >= P_SHRINE && cat <= P_KOROK ? (cat - 1) : -1;
        char wbuf[64];
        snprintf(wbuf, sizeof wbuf, "%s", search);
        char *words[12];
        int nw = 0;
        for (char *tok = strtok(wbuf, " \t"); tok && nw < 12; tok = strtok(NULL, " \t")) words[nw++] = tok;
        const Place *hits[200];
        int total = place_list(kind, nw, words, hits, 200);
        int shown = total < 200 ? total : 200;
        for (int i = 0; i < shown; i++) {
            const Place *p = hits[i];
            bool vis = ImGui::IsRectVisible(ImVec2(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 1.9f));
            std::string desc;
            if (vis) {
                desc = place_kind_name(p->kind);
                if (p->sub && p->sub[0]) desc += std::string(" - ") + p->sub;
            }
            if (opt_action(p->name, tr("Teleport"), vis ? desc.c_str() : NULL, false)) {
                float lift = p->ground ? 1.0f : p->kind == PLACE_KOROK ? 2.0f : 3.0f;
                tp_send(p->x, p->y + lift, p->z, p->name, notice, sizeof notice, &tp_active);
            }
        }
        if (total > 200) {
            char more[96];
            snprintf(more, sizeof more, tr("Showing first 200 of %d matches. Narrow Search to see more."), total);
            hint(more);
        }
    }
    opt_end();
}

static void tab_about(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin_inline("##controls", scale);
    header("Movement");
    toggle("D-pad as left stick", &g_settings.dpad_move);
    hint("The d-pad (and the arrow keys) also move like the left stick while the stick is at rest.");
    ImGui::Spacing();
    header("Mouse");
    opt_toggle("PC mouse pointer", &g_settings.pc_cursor, true,
               "Point and click in menus and map. Esc pauses/goes back; F2 frees the cursor.");
    opt_toggle("Custom cursor", &g_settings.custom_cursor, true,
               "Use Savage Wind's Sheikah arrow cursor instead of the system cursor.");
    static char cur_msg[640];
    if (opt_button("Save Windows cursor (.cur)",
                   "Write Savage Wind's Sheikah arrow cursor as a multi-DPI sheikah.cur file in the data folder "
                   "for use in Windows Mouse Pointer settings.")) {
        std::string cur_path = std::string(rt_data_root()) + "/sheikah.cur";
        if (sheikah_cursor_save_cur(cur_path.c_str())) snprintf(cur_msg, sizeof cur_msg, tr("Saved to %s"), cur_path.c_str());
        else snprintf(cur_msg, sizeof cur_msg, "%s", tr("Could not save cursor file."));
    }
    if (cur_msg[0]) hint(cur_msg);
    toggle("Mouse camera", &g_settings.mouse_camera);
    hint("The mouse turns the camera. Pointer off: Esc frees it; pointer on: F2 frees it.");
    float sens = roundf(g_settings.mouse_sens * 100);
    if (opt_slider("Mouse sensitivity", &sens, 10, 1000, 5, MOUSE_SENS_DEFAULT * 100, "%g%%", "How fast the mouse turns the camera."))
        g_settings.mouse_sens = sens / 100.0f;
    float sens_y = roundf(g_settings.mouse_sens_y * 100);
    if (opt_slider("Mouse vertical sensitivity", &sens_y, 50, 200, 5, 100, "%g%%",
                   "Up and down, as a percentage of the mouse sensitivity."))
        g_settings.mouse_sens_y = sens_y / 100.0f;
    toggle("Invert mouse Y", &g_settings.mouse_invert_y);
    opt_toggle("Mouse bow aiming", &g_settings.pc_bow, false,
               "Hold the right mouse button to draw and aim your bow, click the left button to fire, and let go of the "
               "right button to put it away. While this is on, the right mouse button no longer raises the shield: "
               "bind the shield to another key under Key bindings.");
    ImGui::Spacing();
    header("Controls");
    void game_items_f1_rows(int which);
    game_items_f1_rows(4);
    opt_toggle("Controller rumble", &g_settings.rumble, true, "Vibrate the controller during play.");
    if (g_settings.rumble) {
        float r = (float)g_settings.rumble_strength;
        if (opt_slider("Rumble strength", &r, RUMBLE_STRENGTH_MIN, RUMBLE_STRENGTH_MAX, 10, RUMBLE_STRENGTH_DEFAULT, "%g%%",
                       "100% is the game's own."))
            g_settings.rumble_strength = (int)r;
    }
    opt_toggle("Adaptive triggers", &g_settings.adaptive_triggers, false,
               "On a DualSense, the trigger that draws the bow gets heavier like a string. With Steam Input off for the game.");
    opt_toggle("DualSense haptics", &g_settings.dualsense_haptics, false,
               "On a DualSense, vibration uses the controller's fine haptics with the game's own frequencies, with a USB cable or over Bluetooth. With Steam Input off for the game.");
    opt_toggle("DualSense lightbar", &g_settings.dualsense_lightbar, false,
               "On a DualSense or DualShock 4, colour the lightbar by Link's health (green, amber, red).");
    static const char *const ds_spk_modes[DS_SPEAKER_COUNT] = {"Off", "Layered", "Focused"};
    opt_choice("DualSense speaker", &g_settings.dualsense_speaker_mode, ds_spk_modes, DS_SPEAKER_COUNT, DS_SPEAKER_OFF,
               "On a DualSense with a USB cable, play Sheikah Slate cues, bow twang and rain on the controller's speaker. Layered keeps the main audio fuller; Focused lowers handheld cues more on the main speakers. Disabled automatically when headphones are routed through the controller.");
    if (g_settings.dualsense_speaker_mode == DS_SPEAKER_OFF) opt_disable_next();
    {
        float sv = (float)g_settings.dualsense_speaker_volume;
        if (opt_slider("DualSense speaker volume", &sv, DS_SPEAKER_VOL_MIN, DS_SPEAKER_VOL_MAX, 5, DS_SPEAKER_VOL_DEFAULT, "%g%%",
                       "Loudness of the DualSense controller's built-in speaker."))
            g_settings.dualsense_speaker_volume = (int)lroundf(sv);
        ds_speaker_main_row();
    }
    opt_toggle("Free camera with both sticks", &g_settings.freecam_sticks, true,
               "Clicking both sticks together turns the free camera on and off. Home on the keyboard always does. "
               "While it's on: F8 or d-pad up changes the filter, [ and ] or d-pad left and right the hour, F7 or "
               "d-pad down saves a picture in the screenshots folder.");
    opt_toggle("Allow Controller in background", &g_settings.controller_unfocused, false,
               "Allow Controller use when the game is in the background");
    opt_toggle("Pause when the controller disconnects", &g_settings.pause_on_pad_loss, false,
               "Open the game's pause menu when the controller you are playing with disconnects, as with an empty "
               "battery. During a cutscene or a talk it opens afterwards.");
    opt_toggle("Controller camera speed", &g_settings.stick_cam_on, false,
               "The right stick turns the camera faster than the game allows, at the two speeds below.");
    if (g_settings.stick_cam_on) {
        float cx = (float)g_settings.stick_cam_x, cy = (float)g_settings.stick_cam_y;
        if (opt_slider("Left and right speed", &cx, STICK_CAM_MIN, STICK_CAM_MAX, 25, STICK_CAM_DEFAULT, "%g%%",
                       "100% is the game's own speed."))
            g_settings.stick_cam_x = (int)cx;
        if (opt_slider("Up and down speed", &cy, STICK_CAM_MIN, STICK_CAM_MAX, 25, STICK_CAM_DEFAULT, "%g%%",
                       "100% is the game's own speed."))
            g_settings.stick_cam_y = (int)cy;
    }
    float dz_l = roundf(g_settings.stick_deadzone[0] * 100);
    if (opt_slider("Left stick dead zone", &dz_l, 0, 50, 1, STICK_DEADZONE_DEFAULT * 100, "%g%%",
                   "How far the stick must move before it counts. Raise it if the stick drifts."))
        g_settings.stick_deadzone[0] = dz_l / 100.0f;
    float dz_r = roundf(g_settings.stick_deadzone[1] * 100);
    if (opt_slider("Right stick dead zone", &dz_r, 0, 50, 1, STICK_DEADZONE_DEFAULT * 100, "%g%%",
                   "How far the stick must move before it counts. Raise it if the stick drifts."))
        g_settings.stick_deadzone[1] = dz_r / 100.0f;
    opt_toggle("Toggle shield / focus (ZL)", &g_settings.toggle_zl, false,
               "Press ZL once in play to hold your shield or lock on; press ZL again to release.");
    static const char *const guard_modes[] = {"On", "Off", "Hold"};
    opt_choice("Crouch while guarding", &g_settings.guard_crouch, guard_modes, GUARD_ACTION_COUNT, GUARD_ACTION_ON,
               "On activates immediately. Off blocks the action. Hold requires 0.3 seconds.");
    opt_choice("Scope while guarding", &g_settings.guard_scope, guard_modes, GUARD_ACTION_COUNT, GUARD_ACTION_ON,
               "On activates immediately. Off blocks the action. Hold requires 0.3 seconds.");
    opt_toggle("Toggle bow aim (ZR)", &g_settings.toggle_zr, false,
               "Press ZR once in play to draw and hold your bow; press ZR again to shoot.");
    opt_toggle("Toggle sprint", &g_settings.toggle_sprint, false,
               "Press the sprint button once while moving and Link keeps sprinting until he stops or you press it "
               "again. Not on horseback.");
    ImGui::Spacing();
    header("Prompts and motion");
    game_items_f1_rows(1);
    opt_end_inline();
    ImGui::Spacing();
    if (opt_collect_row("Key bindings", "Which key, mouse button or controller button does what.")) return;
    if (opt_goto_hit("Key bindings")) ImGui::SetScrollHereY(0);
    controls_bindings_draw(scale);
    ImGui::Spacing();
    header("Menu");
    ImGui::TextUnformatted(tr("Open / close this menu:  F1, Esc, the controller's Home / Xbox / PlayStation button, or Back + Start"));
    ImGui::TextUnformatted(tr("Switch tabs:  L / R  (Q / E)        Back:  B  (Esc)"));
    ImGui::TextUnformatted(tr("Fullscreen:  F11 / Alt+Enter"));
    ImGui::TextUnformatted(tr("30 fps for a physics puzzle, until pressed again:  F5"));
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_open_serial.fetch_add(1);
    saves_tab_unload();
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

// Performance overlay (F10), in the style of MangoHud: the game's frame rate and frame times, and the machine's load
// and temperatures (runtime/perfmon.c). Numbers the platform doesn't give read "-".
static void perf_cell(const char *fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) ImGui::TextDisabled("-");
    else ImGui::Text(fmt, v);
}
// ------------------------------------------------------------------ Collectible hints on the map (runtime/collectibles.h)
// Cheats > Collectible hints on the map. While D-pad Down is held on the game's map (the raw input BIND_DOWN, so it
// follows the player's binding; the map itself does nothing with the d-pad), soft circles fade in around the Korok seeds
// and shrines not found yet in the regions whose tower is activated, and the region under the map's cursor shows its
// counts top right, in the style of the game's own "Current Location" label. A real spot is somewhere inside its circle
// (an offset fixed per item), not at its centre. Drawn only: the points come from the reader's last read, taken again a
// few times a second. While the map is up, a prompt for it ("Hints" and the button) sits on the map's own prompt bar.
// Numbers in the panel are in a 2560x1440 picture's pixels (the mockups'), times u; its text is about a tenth larger than
// the mockups' Fira Sans, as the game's own font is narrower.
#define COLLECT_R 70.f        // a hint circle's radius, in world units
#define COLLECT_FADE_S .25f   // the fade in and out, seconds
extern "C" uint64_t input_buttons_now(void);  // (runtime/hle/input.c)
static float g_collect_alpha;  // the hints' fade: 0 hidden .. 1 shown

static bool collect_map_held(void) { return (input_buttons_now() >> BIND_DOWN) & 1; }

// The map is up with the option on, and the hints can show: the records are being read or have been (not game files
// without the Korok seeds and shrines as expected, nor records that couldn't be read). Polled even then, so they are
// read while the map is up, there when the button is held, and a failed read is tried again.
static bool collect_map_on(CollectMapView *v, bool *ready) {
    if (!settings_collectibles_map() || !collectibles_map_view(v)) return false;
    CollectState s = collectibles_poll();
    *ready = s == COLLECT_READY;
    return s == COLLECT_READING || s == COLLECT_READY;
}

static bool collect_map_shown(void) {
    CollectMapView v;
    bool ready;
    if (!collect_map_on(&v, &ready)) {
        g_collect_alpha = 0;
        return false;
    }
    return true;  // (the prompt shows while the map is up)
}

ImU32 collect_col(int r, int g, int b, float a) { return IM_COL32(r, g, b, (int)(fminf(fmaxf(a, 0), 1) * 255 + .5f)); }

// A hint's centre, from the real spot: fixed per item (seeded by its flag's hash), up to 0.75 of the radius away
static void collect_offset(uint32_t seed, float *dx, float *dz) {
    uint32_t h = seed;  // (murmur3's finaliser: neighbouring hashes land far apart)
    h ^= h >> 16, h *= 0x85ebca6bu, h ^= h >> 13, h *= 0xc2b2ae35u, h ^= h >> 16;
    float a = (h & 0xffff) / 65536.f * 6.2831853f, d = COLLECT_R * .75f * sqrtf((h >> 16) / 65536.f);
    *dx = d * cosf(a), *dz = d * sinf(a);
}

// A soft disc: strongest in the middle, falling as (1 - d)^0.8 to a third, kept at that third to the edge (the chosen
// mockup's fill). Rings of vertices with their own alpha; overlapping discs add up.
static void collect_disc(ImDrawList *dl, ImVec2 c, float r, int cr, int cg, int cb, float a) {
    static const float ring[] = {.25f, .5f, .747f, .97f, 1}, fall[] = {.794f, .574f, .333f, .333f, 0};
    const int rings = 5, seg = (int)fminf(48, fmaxf(16, r * .4f));
    float cs[48], sn[48];
    for (int i = 0; i < seg; i++) cs[i] = cosf(i * 6.2831853f / seg), sn[i] = sinf(i * 6.2831853f / seg);
    ImVec2 uv = dl->_Data->TexUvWhitePixel;
    dl->PrimReserve(seg * 3 + (rings - 1) * seg * 6, 1 + rings * seg);
    unsigned base = dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(c, uv, collect_col(cr, cg, cb, a));
    for (int k = 0; k < rings; k++)
        for (int i = 0; i < seg; i++)
            dl->PrimWriteVtx(ImVec2(c.x + cs[i] * r * ring[k], c.y + sn[i] * r * ring[k]), uv, collect_col(cr, cg, cb, a * fall[k]));
    for (int i = 0; i < seg; i++) {
        int j = (i + 1) % seg;
        dl->PrimWriteIdx((ImDrawIdx)base), dl->PrimWriteIdx((ImDrawIdx)(base + 1 + i)), dl->PrimWriteIdx((ImDrawIdx)(base + 1 + j));
    }
    for (int k = 0; k + 1 < rings; k++)
        for (int i = 0; i < seg; i++) {
            unsigned j = (i + 1) % seg, in = base + 1 + k * seg, out = in + seg;
            dl->PrimWriteIdx((ImDrawIdx)(in + i)), dl->PrimWriteIdx((ImDrawIdx)(out + i)), dl->PrimWriteIdx((ImDrawIdx)(out + j));
            dl->PrimWriteIdx((ImDrawIdx)(in + i)), dl->PrimWriteIdx((ImDrawIdx)(out + j)), dl->PrimWriteIdx((ImDrawIdx)(in + j));
        }
}

// A flat disc, its edge feathered over the outer 6% (the ground dimmed under a hint on light ground)
static void collect_flat(ImDrawList *dl, ImVec2 c, float r, int cr, int cg, int cb, float a) {
    const int seg = (int)fminf(48, fmaxf(16, r * .4f));
    ImVec2 uv = dl->_Data->TexUvWhitePixel;
    dl->PrimReserve(seg * 3 + seg * 6, 1 + 2 * seg);
    unsigned base = dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(c, uv, collect_col(cr, cg, cb, a));
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < seg; i++) {
            float t = i * 6.2831853f / seg, rr = r * (k ? 1 : .94f);
            dl->PrimWriteVtx(ImVec2(c.x + cosf(t) * rr, c.y + sinf(t) * rr), uv, collect_col(cr, cg, cb, k ? 0 : a));
        }
    for (int i = 0; i < seg; i++) {
        unsigned j = (i + 1) % seg, in = base + 1, out = in + seg;
        dl->PrimWriteIdx((ImDrawIdx)base), dl->PrimWriteIdx((ImDrawIdx)(in + i)), dl->PrimWriteIdx((ImDrawIdx)(in + j));
        dl->PrimWriteIdx((ImDrawIdx)(in + i)), dl->PrimWriteIdx((ImDrawIdx)(out + i)), dl->PrimWriteIdx((ImDrawIdx)(out + j));
        dl->PrimWriteIdx((ImDrawIdx)(in + i)), dl->PrimWriteIdx((ImDrawIdx)(out + j)), dl->PrimWriteIdx((ImDrawIdx)(in + j));
    }
}

// How light the ground is under a hint centred on world (x, z) with radius `rad` (world units): CIELAB L* of the mean
// colour inside it in the presenter's copy of the game image, the map's canvas only (-1: not in that copy). The copy
// shows the layout's 1280x720 units centred, fitted to it as the screen fits them (collectibles.h CollectGround).
static float collect_ground_light(const CollectGround &g, float x, float z, float rad) {
    static float lin[256];
    if (lin[255] == 0)
        for (int i = 0; i < 256; i++) {
            float c = i / 255.f;
            lin[i] = c > .04045f ? powf((c + .055f) / 1.055f, 2.4f) : c / 12.92f;
        }
    const CollectMapView &v = g.view;
    float s = fminf(g.w / 1280.f, g.h / 720.f), lx = collect_map_x(&v, x);
    float ly = -z * v.scale[1] * v.zoom + v.translate[1], r = rad * v.scale[0] * v.zoom * s;
    float cx = g.w * .5f + lx * s, cy = g.h * .5f - ly * s;
    int x0 = (int)fmaxf(floorf(cx - r), floorf(g.w * .5f - v.half[0] * s)), x1 = (int)fminf(ceilf(cx + r), ceilf(g.w * .5f + v.half[0] * s));
    int y0 = (int)fmaxf(floorf(cy - r), floorf(g.h * .5f - v.half[1] * s)), y1 = (int)fminf(ceilf(cy + r), ceilf(g.h * .5f + v.half[1] * s));
    x0 = x0 < 0 ? 0 : x0, y0 = y0 < 0 ? 0 : y0, x1 = x1 > g.w ? g.w : x1, y1 = y1 > g.h ? g.h : y1;
    unsigned sum[3] = {0, 0, 0}, n = 0;
    for (int py = y0; py < y1; py++)
        for (int px = x0; px < x1; px++) {
            float dx = px + .5f - cx, dy = py + .5f - cy;
            if (dx * dx + dy * dy >= r * r) continue;
            const uint8_t *q = g.rgba + ((size_t)py * g.w + px) * 4;
            sum[0] += q[0], sum[1] += q[1], sum[2] += q[2], n++;
        }
    if (n < 4) return -1;
    float lum = 0;
    for (int c = 0; c < 3; c++) {
        float m = (float)sum[c] / n;
        int i = (int)m;
        float f = i < 255 ? lin[i] + (lin[i + 1] - lin[i]) * (m - i) : lin[255];
        lum += f * (c == 0 ? .2126f : c == 1 ? .7152f : .0722f);
    }
    return lum > .008856f ? 116 * cbrtf(lum) - 16 : 903.3f * lum;
}

// A haze: col inside a..b, fading to nothing over `feather` around it (the panel's soft dark backing)
void collect_haze(ImDrawList *dl, ImVec2 a, ImVec2 b, float feather, ImU32 col) {
    ImVec2 uv = dl->_Data->TexUvWhitePixel;
    ImVec2 in[4] = {a, ImVec2(b.x, a.y), b, ImVec2(a.x, b.y)};
    ImVec2 out[4] = {ImVec2(a.x - feather, a.y - feather), ImVec2(b.x + feather, a.y - feather),
                     ImVec2(b.x + feather, b.y + feather), ImVec2(a.x - feather, b.y + feather)};
    dl->PrimReserve(5 * 6, 8);
    unsigned base = dl->_VtxCurrentIdx;
    for (int i = 0; i < 4; i++) dl->PrimWriteVtx(in[i], uv, col);
    for (int i = 0; i < 4; i++) dl->PrimWriteVtx(out[i], uv, col & ~IM_COL32_A_MASK);
    static const int quads[5][4] = {{0, 1, 2, 3}, {0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}};
    for (auto &q : quads) {
        dl->PrimWriteIdx((ImDrawIdx)(base + q[0])), dl->PrimWriteIdx((ImDrawIdx)(base + q[1])), dl->PrimWriteIdx((ImDrawIdx)(base + q[2]));
        dl->PrimWriteIdx((ImDrawIdx)(base + q[0])), dl->PrimWriteIdx((ImDrawIdx)(base + q[2])), dl->PrimWriteIdx((ImDrawIdx)(base + q[3]));
    }
}

// The game's own font for a text when it has every letter of it (quick_hint_font.mm loads it from the player's files),
// else the menu's
ImFont *collect_font(const char *text, ImFont *fallback) {
    if (!fallback) fallback = g_menu_font;
    if (!g_hint_font) return fallback;
    for (const char *p = text; *p;) {
        unsigned code;
        int n = ImTextCharFromUtf8(&code, p, nullptr);
        if (!n) break;
        p += n;
        if (!g_hint_font->FindGlyphNoFallback((ImWchar)code)) return fallback;
    }
    return g_hint_font;
}

// Text slanted as the game's italic (quick_inventory_hint_draw; slant 0: upright), with a glow: faint copies of it
// around. Its width.
float collect_text(ImDrawList *dl, ImFont *font, float size, ImVec2 pos, ImU32 col, ImU32 glow, float glow_r,
                          const char *text, float slant) {
    auto draw = [&](ImVec2 p, ImU32 c) {
        int start = dl->VtxBuffer.Size;
        dl->AddText(font, size, p, c, text);
        float base = p.y + size * .8f;
        for (int j = start; slant && j < dl->VtxBuffer.Size; j++) dl->VtxBuffer[j].pos.x += (base - dl->VtxBuffer[j].pos.y) * slant;
    };
    if (glow & IM_COL32_A_MASK)
        for (int ring = 1; ring <= 2; ring++)
            for (int k = 0; k < 10; k++) {
                float t = (k + ring * .5f) * 6.2831853f / 10, d = glow_r * ring * .5f;
                draw(ImVec2(pos.x + cosf(t) * d, pos.y + sinf(t) * d), glow);
            }
    draw(pos, col);
    return font->CalcTextSizeA(size, FLT_MAX, 0, text).x;
}

// Our own icons (not the game's): a leaf for the Korok seeds, a temple front for the shrines; centre c, size s
void collect_leaf(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    const float ca = cosf(-.6109f), sa = sinf(-.6109f);  // (tilted 35 degrees)
    auto at = [&](float w, float t) { return ImVec2(c.x + (w * ca - t * sa) * s, c.y + (w * sa + t * ca) * s); };
    ImVec2 pts[42];
    for (int i = 0; i < 21; i++) {
        float t = -1 + i / 10.f, w = .48f * sqrtf(fmaxf(0, 1 - t * t)) * (1.15f - .3f * t);
        pts[i] = at(w, t), pts[41 - i] = at(-w, t);
    }
    dl->AddConvexPolyFilled(pts, 42, col);
    dl->AddLine(at(0, -.8f), at(0, 1.f), IM_COL32(4, 22, 34, (col >> IM_COL32_A_SHIFT) & 0xff), fmaxf(1.5f, s / 7));
    dl->AddLine(at(0, 1.f), at(0, 1.5f), col, fmaxf(1.5f, s / 5));
}

void collect_temple(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    float w = fmaxf(1.5f, s / 4.5f);
    dl->AddTriangleFilled(ImVec2(c.x - s, c.y - .45f * s), ImVec2(c.x, c.y - s), ImVec2(c.x + s, c.y - .45f * s), col);
    dl->AddRectFilled(ImVec2(c.x - .7f * s, c.y - .35f * s), ImVec2(c.x - .7f * s + w, c.y + .7f * s), col);
    dl->AddRectFilled(ImVec2(c.x + .7f * s - w, c.y - .35f * s), ImVec2(c.x + .7f * s, c.y + .7f * s), col);
    dl->AddRectFilled(ImVec2(c.x - .18f * s, c.y - .1f * s), ImVec2(c.x + .18f * s, c.y + .7f * s), col);
    dl->AddRectFilled(ImVec2(c.x - s, c.y + .75f * s), ImVec2(c.x + s, c.y + .75f * s + w), col);
}

void collect_boss(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    ImU32 eye = IM_COL32(4, 22, 34, (col >> IM_COL32_A_SHIFT) & 0xff);
    dl->AddCircleFilled(ImVec2(c.x, c.y - .12f * s), .82f * s, col, 20);
    dl->AddRectFilled(ImVec2(c.x - .48f * s, c.y + .25f * s), ImVec2(c.x + .48f * s, c.y + .90f * s), col, .2f * s);
    dl->AddCircleFilled(ImVec2(c.x - .30f * s, c.y - .05f * s), .20f * s, eye, 12);
    dl->AddCircleFilled(ImVec2(c.x + .30f * s, c.y - .05f * s), .20f * s, eye, 12);
    dl->AddRectFilled(ImVec2(c.x - .18f * s, c.y + .55f * s), ImVec2(c.x - .12f * s, c.y + .92f * s), eye);
    dl->AddRectFilled(ImVec2(c.x + .12f * s, c.y + .55f * s), ImVec2(c.x + .18f * s, c.y + .92f * s), eye);
}

void collect_chest(ImDrawList *dl, ImVec2 c, float s, ImU32 col) {
    ImU32 gap = IM_COL32(4, 22, 34, (col >> IM_COL32_A_SHIFT) & 0xff);
    dl->AddRectFilled(ImVec2(c.x - .88f * s, c.y - .58f * s), ImVec2(c.x + .88f * s, c.y + .62f * s), col, .22f * s);
    dl->AddRectFilled(ImVec2(c.x - .88f * s, c.y - .12f * s), ImVec2(c.x + .88f * s, c.y + .02f * s), gap);
    dl->AddRectFilled(ImVec2(c.x - .18f * s, c.y - .20f * s), ImVec2(c.x + .18f * s, c.y + .22f * s), col, .05f * s);
}

void collect_check(ImDrawList *dl, ImVec2 c, float s, ImU32 col, float w) {
    ImVec2 pts[3] = {ImVec2(c.x - s, c.y), ImVec2(c.x - .35f * s, c.y + .65f * s), ImVec2(c.x + s, c.y - .8f * s)};
    dl->AddPolyline(pts, 3, col, 0, w);
}

// The tower region under the map's cursor: its name, a fading underline, and its Korok seeds and shrines found, top
// right inside the map's canvas (over its top edge: clear of the slate's frame). A region with everything found turns
// to a dusty blue with a check after its name.
// shown: the kinds with a row.
void collect_panel(ImDrawList *dl, int region, const CollectCounts &c, float x, float y, float u, float alpha, const bool shown[COLLECT_KINDS]) {
    static const char *named;  // (the menu's font is given the letters of each new name, for a name the game's lacks)
    const char *name = collectibles_region_name(region);
    if (!name) return;
    if (name != named) ui_register_glyphs(name), named = name;
    bool show_k = shown[COLLECT_KOROK], show_s = shown[COLLECT_SHRINE], show_b = shown[COLLECT_BOSS], show_c = shown[COLLECT_CHEST];
    if (!show_k && !show_s && !show_b && !show_c) return;
    int rows = show_k + show_s + show_b + show_c;
    // (a kind the game files or the records don't have as expected, with a mod: no count, and never done)
    bool done = (!show_k || (c.have[COLLECT_KOROK] && c.koroks == c.koroks_total)) &&
                (!show_s || (c.have[COLLECT_SHRINE] && c.shrines_found == c.shrines_total)) &&
                (!show_b || (c.have[COLLECT_BOSS] && c.bosses == c.bosses_total)) &&
                (!show_c || (c.have[COLLECT_CHEST] && c.chests == c.chests_total));
    const char *labels[COLLECT_KINDS] = {tr("Korok seeds"), tr("Shrines"), tr("Mini-bosses"), tr("Treasure chests")};
    int found[COLLECT_KINDS] = {c.koroks, c.shrines_found, c.bosses, c.chests},
        total[COLLECT_KINDS] = {c.koroks_total, c.shrines_total, c.bosses_total, c.chests_total};
    bool enabled[COLLECT_KINDS] = {show_k, show_s, show_b, show_c};
    char value[COLLECT_KINDS][32];
    float value_w[COLLECT_KINDS] = {0}, w = 520 * u;  // (wider, to the left, when a row's name and count need more)
    for (int i = 0; i < COLLECT_KINDS; i++) {
        if (!enabled[i]) continue;
        if (c.have[i]) snprintf(value[i], sizeof value[i], "%d / %d", found[i], total[i]);
        else snprintf(value[i], sizeof value[i], "-");
        value_w[i] = collect_font(value[i], g_menu_font)->CalcTextSizeA(44 * u, FLT_MAX, 0, value[i]).x;
        float label_w = collect_font(labels[i], g_menu_font)->CalcTextSizeA(44 * u, FLT_MAX, 0, labels[i]).x;
        w = fmaxf(w, 62 * u + label_w + 34 * u + value_w[i]);
    }
    x -= w - 520 * u;
    ImU32 text = done ? collect_col(150, 185, 200, alpha) : collect_col(238, 250, 255, alpha);
    ImU32 glow = done ? collect_col(30, 90, 130, .16f * alpha) : collect_col(40, 170, 255, .2f * alpha);
    ImU32 line = done ? collect_col(150, 185, 200, .82f * alpha) : collect_col(120, 225, 255, .82f * alpha);
    ImU32 icon = done ? collect_col(150, 185, 200, alpha) : collect_col(120, 225, 255, alpha);
    ImU32 row_glow = done ? 0 : collect_col(40, 170, 255, .1f * alpha);
    float box_h = 132.f + 58.f * (rows - 1);
    for (int k = 0; k < 3; k++)  // (layers: a soft edge with round corners, as a blurred box)
        collect_haze(dl, ImVec2(x + (20 - 10 * k) * u, y + (30 - 10 * k) * u), ImVec2(x + w - (10 - 10 * k) * u, y + (box_h + 10 * k) * u),
                     (30 + 30 * k) * u, collect_col(0, 10, 20, .26f * alpha));
    ImFont *big = collect_font(name, g_menu_font_big);
    float tw = collect_text(dl, big, 70 * u, ImVec2(x, y - 4 * u), text, glow, 9 * u, name);
    if (done) {
        collect_check(dl, ImVec2(x + tw + 40 * u, y + 40 * u), 18 * u, collect_col(30, 90, 130, .5f * alpha), 11 * u);
        collect_check(dl, ImVec2(x + tw + 40 * u, y + 40 * u), 18 * u, text, 7 * u);
    }
    float x0 = x - 10 * u, x1 = x + w, q = (x1 - x0) * .25f, ly = y + 92 * u;
    ImU32 none = line & ~IM_COL32_A_MASK;
    dl->AddRectFilledMultiColor(ImVec2(x0, ly), ImVec2(x0 + q, ly + 2 * u), none, line, line, none);
    dl->AddRectFilled(ImVec2(x0 + q, ly), ImVec2(x1 - q, ly + 2 * u), line);
    dl->AddRectFilledMultiColor(ImVec2(x1 - q, ly), ImVec2(x1, ly + 2 * u), line, none, none, line);
    int row = 0;
    for (int i = 0; i < COLLECT_KINDS; i++) {  // (by CollectKind)
        if (!enabled[i]) continue;
        float ry = y + (120 + row * 58) * u;
        row++;
        if (i == 0) collect_leaf(dl, ImVec2(x + 22 * u, ry + 24 * u), 17 * u, icon);
        else if (i == 1) collect_temple(dl, ImVec2(x + 22 * u, ry + 24 * u), 17 * u, icon);
        else if (i == 2) collect_boss(dl, ImVec2(x + 22 * u, ry + 24 * u), 17 * u, icon);
        else collect_chest(dl, ImVec2(x + 22 * u, ry + 24 * u), 17 * u, icon);
        collect_text(dl, collect_font(labels[i], g_menu_font), 44 * u, ImVec2(x + 62 * u, ry - 2 * u), text, row_glow, 5 * u,
                     labels[i]);
        collect_text(dl, collect_font(value[i], g_menu_font), 44 * u, ImVec2(x + w - value_w[i], ry - 2 * u), text, row_glow,
                     5 * u, value[i]);
    }
}

// The hints' prompt on the map's prompt bar, left of its first prompt and in its look (upright cyan text with a glow,
// then the button): "Hints" and the game's own D-pad Down icon, which nvn/glyphs.c redraws for the player's binding and
// device as it does the bar's own icons. Without the game's icons: the bound key or button by name, in a badge.
// `right`: how much further left to put it (a second prompt). The room it took.
float collect_prompt(ImDrawList *dl, const CollectMapView &v, float cx, float cy, float s, float u, const char *label,
                            int bind, const char *icon, float right, const char *key, bool lit, ImVec4 *box) {
    if (v.bar[2] < v.bar[0]) return 0;
    ImFont *font = collect_font(label, g_menu_font);
    float fs = 38 * u, y = cy - (v.bar[1] + v.bar[3]) * .5f * s, tw = font->CalcTextSizeA(fs, FLT_MAX, 0, label).x;
    ImU32 cyan = lit ? IM_COL32(190, 238, 255, 255) : IM_COL32(45, 192, 255, 255);
    const bool icons = g_hint_buttons && !key;
    char name[64] = "";
    float iw = 36 * u;
    if (!icons) {
        bool keyboard = glyphs_icons() == ICONS_KEYBOARD;
        snprintf(name, sizeof name, "%s", key ? key : keyboard ? tr(bind_key_label(g_bind_key[bind]))
                                                   : tr(bind_pad_label(g_bind_pad[bind], glyphs_pad_family())));
        iw = fmaxf(iw, g_menu_font->CalcTextSizeA(fs * .7f, FLT_MAX, 0, name).x + 16 * u);
    }
    // where the leftmost prompt's label starts: its picture's right edge less the padding, its button and the gap before
    // it (10, 21.5 and 7 units), and the label's width (the game's font at our size measures as the bar draws it)
    float lw = v.bar_text[0] ? collect_font(v.bar_text, g_menu_font)->CalcTextSizeA(fs, FLT_MAX, 0, v.bar_text).x : 40 * s;
    float x = cx + (v.bar[2] - 10 - 21.5f - 7) * s - lw - 94 * u - (tw + 19 * u + iw) - right;
    // no room left on the bar (long words, many prompts): a line above it, right of the map's clock and temperature
    if (x < cx - 632 * s) x = cx - 460 * s, y -= 31 * s;
    collect_text(dl, font, fs, ImVec2(x, y - fs * .5f - 2 * u), cyan, IM_COL32(45, 192, 255, 14), 5 * u, label, 0);
    float ix = x + tw + 19 * u;
    if (box) *box = ImVec4(x - 10 * u, y - 26 * u, ix + iw + 10 * u, y + 26 * u);
    if (icons) {
        dl->AddText(g_hint_buttons, 64 * u, ImVec2(ix - 7 * u, y - 32 * u), cyan, icon);
    } else {
        dl->AddRectFilled(ImVec2(ix, y - 18 * u), ImVec2(ix + iw, y + 18 * u), cyan, 6 * u);
        ImVec2 ts = g_menu_font->CalcTextSizeA(fs * .7f, FLT_MAX, 0, name);
        dl->AddText(g_menu_font, fs * .7f, ImVec2(ix + (iw - ts.x) * .5f, y - ts.y * .5f), IM_COL32(4, 22, 34, 255), name);
    }
    return tw + 19 * u + iw + 34 * u;
}

static void collect_map_draw(ImGuiIO &io) {
    CollectMapView v;
    bool ready;
    if (!collect_map_on(&v, &ready)) return;
    if (g_settings.map_atlas) {  // (it takes the hints' button)
        map_atlas_draw(io, v, ready);
        return;
    }
    float dt = fminf(fmaxf(io.DeltaTime, 0), 1 / 30.f);
    g_collect_alpha = fminf(fmaxf(g_collect_alpha + (ready && collect_map_held() ? dt : -dt) / COLLECT_FADE_S, 0), 1);
    float s = fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / (720.f + 2 * output_ui_extra_y())), u = s * .5f;
    float cx = io.DisplaySize.x * .5f, cy = io.DisplaySize.y * .5f, k0 = v.scale[0] * v.zoom, k1 = v.scale[1] * v.zoom;
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    collect_prompt(dl, v, cx, cy, s, u, tr("Hints"), BIND_DOWN, "\xee\x81\xa1", 0);  // (U+E061: D-pad Down)
    if (g_collect_alpha <= 0) return;
    float a = g_collect_alpha * g_collect_alpha * (3 - 2 * g_collect_alpha);  // (eased)
    enum { MAX_HINTS = 2400 };  // (900 Koroks, 120 shrines, 84 mini-bosses, 1168 chests)
    static CollectPoint pts[MAX_HINTS];
    static int n;
    static double taken;
    // On light ground (Eldin's rock, snow) a hint is drawn stronger: the ground under it dimmed, the fill raised. k (0..1)
    // from the ground's lightness in the presenter's copy of the game image: none up to L* 36, full from 42 (green
    // ground, fields and water measured 17-36 under the hints, Goron City 42-50, Hateno's snowfield 41-49). It eases
    // toward the latest copy's value; a hint the copy doesn't show keeps its last.
    static float k_to[MAX_HINTS], k_now[MAX_HINTS];
    static uint32_t k_seed[MAX_HINTS];
    static unsigned k_gen;
    double now = SDL_GetTicks() / 1000.0;
    if (now - taken > 0.25) {
        n = collectibles_missing(pts, (int)(sizeof pts / sizeof *pts)), taken = now;
        for (int i = 0; i < n; i++)
            if (k_seed[i] != pts[i].seed) k_seed[i] = pts[i].seed, k_to[i] = k_now[i] = -1, k_gen = 0;
    }
    collectibles_ground_ask(&v);
    CollectGround ground;
    if (collectibles_ground(&ground) && ground.gen != k_gen) {
        k_gen = ground.gen;
        for (int i = 0; i < n; i++) {
            float dx, dz;
            collect_offset(pts[i].seed, &dx, &dz);
            float l = collect_ground_light(ground, pts[i].x + dx, pts[i].z + dz, COLLECT_R);
            if (l >= 0) k_to[i] = fminf(fmaxf((l - 36) / 6, 0), 1);
        }
    }
    for (int i = 0; i < n; i++) {
        if (k_to[i] < 0) continue;
        // (the first value: shown as is while the hints fade in; a hint first measured later, panned or zoomed into view,
        // eases in from none like any change)
        if (k_now[i] < 0) k_now[i] = g_collect_alpha < 1 ? k_to[i] : 0;
        k_now[i] += fminf(fmaxf(k_to[i] - k_now[i], -dt / .25f), dt / .25f);
    }
    auto screen = [&](float x, float z) { return ImVec2(cx + collect_map_x(&v, x) * s, cy - (-z * k1 + v.translate[1]) * s); };
    ImVec2 lo(cx - v.half[0] * s, cy - v.half[1] * s), hi(cx + v.half[0] * s, cy + v.half[1] * s);
    dl->PushClipRect(lo, hi, true);
    float r = COLLECT_R * k0 * s, near = COLLECT_R * COLLECT_R;
    const char *label = NULL;  // (the kind of the circle under the cursor nearest its centre)
    for (int i = 0; i < n; i++) {
        if ((pts[i].kind == COLLECT_KOROK && !g_settings.collectibles_map_koroks) ||
            (pts[i].kind == COLLECT_SHRINE && !g_settings.collectibles_map_shrines) ||
            (pts[i].kind == COLLECT_BOSS && !g_settings.collectibles_map_bosses) ||
            (pts[i].kind == COLLECT_CHEST && !g_settings.collectibles_map_chests)) continue;
        float dx, dz;
        collect_offset(pts[i].seed, &dx, &dz);
        float x = pts[i].x + dx, z = pts[i].z + dz;
        ImVec2 p = screen(x, z);
        if (p.x < lo.x - r || p.x > hi.x + r || p.y < lo.y - r || p.y > hi.y + r) continue;
        float k = k_now[i] > 0 ? k_now[i] : 0;
        if (k > 0) collect_flat(dl, p, r, 20, 16, 12, .45f * k * a);
        if (pts[i].kind == COLLECT_KOROK) collect_disc(dl, p, r, 235, 240, 215, (.30f + .10f * k) * a);
        else if (pts[i].kind == COLLECT_SHRINE) collect_disc(dl, p, r, 255, 175, 80, (.42f + .10f * k) * a);
        else if (pts[i].kind == COLLECT_BOSS) collect_disc(dl, p, r, 235, 95, 105, (.42f + .10f * k) * a);
        else collect_disc(dl, p, r, 190, 198, 206, (.34f + .10f * k) * a);
        float cdx = v.cursor[0] - x, cdz = v.cursor[1] - z, d = cdx * cdx + cdz * cdz;
        if (d < near)
            near = d, label = pts[i].kind == COLLECT_KOROK ? "Korok seed" : pts[i].kind == COLLECT_SHRINE ? "Shrine"
                            : pts[i].kind == COLLECT_BOSS ? "Mini-boss" : "Treasure chest";
    }
    if (label) {  // (beside the cursor's frame, right: the game's own label for a place goes left)
        ImVec2 c = screen(v.cursor[0], v.cursor[1]);
        label = tr(label);
        collect_text(dl, collect_font(label, g_menu_font), 36 * u, ImVec2(c.x + 95 * u, c.y - 22 * u),
                     collect_col(238, 250, 255, a), collect_col(40, 170, 255, .16f * a), 6 * u, label);
    }
    dl->PopClipRect();
    int region = collectibles_region_at(v.cursor[0], v.cursor[1]);
    CollectCounts c;
    if (region >= 0 && collectibles_counts(region, &c) && c.tower) {
        const bool shown[COLLECT_KINDS] = {g_settings.collectibles_map_koroks, g_settings.collectibles_map_shrines,
                                           g_settings.collectibles_map_bosses, g_settings.collectibles_map_chests};
        collect_panel(dl, region, c, cx + 420 * u, lo.y + 10 * u, u, a, shown);
    }
}

// ------------------------------------------------------------------ More light beacons (runtime/map_pins.c, #1729)
static const int k_pin_colour[MAP_PIN_COLOURS][3] = {{255, 92, 92}, {90, 170, 255}, {255, 214, 70}, {110, 230, 120}, {225, 120, 255}, {255, 160, 60}};
#ifdef SW_METAL
static bool vk_world_view_proj(double *) { return false; }
#else
extern "C" bool vk_world_view_proj(double vp[16]);  // (runtime/nvn/vulkan/exec.c)
#endif

static bool pins_in_world(void) {
    return g_settings.map_pins == 2 && !framepace_map_ui() && !framepace_menu_ui() && !framepace_quick_ui() &&
           !framepace_title_ui() && !framepace_loading_ui() && !framepace_in_event() && map_pins(NULL) > 0;
}
static bool pins_draw_wanted(void) {
    CollectMapView v;
    return g_settings.map_pins && (pins_in_world() || collectibles_map_view(&v));
}

// A pin on the map: a drop with its point on the place, its colour, a white ring and a dark edge
static void pin_draw(ImDrawList *dl, ImVec2 p, float r, const int c[3]) {
    ImVec2 o(p.x, p.y - r * 2.1f);
    ImU32 dark = IM_COL32(8, 20, 30, 230), col = IM_COL32(c[0], c[1], c[2], 255);
    dl->AddTriangleFilled(ImVec2(o.x - r * 1.05f, o.y + r * .75f), ImVec2(o.x + r * 1.05f, o.y + r * .75f), ImVec2(p.x, p.y + r * .25f), dark);
    dl->AddCircleFilled(o, r * 1.3f, dark, 24);
    dl->AddTriangleFilled(ImVec2(o.x - r * .8f, o.y + r * .62f), ImVec2(o.x + r * .8f, o.y + r * .62f), p, col);
    dl->AddCircleFilled(o, r, col, 24);
    dl->AddCircleFilled(o, r * .42f, IM_COL32(255, 255, 255, 235), 16);
}

static void pins_map(ImDrawList *dl, ImGuiIO &io, const CollectMapView &v) {
    static bool held = true;  // (a button already down as the map opens doesn't place one)
    static uint64_t seen;
    bool down = (input_buttons_now() >> BIND_UP) & 1;
    if (SDL_GetTicks() - seen > 250) held = true;
    seen = SDL_GetTicks();
    float s = fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / (720.f + 2 * output_ui_extra_y())), u = s * .5f;
    float cx = io.DisplaySize.x * .5f, cy = io.DisplaySize.y * .5f, k0 = v.scale[0] * v.zoom, k1 = v.scale[1] * v.zoom;
    int under = map_pins_near(v.cursor[0], v.cursor[1], 14 / k0);
    const bool atlas = map_atlas_open();  // (the interactive map's strip has the button)
    if (down && !held && !atlas) {
        if (under >= 0) map_pins_remove(under);
        else if (fabsf(v.cursor[0]) < 6000 && fabsf(v.cursor[1]) < 5000) map_pins_add(v.cursor[0], v.cursor[1]);
        under = map_pins_near(v.cursor[0], v.cursor[1], 14 / k0);
    }
    held = down;
    const char *hints = tr("Hints");
    float right = g_settings.map_atlas ? map_atlas_prompt_room() : settings_collectibles_map() ? collect_font(hints, g_menu_font)->CalcTextSizeA(38 * u, FLT_MAX, 0, hints).x + 110 * u : 0;
    if (!atlas) collect_prompt(dl, v, cx, cy, s, u, tr(under >= 0 ? "Remove beacon" : "Beacon"), BIND_UP, "\xee\x81\xa0", right);  // (U+E060: D-pad Up)
    dl->PushClipRect(ImVec2(cx - v.half[0] * s, cy - v.half[1] * s), ImVec2(cx + v.half[0] * s, cy + v.half[1] * s), true);
    const MapPin *p;
    for (int i = 0, n = map_pins(&p); i < n; i++)
        pin_draw(dl, ImVec2(cx + collect_map_x(&v, p[i].x) * s, cy - (-p[i].z * k1 + v.translate[1]) * s), (i == under ? 13 : 10) * u,
                 k_pin_colour[p[i].colour]);
    dl->PopClipRect();
}

// The world: a column of light over each place. Its height on the ground isn't known (the map has none), so the column
// goes from below Link's height to far above it and fades out at both ends; it is drawn over what is in front of it.
static void pins_world(ImDrawList *dl, ImGuiIO &io) {
    double vp[16];
    float link[3];
    if (!vk_world_view_proj(vp) || !control_tp_link_pos(link)) return;
    float w = io.DisplaySize.x, h = io.DisplaySize.y;
    auto at = [&](double x, double y, double z, ImVec2 *o) {
        double c[4];
        for (int r = 0; r < 4; r++) c[r] = vp[r * 4] * x + vp[r * 4 + 1] * y + vp[r * 4 + 2] * z + vp[r * 4 + 3];
        if (c[3] < 1) return false;
        *o = ImVec2((float)(c[0] / c[3] * (g_settings.mirrored_world ? -.5 : .5) + .5) * w, (float)(.5 - c[1] / c[3] * .5) * h);
        return true;
    };
    const MapPin *p;
    for (int i = 0, n = map_pins(&p); i < n; i++) {
        float dx = p[i].x - link[0], dz = p[i].z - link[2], d = sqrtf(dx * dx + dz * dz), near = fminf(fmaxf((d - 12) / 20, 0), 1);
        if (near <= 0) continue;
        const float up[4] = {-25, 15, 120 + d * .15f, 260 + d * .45f}, a[4] = {0, .8f, .55f, 0};
        ImVec2 q[4];
        bool ok = true;
        for (int k = 0; k < 4 && ok; k++) ok = at(p[i].x, link[1] + up[k], p[i].z, &q[k]);
        if (!ok || q[1].x < -40 || q[1].x > w + 40) continue;
        const int *c = k_pin_colour[p[i].colour];
        float half = fmaxf(h / 1080 * 2.5f, h / d * .9f);
        for (int pass = 0; pass < 2; pass++) {  // (a wide faint one, then the bright middle)
            float hw = pass ? half * .45f : half * 1.6f, m = near * (pass ? 1 : .35f);
            for (int k = 0; k < 3; k++) {
                ImU32 lo = pass ? collect_col((c[0] + 255) / 2, (c[1] + 255) / 2, (c[2] + 255) / 2, a[k] * m) : collect_col(c[0], c[1], c[2], a[k] * m);
                ImU32 hi = pass ? collect_col((c[0] + 255) / 2, (c[1] + 255) / 2, (c[2] + 255) / 2, a[k + 1] * m) : collect_col(c[0], c[1], c[2], a[k + 1] * m);
                dl->AddRectFilledMultiColor(ImVec2(q[k + 1].x - hw, q[k + 1].y), ImVec2(q[k + 1].x + hw, q[k].y), hi, hi, lo, lo);
            }
        }
    }
}

static void pins_draw(ImGuiIO &io) {
    CollectMapView v;
    if (!g_settings.map_pins) return;
    if (collectibles_map_view(&v)) pins_map(ImGui::GetBackgroundDrawList(), io, v);
    else if (pins_in_world()) pins_world(ImGui::GetBackgroundDrawList(), io);
}

// ------------------------------------------------------------------ photo mode (hle/freecam.c, hle/photo.c)
// While the free camera is on: a strip at the bottom with its keys (or the controller's). A picture saved: a notice
// with a thumbnail in the bottom-right corner for a few seconds. Neither is in the picture (that is the game image).
extern "C" bool freecam_active(void);
extern "C" bool freecam_path_playing(void);
extern "C" bool freecam_path_loop(void);
extern "C" int freecam_keyframe_count(void);
extern "C" float freecam_path_duration(void);
extern "C" int photo_saved_seq(const char **path);
static void photo_overlay_draw(ImGuiIO &io, float scale) {
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    if (freecam_active() && !freecam_path_playing()) {
        const char *keys = input_last_device() == DEVICE_PAD
            ? tr("Both stick clicks: exit   Left stick: move   ZR / ZL: up, down   D-pad up: filter   D-pad left / right: hour   D-pad down: picture")
            : tr("Home: exit   W A S D: move   E / Q: up, down   Shift / Ctrl: faster, slower   F8: filter   [ ]: hour   F7: picture");
        int nkf = freecam_keyframe_count();
        char path_line[256];
        if (input_last_device() == DEVICE_PAD)
            snprintf(path_line, sizeof path_line, tr("Y: add keyframe (%d)   X: play path (%.1fs)   B: remove keyframe"), nkf, freecam_path_duration());
        else
            snprintf(path_line, sizeof path_line, tr("K: keyframe (%d)   Backspace: undo   C: clear   P: play (%.1fs)   O: loop (%s)   -/+: speed"),
                     nkf, freecam_path_duration(), tr(freecam_path_loop() ? "On" : "Off"));
        float fs = ImGui::GetFontSize() * 0.8f;
        ImVec2 ts1 = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, keys);
        ImVec2 ts2 = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, path_line);
        float w = ts1.x > ts2.x ? ts1.x : ts2.x, h = ts1.y + ts2.y + 4 * scale;
        float pad = 10 * scale, y = io.DisplaySize.y - h - 3 * pad;
        ImVec2 a((io.DisplaySize.x - w) * 0.5f - pad, y - pad), b((io.DisplaySize.x + w) * 0.5f + pad, y + h + pad);
        dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 150), 6 * scale);
        dl->AddText(ImGui::GetFont(), fs, ImVec2((io.DisplaySize.x - ts1.x) * 0.5f, y), IM_COL32(240, 240, 230, 255), keys);
        dl->AddText(ImGui::GetFont(), fs, ImVec2((io.DisplaySize.x - ts2.x) * 0.5f, y + ts1.y + 4 * scale), IM_COL32(210, 210, 200, 255), path_line);
    }
    static int seen = -1;
    static uint64_t tex;
    static int tw, th;
    static double shown_at;
    const char *path;
    int seq = photo_saved_seq(&path);
    if (seen < 0) seen = seq;
    double now = SDL_GetTicks() / 1000.0;
    if (seq != seen) {
        seen = seq;
        shown_at = now;
#ifndef SW_METAL
        if (tex) vk_imgui_texture_free(tex), tex = 0;
        int w, h;
        unsigned char *px = rt_image_rgba(path, &w, &h);
        if (px && w > 0 && h > 0) {  // (a thumbnail 240 wide, nearest pixel: it only has to be recognisable)
            tw = 240, th = (int)((int64_t)h * tw / w);
            if (th < 1) th = 1;
            std::vector<unsigned char> small((size_t)tw * th * 4);
            for (int y = 0; y < th; y++)
                for (int x = 0; x < tw; x++)
                    memcpy(&small[((size_t)y * tw + x) * 4], px + (((size_t)y * h / th) * w + (size_t)x * w / tw) * 4, 4);
            for (size_t i = 3; i < small.size(); i += 4) small[i] = 255;
            tex = vk_imgui_texture_rgba(small.data(), tw, th);
        }
        if (px) rt_image_free(px);
#endif
    }
    if (!shown_at) return;
    double age = now - shown_at;
    if (age > 3.0) {
#ifndef SW_METAL
        if (tex) vk_imgui_texture_free(tex), tex = 0;
#endif
        shown_at = 0;
        return;
    }
    int alpha = age < 2.5 ? 255 : (int)(255 * (3.0 - age) / 0.5);
    const char *msg = tr("Picture saved");
    float pad = 10 * scale, iw = tex ? 240 * scale : 0, ih = tex ? th * scale * 240 / tw : 0;
    ImVec2 ts = ImGui::CalcTextSize(msg);
    float w = fmaxf(iw, ts.x) + 2 * pad, h = ih + ts.y + 3 * pad;
    ImVec2 a(io.DisplaySize.x - w - 20 * scale, io.DisplaySize.y - h - 20 * scale), b(a.x + w, a.y + h);
    dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, alpha * 170 / 255), 6 * scale);
    if (tex) dl->AddImage((ImTextureID)tex, ImVec2(a.x + pad, a.y + pad), ImVec2(a.x + pad + iw, a.y + pad + ih),
                          ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, alpha));
    dl->AddText(ImVec2(a.x + pad, a.y + ih + 2 * pad), IM_COL32(240, 240, 230, alpha), msg);
}

static void perf_overlay_draw(ImGuiIO &io, float scale) {
    PerfStats s;
    perfmon_snapshot(&s);
    // top right: BOTW keeps its hearts and stamina top left, its map and gauges bottom right
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    // Its own compact look, Alpha 6's: the menus' SWMM+ style (ui_theme.h) spreads the table's columns (CellPadding 8)
    // and dims its grey lines too far to read over the game, which made F10's full mode twice as wide and half legible
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * scale, 24 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(14 * scale, 12 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(4 * scale, 2 * scale));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.06f, 0.09f, 0.08f, 0.94f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.62f, 0.64f, 0.58f, 1));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.13f, 0.19f, 0.16f, 1));
    ImGui::PushStyleColor(ImGuiCol_PlotLines, ImVec4(0.61f, 0.61f, 0.61f, 1));
    struct StylePop { ~StylePop() { ImGui::PopStyleColor(4); ImGui::PopStyleVar(4); } } style_pop;  // (after End, on every path)
    ImGui::Begin("##perf", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(0.72f);
    const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1), cpu_c(0.18f, 0.59f, 0.80f, 1), ram_c(0.80f, 0.45f, 0.70f, 1),
                 fps_c(0.95f, 0.95f, 0.95f, 1);
    if (g_settings.perf_overlay == PERF_FPS) {
        // (frame generation: the presented frames, generated ones included)
        ImGui::TextColored(fps_c, "%.0f FPS  %.1f ms", s.fps + s.fps_generated, s.frame_ms_avg);
        ImGui::End();
        return;
    }
    if (ImGui::BeginTable("##perft", 4, ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableNextColumn(); ImGui::TextColored(gpu_c, "GPU");
        perf_cell("%.0f%%", s.gpu_pct); perf_cell("%.0f C", s.gpu_temp_c); perf_cell("%.0f W", s.gpu_power_w);
        ImGui::TableNextColumn(); ImGui::TextColored(gpu_c, "VRAM");
        perf_cell("%.2f GB", s.vram_used_mb < 0 ? -1 : s.vram_used_mb / 1024); perf_cell("/ %.1f GB", s.vram_total_mb < 0 ? -1 : s.vram_total_mb / 1024);
        perf_cell("%.0f MHz", s.gpu_clock_mhz);
        ImGui::TableNextColumn(); ImGui::TextColored(cpu_c, "CPU");
        perf_cell("%.0f%%", s.cpu_total_pct); perf_cell("%.0f C", s.cpu_temp_c); perf_cell(tr("game %.0f%%"), s.cpu_game_pct);
        ImGui::TableNextColumn(); ImGui::TextColored(ram_c, "RAM");
        perf_cell("%.1f GB", s.ram_used_mb / 1024); perf_cell("/ %.1f GB", s.ram_total_mb / 1024); perf_cell(tr("game %.1f GB"), s.ram_game_mb / 1024);
        ImGui::TableNextColumn(); ImGui::TextColored(fps_c, "FPS");
        perf_cell("%.0f", s.fps + s.fps_generated);
        perf_cell("%.1f ms", s.frame_ms_avg); perf_cell(tr("max %.1f ms"), s.frame_ms_max);
        ImGui::EndTable();
    }
    float top = s.frame_ms_max > 50 ? s.frame_ms_max : 50;
    ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, NULL, 0, top, ImVec2(330 * scale, 48 * scale));
    ImGui::TextDisabled("%s", s.gpu_name[0] ? s.gpu_name : tr("GPU: no NVML / sysfs data"));
    ImGui::TextDisabled("%s", s.cpu_name);
    // the graphics settings in effect: what the game falls back to (FSR 3 not built in, a mode that isn't offered), not
    // what the menu says
    int up = upscaler_available(g_settings.upscaler) ? g_settings.upscaler : UPSCALE_OFF;
    std::string line = std::string(tr("Upscaler")) + ": ";
    switch (up) {
        case UPSCALE_METALFX: line += tr("MetalFX"); break;
        case UPSCALE_FSR1: line += tr("FSR 1"); break;
        case UPSCALE_FSR3: line += tr("FSR 3"); break;
        case UPSCALE_FSR4: line += tr("FSR 4"); break;
        case UPSCALE_DLSS: line += tr("DLSS"); break;
        case UPSCALE_XESS: line += tr("XeSS"); break;
        default: line += tr("Off");
    }
    int q = upscale_quality_now();
    if (up != UPSCALE_OFF && upscale_factor() > 1.0) {
        char f[16];
        snprintf(f, sizeof f, "%.1f", upscale_factor());
        line += std::string(" ") + (q >= 0 && q < UPQ_COUNT ? std::string(tr(k_upscale_modes[q])) + " " : "") + f + "x";
    } else if (q == UPQ_DYNAMIC) {
        line += std::string(" ") + tr("Dynamic");
    } else if (up == UPSCALE_DLSS && upscale_mode_is_dlaa(q)) {
        line += std::string(" ") + tr("DLAA");
    }
    // (FSR 3 / 4 and DLSS anti-alias the scene themselves: the setting does nothing then)
    int aa = rt_antialias();
    line += std::string(" | ") + tr("Anti-aliasing") + ": " + (rt_temporal_upscaler() ? tr(rt_temporal_upscaler_name()) : aa == AA_TAA ? tr("TAA") : aa == AA_SMAA ? tr("SMAA") : g_settings.game_fxaa ? "FXAA" : tr("Off"));
    ImGui::TextDisabled("%s", line.c_str());
    line.clear();
#ifndef SW_METAL
    {   // the scene's size and the final image's (the HUD and menus render at that one)
        float rx, ry, ox, oy;
        renderer_get_scene_scale(&rx, &ry);
        renderer_get_scale(&ox, &oy);
        if (rx > 0 && ox > 0) {
            char r[48];
            snprintf(r, sizeof r, "%.0f x %.0f -> %.0f x %.0f", 1600.0 * rx, 900.0 * ry, 1920.0 * ox, 1080.0 * oy);
            line = r;
        }
    }
#endif
    // (frame generation: one measured switch for both the line and the dynamic row below - the last second's
    // generated frames, the same signal the dynamic governor uses, so what the overlay says it is measuring is
    // what the governor is really measuring. A per-present flag would flicker frame to frame instead.)
    bool fg_on = s.fps_generated > 0;
    if (fg_on) line += std::string(line.empty() ? "" : " | ") + tr("Frame generation on");
    if (!line.empty()) ImGui::TextDisabled("%s", line.c_str());
    // The upscaler's Dynamic mode (the dynamic resolution): what it is holding, at what factor, how it is measuring.
    // All the numbers the player needs to see why the picture is at the size it is, in one place.
    if (dynamic_res_active()) {
        char dyn[160];
        double target = dynamic_res_target();
        snprintf(dyn, sizeof dyn, tr("Dynamic: %s %.2fx, target %.0f fps, %s"), tr("upscaler"), dynamic_factor(),
                 target, fg_on ? tr("presented rate") : tr("real rate"));
        ImGui::TextDisabled("%s", dyn);
    }
    // The frame generation verdict is the same in any upscaler mode: in the Dynamic mode frame generation was switched
    // off; in another, it is only a hint in the settings and here. Either way the player sees why the presented rate
    // is what it is.
    if (dynamic_fg_disabled())
        ImGui::TextDisabled("%s", tr("Frame generation off: no net gain"));
    else if (dynamic_fg_no_gain())
        ImGui::TextDisabled("%s", tr("Frame generation: no net gain"));
    // Link's coordinates; no line at all while there is no Link or the game is in a scene (title, loading, movie, event).
    // Axis letters are not translated.
    float pos[3];
    if (perfmon_position(pos)) ImGui::Text("X %.1f  Y %.1f  Z %.1f", pos[0], pos[1], pos[2]);
    ImGui::End();
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s", tr("Enter your name"));
    ImGui::PopFont();
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        if ((int)strlen(g_kbd_text) > g_kbd_max) g_kbd_text[g_kbd_max] = 0;
        ImGui::TextDisabled(tr("Enter  confirm      Esc  cancel      (%d / %d)"), (int)strlen(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Window size's list, dropped down under the row's button on the game's Options screen (Video), drawn like the game's
// own pop-up lists: the menu is 16:9 in the middle of the window (output_scale.c), the button where its layout has it
static void size_list_draw(ImGuiIO &io, float scale) {
    static bool was_open;
    static int frames;
    bool appearing = !was_open;
    was_open = true;
    frames = appearing ? 0 : frames + 1;
    float gw = io.DisplaySize.x, gh = gw * 9 / 16;
    if (gh > io.DisplaySize.y) gh = io.DisplaySize.y, gw = gh * 16 / 9;
    float ox = (io.DisplaySize.x - gw) * 0.5f, oy = (io.DisplaySize.y - gh) * 0.5f;
    float x0 = ox + gw * 0.496f, x1 = ox + gw * 0.708f, y0 = oy + gh * 0.318f, bottom = oy + gh * 0.87f;
    float row_h = gh * 0.046f;
    WinSize list[WINSIZE_MAX];
    static char names[WINSIZE_MAX][64];
    int n = winsize_list(list, g_settings.fullscreen), cur = 0;
    WinSize e = winsize_effective(g_settings.fullscreen);
    for (int i = 0; i < n; i++) {
        winsize_name(list[i], tr("native"), names[i], sizeof names[i]);
        if (list[i].w == e.w && list[i].h == e.h) cur = i;
    }
    ImGui::SetNextWindowPos(ImVec2(x0, y0), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(x1 - x0, 0), ImVec2(x1 - x0, bottom - y0));
    if (appearing) ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4 * scale, 4 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 2 * scale));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.04f, 0.04f, 0.04f, 0.94f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.62f, 0.62f, 0.58f, 0.9f));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(1, 1, 1, 0.10f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(1, 1, 1, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(1, 1, 1, 0.30f));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0.95f, 0.93f, 0.85f, 1));
    ImGui::Begin("##sizes", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                      ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_menu_font);
    int picked = -1;
    for (int i = 0; i < n; i++) {
        ImGui::PushID(i);
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = ImGui::GetContentRegionAvail().x;
        if (ImGui::Selectable("##size", i == cur, 0, ImVec2(w, row_h))) picked = i;
        if (appearing && i == cur) {
            ImGui::SetItemDefaultFocus();
            ImGui::SetScrollHereY(0.5f);
            ImGui::SetNavCursorVisible(g_last_pad.load());
        }
        bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
        ImVec2 ts = ImGui::CalcTextSize(names[i]);
        ImU32 col = i == cur ? UI_ACCENT_LIGHT : hot ? IM_COL32(255, 255, 255, 255) : IM_COL32(215, 213, 205, 255);
        ImGui::GetWindowDrawList()->AddText(ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (row_h - ts.y) * 0.5f), col, names[i]);
        ImGui::PopID();
    }
    // (test) SAVAGEWIND_SIZE_PICK=<n>: picks size n three seconds after the list is up
    if (const char *t = getenv("SAVAGEWIND_SIZE_PICK"); t && frames == 180) picked = atoi(t) < n ? atoi(t) : cur;
    bool cancel = !appearing && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                 ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                 (ImGui::IsMouseClicked(0) && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)));
    // (a press on a size makes it the active item: without that flag the list counted it as a click outside)
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(4);
    if (picked >= 0 && picked != cur) {
        g_settings.window_w = list[picked].w, g_settings.window_h = list[picked].h;
        settings_save();
        g_want_window_apply.store(true);
        game_options_size_picked();
    }
    if (picked >= 0 || cancel) {
        g_sizes_hold = SDL_GetTicks() + 300;  // (the A / B that closed it, still down, stays out of the game)
        if (ImGui::IsMouseDown(0)) g_sizes_eat_up = true;  // (and the mouse button's release: the pointer would click the row)
        g_sizes = false;
        was_open = false;
    }
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) SAVAGEWIND_KBD_AUTO=<text>: answer at once
    if (getenv("SAVAGEWIND_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("SAVAGEWIND_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// The settings pages, with a sidebar (SWMM+'s layout, ui_theme.h): the in-game menu's, and the start screen's own
// pages draw them one at a time (menu_page_draw, launcher.mm). (ids 5-7 were Link's Awakening tabs; the ids stay: test
// hooks - SAVAGEWIND_MENU_TAB, SAVAGEWIND_LAUNCHER_SHOT=<frame>:settings:<id>)
static const char *page_name(int id) {
    switch (id) {
    case 0: return "Video";
    case 1: return "Audio";
    case 2: return "Language";
    case 3: return "Saves";
    case SAVE_HISTORY_PAGE: return "Save History";
    case 4: return "amiibo";
    case 14: return "Gameplay";
    case 8: return "Controls";
    case 9: return "Quit";
    case 10: return "Cheats";
    case 11: return "Teleport";
    case 12: return "Mods";
    case 13: return "Achievements";
    case 15: return "Benchmark";
    case 17: return "Search";
    }
    return "";
}

// The settings group (Controls, Video, Audio, Language, amiibo): both sidebars show it under SETTINGS
int menu_settings_pages(UiNavPage *out, int max) {
    const UiNavPage pages[] = {{17, "Search", ICON_SEARCH, 1, true}, {14, "Gameplay", ICON_GEAR, 1, true}, {8, "Controls", ICON_GAMEPAD, 1, true},
                               {0, "Video", ICON_DESKTOP, 1, true},
                               {1, "Audio", ICON_VOLUME, 1, true}, {2, "Language", ICON_GLOBE, 1, true},
                               {4, "amiibo", ICON_STAR, 1, true}};
    int n = 0;
    for (const UiNavPage &p : pages)
        if (n < max) out[n++] = p;
    return n;
}

// The in-game menu's pages: Mods (and the developer pages), the settings, Quit at the bottom
static int game_pages(UiNavPage *out) {
    int n = 0;
    out[n++] = {12, "Mods", ICON_PUZZLE, 0, true};
    if (fs_history_play_available()) out[n++] = {SAVE_HISTORY_PAGE, "Save History", ICON_FOLDER, 0, true};
    out[n++] = {13, "Achievements", ICON_TROPHY, 0, true};  // (runtime/ui/achievements_ui.mm)
    out[n++] = {15, "Benchmark", ICON_SLIDERS, 0, true};    // (runtime/ui/benchmark_ui.mm)
    // (Cheats, Teleport: only when started with -dev or SAVAGEWIND_DEV=1: cheats are developer mode, as the
    // console's give, tp and time)
    if (control_enabled()) out[n++] = {10, "Cheats", ICON_MAGIC, 0, true}, out[n++] = {11, "Teleport", ICON_LOCATION, 0, true};
    n += menu_settings_pages(out + n, 8);
    out[n++] = {9, "Quit", ICON_EXIT, 2, true};
    return n;
}

static UiFonts menu_ui_fonts(void) {
    UiFonts f;
    f.body = g_menu_font, f.semibold = g_menu_font_semi ? g_menu_font_semi : g_menu_font, f.bold = g_menu_font_big;
    return f;
}

// Search: every settings page's rows by name or description (discussion #1719). The pages themselves give the list: they
// run once with their rows collected instead of drawn, so it never lags behind them. A result opens its page on that row.
static constexpr int SEARCH_PAGE = 17;
static const int k_search_pages[] = {14, 8, 0, 1, 2, 4, 10};
static int g_page_goto = -999;  // the page a result asked for (shell_body and launcher.mm take it)
int menu_page_goto_take(void) {
    int p = g_page_goto;
    g_page_goto = -999;
    return p;
}
static void page_body(int id, float scale, bool in_game);

// For comparing: capitals, and the accents of Latin letters off ("camara" finds "Cámara")
static std::string search_fold(const char *s) {
    static const char *const plain[] = {"A", "A", "A", "A", "A", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I",  // (i18n-skip)
                                        "D", "N", "O", "O", "O", "O", "O", NULL, "O", "U", "U", "U", "U", "Y"};
    std::string up = tr_upper(s), out;
    for (size_t i = 0; i < up.size(); i++) {
        unsigned char c = (unsigned char)up[i], d = i + 1 < up.size() ? (unsigned char)up[i + 1] : 0;
        if (c == 0xC3 && d >= 0x80 && d <= 0x9D && plain[d - 0x80]) out += plain[d - 0x80], i++;
        else if (c == 0xC4 && d == 0xB0) out += 'I', i++;  // (Turkish İ)
        else out += (char)c;
    }
    return out;
}

// The first letters of a folded name of three words or more ("FOV": Field of view), else ""
static std::string search_initials(const std::string &s) {
    std::string out;
    int words = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == ' ' || (i && s[i - 1] != ' ')) continue;
        words++, out += s[i];
        while (i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) out += s[++i];  // (the rest of the letter)
    }
    return words >= 3 ? out : "";
}

static void tab_search(bool in_game) {
    struct Entry { OptFound f; std::string name, all, initials[2]; };
    static std::vector<Entry> list;
    static char text[64];
    static int last_frame = -10, last_lang = -1;
    const float scale = ImGui::GetFontSize() / 34;
    int frame = ImGui::GetFrameCount(), lang = g_settings.text_language;
    if (frame != last_frame + 1 || lang != last_lang) {  // (just opened: the rows there are can have changed)
        last_lang = lang;
        std::vector<OptFound> found;
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0);
        ImGui::BeginChild("##collect", ImVec2(1, 1), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar);
        for (int id : k_search_pages) {
            if (id == 10 && !(in_game && control_enabled())) continue;  // (Cheats: as the sidebar, game_pages)
            size_t first = found.size();
            opt_collect(&found);
            page_body(id, scale, in_game);
            opt_collect(NULL);
            for (size_t i = first; i < found.size(); i++) found[i].page = id;
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        list.clear();
        for (OptFound &f : found) {
            Entry e;
            std::string shown = search_fold(tr(f.label.c_str())), english = search_fold(f.label.c_str());
            e.initials[0] = search_initials(shown), e.initials[1] = search_initials(english);
            e.name = shown + "\n" + english;
            e.all = e.name + "\n" + search_fold(tr(f.section.c_str())) + "\n" + search_fold(tr(page_name(f.page))) + "\n" +
                    search_fold(tr(f.desc.c_str()));
            e.f = std::move(f);
            list.push_back(std::move(e));
        }
    }
    last_frame = frame;
    opt_begin("##search", scale);
    opt_text("Search", text, sizeof text, "Type here", "Finds an option of any page by its name or description.");
    std::vector<std::string> words;
    std::string q = search_fold(text);
    for (size_t i = 0; i < q.size();) {
        size_t e = q.find(' ', i);
        if (e == std::string::npos) e = q.size();
        if (e > i) words.push_back(q.substr(i, e - i));
        i = e + 1;
    }
    auto has = [&](const Entry &e, const std::string &s) {
        for (const std::string &w : words)
            if (s.find(w) == std::string::npos && w != e.initials[0] && w != e.initials[1]) return false;
        return true;
    };
    int shown = 0;
    for (int pass = 0; pass < 2 && !words.empty(); pass++)  // (by name first, then by the rest)
        for (size_t i = 0; i < list.size(); i++) {
            const Entry &e = list[i];
            bool name = has(e, e.name);
            if (pass == 0 ? !name : name || !has(e, e.all)) continue;
            ImGui::PushID((int)i);
            if (opt_action(e.f.label.c_str(), tr(page_name(e.f.page)), e.f.desc.c_str(), false)) {
                g_page_goto = e.f.page;
                opt_goto(e.f.label.c_str(), e.f.section.c_str());
            }
            ImGui::PopID();
            shown++;
        }
    if (words.empty()) hint("Type part of an option's name, for example \"camera\". Choosing a result opens its page.");
    else if (!shown) hint("No option matches.");
    opt_end();
}

// One page's content, into the current window (in_game: the game is running)
static void page_body(int id, float scale, bool in_game) {
    g_page_in_game = in_game;
    switch (id) {
    case 0: tab_display(); break;
    case 1: tab_audio(); break;
    case 2: tab_language(in_game); break;
    case 3: saves_tab_draw(); break;
    case SAVE_HISTORY_PAGE:
        if (saves_history_play_draw()) set_open(false);
        break;
    case 4: tab_amiibo(); break;
    case 14: tab_gameplay(); break;
    case 8: tab_about(); break;
    case 9: tab_quit(scale, in_game); break;
    case 10: tab_cheats(); break;
    case 11: tab_teleport(); break;
    case SEARCH_PAGE: tab_search(in_game); break;
    case 13: ach_ui_tab(); break;
    case 15: {
        bool close = false;
        bench_ui_tab(&close);
        if (close) set_open(false);
        break;
    }
    case 12: {
        bool want_restart = false;
        mods_tab_draw(in_game, &want_restart);
        if (want_restart) {
            settings_save();
            rt_request_reboot(1);
            set_open(false);
        }
        break;
    }
    }
}

// The page into the current window: its title, then its content in a child window that scrolls. enter: the
// controller's cursor goes into it (A on its sidebar item, or the page just opened on it).
static void page_frame(int id, float scale, bool in_game, bool enter, void (*before)(int id, float scale) = NULL) {
    float u = scale * 2;
    UiFonts f = menu_ui_fonts();
    ui_page_title(tr(page_name(id)), NULL, u, f);
    if (before) before(id, scale);  // (the start screen's own part of a page: Mods' SWMM+ card)
    ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    if (enter) {
        if (id == 8 || id == 13) {  // (pages without option rows: their first item; the others: opt_focus_first)
            opt_focus_first(false);
            ImGui::SetKeyboardFocusHere();
            ImGui::SetNavCursorVisible(true);
        } else if (g_settings.menu_remember_pos) opt_restore_focus(true), opt_focus_first(true);
        else opt_focus_first(true);
    }
    page_body(id, scale, in_game);
    if (id != SEARCH_PAGE) opt_goto_tick();
    static const char *row_test = getenv("SAVAGEWIND_MENU_ROW");  // test hook: "<section>|<row>", in English: goes to it
    if (const char *bar = row_test ? strchr(row_test, '|') : nullptr) {
        opt_goto(bar + 1, std::string(row_test, bar).c_str());
        row_test = nullptr;
    }
    static const char *scroll_test = getenv("SAVAGEWIND_MENU_SCROLL");  // test hook: page scroll, 0..1
    if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
    ImGui::EndChild();
    opt_focus_first(false);  // (a page without option rows: nothing took it)
}

// The start screen draws a settings page (launcher.mm: its sidebar is its own): in its fonts
void menu_page_draw(int id, float scale, ImFont *font, ImFont *font_big, ImFont *font_semi, bool enter,
                    bool game_running, void (*before)(int id, float scale)) {
    ImFont *f0 = g_font, *f1 = g_font_big, *m0 = g_menu_font, *m1 = g_menu_font_big, *m2 = g_menu_font_semi;
    g_font = g_menu_font = font, g_font_big = g_menu_font_big = font_big, g_menu_font_semi = font_semi;
    g_tab = id;
    g_page_game_running = game_running;
    page_frame(id, scale, false, enter, before);
    g_page_game_running = false;
    g_font = f0, g_font_big = f1, g_menu_font = m0, g_menu_font_big = m1, g_menu_font_semi = m2;
}

// The in-game menu's body: the sidebar and the page. L / R (Q / E) go to the page before / after; A on a sidebar item
// (or Right) goes into its page, B in a page back to the sidebar (true: that B was used here - it doesn't close the
// menu).
static bool shell_body(float scale, bool in_game) {
    float u = scale * 2;
    UiNavPage pages[16];
    int n = game_pages(pages);
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool requested = g_tab_request != -2;
    if (requested) g_tab = g_tab_request, g_tab_request = -2;
    bool valid = false;
    for (int i = 0; i < n; i++) valid |= pages[i].id == g_tab && pages[i].on;
    if (!valid) g_tab = 8;  // (Controls, the first settings page)
    bool any_popup = ui_popup_busy(), typing = ui_text_busy();
    static bool side_focus;  // (from the frame before)
    int focus_page = -999;
    bool enter = false;
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            g_tab = ui_sidebar_step(pages, n, g_tab, step);
            if (side_focus) focus_page = g_tab;  // (the cursor goes along on the sidebar; in a page, the new page's)
            else enter = true;
        }
    }
    if (g_focus_tab != -99) {  // (the menu just opened: menu_tabs_focus)
        if (g_focus_tab == -1 && !requested) g_tab = 8;  // (the first time: Controls, unless a page was asked for)
        if (g_focus_tab == -1) g_focus_tab = -100;
        focus_page = g_tab;
        if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
    }
    if (g_restore_on_open) g_restore_on_open = false, enter = true;  // (Options: remember the position)
    static int focus_side_req = -999;
    if (focus_side_req != -999) focus_page = focus_side_req, focus_side_req = -999;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    int before = g_tab;
    bool activated = false;
    g_tab = ui_sidebar(pages, n, g_tab, u, ImVec2(176 * u, avail.y), &side_focus, focus_page, &activated);
    if (activated && ImGui::GetCurrentContext()->NavCursorVisible) enter = true;
    (void)before;
    g_had_page_focus = !side_focus;
    ImGui::SameLine(0, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24 * u, 18 * u));
    ImGui::BeginChild("##content", ImVec2(0, avail.y), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
    ImGui::PopStyleVar();
    page_frame(g_tab, scale, in_game, enter);
    if (int p = menu_page_goto_take(); p != -999) g_tab = p;
    bool page_focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
    ImGui::EndChild();
    // B / Esc in a page with the controller's cursor: back to its sidebar item
    if (!any_popup && !typing && page_focus && !side_focus && ImGui::GetCurrentContext()->NavCursorVisible &&
        (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
        focus_side_req = g_tab;
        return true;
    }
    return false;
}

// Logging build (SAVAGEWIND_ACTLOG=1): the actions the game says are pressed / held, live, so a play session can be read off
// the screen as well as the log ("[act] poll N: game says ..."). A big flash of the latest in the top middle, the list left.
static void act_overlay_draw(ImGuiIO &io, float scale) {
    ActLogRow rows[12];
    int n = act_log_rows(rows, 12);
    uint32_t now = SDL_GetTicks();
    const ImGuiWindowFlags fl = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                                ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
    ImGui::SetNextWindowPos(ImVec2(16 * scale, 170 * scale), 0, ImVec2(0, 0));
    ImGui::SetNextWindowBgAlpha(0.7f);
    ImGui::Begin("##actlog", NULL, fl);
    ImGui::SetWindowFontScale(0.72f);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "Actions the game asks for (also in the log)");
    if (!n) ImGui::TextDisabled("press something");
    for (int i = 0; i < n; i++) {
        const ActLogRow &r = rows[i];
        float age = (float)(now - r.last_ms) / 1000.f;
        ImVec4 c = r.holding || age < 1.5f ? ImVec4(1, 0.9f, 0.35f, 1) : age < 8 ? ImVec4(0.92f, 0.92f, 0.92f, 1) : ImVec4(0.6f, 0.6f, 0.6f, 1);
        const char *nm = act_name(r.id);
        ImGui::TextColored(c, "%2d  %s   pressed x%u   held x%u%s", r.id, nm ? nm : "?", r.pressed, r.held,
                           r.holding ? "   [HELD]" : "");
    }
    ImGui::End();
    // the latest, big, fading over 1.5 s; one line per action pressed in that time
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 60 * scale), 0, ImVec2(0.5f, 0));
    ImGui::SetNextWindowBgAlpha(0);
    ImGui::Begin("##actbig", NULL, fl | ImGuiWindowFlags_NoBackground);
    ImGui::PushFont(g_font_big);
    ImGui::SetWindowFontScale(1.5f);
    int shown = 0;
    for (int i = 0; i < n && shown < 4; i++) {
        float age = (float)(now - rows[i].last_ms) / 1000.f;
        if (age >= 1.5f && !rows[i].holding) continue;
        float a = rows[i].holding ? 1.f : 1.f - age / 1.5f;
        const char *nm = act_name(rows[i].id);
        ImGui::TextColored(ImVec4(1, 0.9f, 0.35f, a), "%d%s%s%s", rows[i].id, nm ? " " : "", nm ? nm : "", rows[i].holding ? "  (held)" : "");
        shown++;
    }
    ImGui::PopFont();
    ImGui::End();
}

#ifndef SW_METAL
extern "C" void rec_drain(void);  // (runtime/nvn/vulkan/record.c)
#endif

// Native-style selector prompt. Draw-only: input still belongs to the game.
static void quick_inventory_hint_draw(const ImGuiIO &io) {
    int kind = glyphs_icons();  // (the game's prompts' icons: a chosen controller's stay with the keyboard in use, #1770)
    bool keyboard = kind == ICONS_KEYBOARD;
    int family = kind == ICONS_XBOX ? 1 : kind == ICONS_PLAYSTATION ? 2 : kind == ICONS_STEAMDECK ? 3 : 0;
    float canvas = fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / 720.f);
    float scale = canvas / 1.5f, fs = 32 * scale, radius = 15 * scale, gap = 10 * scale;
    int drop = quick_drop_hint_state();
    float y = quick_inventory_layout(io.DisplaySize.x, io.DisplaySize.y, drop >= 6).controls_y;
    bool footer = !drop && !quick_inventory_sort_hint() && inventory_durability_prompt();
    if (footer) {
        canvas = fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / (720.f + 2 * output_ui_extra_y()));
        scale = canvas * .64f;
        fs = 32 * scale;
        radius = 19 * scale;
        gap = 12 * scale;
        y = io.DisplaySize.y * .5f + (317 + output_pause_extra_y()) * canvas;
    }
    struct Prompt { const char *label, *icon; int binding; bool enabled; } prompts[4];
    int count = 0;
    if (drop >= 4) prompts[count++] = {tr("Replace"), "\xee\x81\x80", BIND_A, drop == 5 || drop == 7};
    if (drop == 1 || drop == 2) prompts[count++] = {tr("Drop"), "\xee\x81\x82", BIND_X, drop == 2};  // (#1458)
    if (quick_inventory_sort_hint()) prompts[count++] = {tr("Sort"), "\xee\x81\x83", BIND_Y, true};
    int host = keyboard ? g_bind_key[BIND_DURABILITY] : g_bind_pad[BIND_DURABILITY];
    if (keyboard ? !host : host < 0) host = keyboard ? g_bind_key2[BIND_DURABILITY] : g_bind_pad2[BIND_DURABILITY];
    if ((footer || drop >= 4) && (keyboard ? host != 0 : host >= 0))
        prompts[count++] = {tr("Durability"), nullptr, BIND_DURABILITY, true};
    if (drop) prompts[count++] = {tr("Back"), "\xee\x81\x81", BIND_B, true};
    if (!count) return;
    ImFont *fonts[4];
    ImVec2 text[4], key[4];
    const char *buttons[4];
    float badges[4], width = 0;
    for (int i = 0; i < count; i++) {
        fonts[i] = g_hint_font ? g_hint_font : g_menu_font;
        for (const char *p = prompts[i].label; *p;) {
            unsigned code; int n = ImTextCharFromUtf8(&code, p, nullptr);
            if (!n) break;
            p += n;
            if (!fonts[i]->FindGlyphNoFallback((ImWchar)code)) { fonts[i] = g_menu_font; break; }
        }
        int binding = prompts[i].binding;
        buttons[i] = keyboard ? tr(bind_key_label(g_bind_key[binding])) : tr(bind_pad_label(g_bind_pad[binding], family));
        if (binding == BIND_DURABILITY) {
            if (keyboard) buttons[i] = tr(bind_key_label(host));
            else if (host == SDL_GAMEPAD_BUTTON_LEFT_STICK) buttons[i] = family == 2 ? "L3" : "LS";  // i18n-skip: controller legend
            else if (host == SDL_GAMEPAD_BUTTON_RIGHT_STICK) buttons[i] = family == 2 ? "R3" : "RS";  // i18n-skip: controller legend
            else buttons[i] = tr(bind_pad_label(host, family));
        }
        text[i] = fonts[i]->CalcTextSizeA(fs, FLT_MAX, 0, prompts[i].label);
        key[i] = g_font->CalcTextSizeA(fs * (footer ? .8f : .65f), FLT_MAX, 0, buttons[i]);
        badges[i] = g_hint_buttons && prompts[i].icon ? 44 * scale : fmaxf(radius * 2, key[i].x + 14 * scale);
        width += text[i].x + gap + badges[i];
    }
    width += (count - 1) * 60 * scale;
    if (footer && width > 135 * canvas) {
        float fit = 135 * canvas / width;
        scale *= fit; fs *= fit; radius *= fit; gap *= fit;
        text[0].x *= fit; key[0].x *= fit; key[0].y *= fit; badges[0] *= fit; width *= fit;
    }
    float x = footer ? io.DisplaySize.x * .5f + 445 * canvas - width : (io.DisplaySize.x - width) * .5f;
    ImDrawList *draw = ImGui::GetForegroundDrawList();
    for (int i = 0; i < count; i++) {
        ImFont *font = fonts[i];
        int alpha = prompts[i].enabled ? 255 : 110;
        auto label = [&](ImVec2 pos, ImU32 color) {
            int start = draw->VtxBuffer.Size;
            draw->AddText(font, fs, pos, color, prompts[i].label);
            for (int j = start; font == g_hint_font && j < draw->VtxBuffer.Size; j++)
                draw->VtxBuffer[j].pos.x += (pos.y + fs * .8f - draw->VtxBuffer[j].pos.y) * .18f;
        };
        label(ImVec2(x + scale, y - fs * .5f + scale), IM_COL32(0, 0, 0, alpha / 3));
        label(ImVec2(x, y - fs * .5f), IM_COL32(245, 246, 232, alpha));
        float bx = x + text[i].x + gap;
        if (g_hint_buttons && prompts[i].icon) {
            draw->AddText(g_hint_buttons, 54 * scale, ImVec2(bx - 5 * scale, y - 27 * scale),
                          IM_COL32(245, 246, 232, alpha), prompts[i].icon);
        } else {
            ImVec2 a(bx, y - radius), b(bx + badges[i], y + radius);
            draw->AddRectFilled(a, b, IM_COL32(245, 246, 232, alpha), keyboard ? 4 * scale : radius);
            draw->AddText(g_font, fs * (footer ? .8f : .65f), ImVec2(a.x + (badges[i] - key[i].x) * .5f, y - key[i].y * .5f),
                          IM_COL32(25, 28, 24, alpha), buttons[i]);
        }
        x += text[i].x + gap + badges[i] + 60 * scale;
    }
}

// Everything menu_render draws, in one place: menu_render_needed (the caller's cue to drain the recorder first) and
// menu_render (which decides again, and drains itself) must agree on it. The pointer's hover box, the console and the
// gyro drag were missing here: their frames went to the command buffer while the recorder thread was still filling it.
extern "C" bool link_health_read(int *cur_q, int *max_q);

static void link_health_draw(ImGuiIO &io, float scale) {
    (void)io;
    if (!g_settings.show_health || framepace_title_ui() || framepace_loading_ui() || framepace_menu_ui() || freecam_active())
        return;
    int cur = 0, max_h = 0;
    if (!link_health_read(&cur, &max_h)) return;
    char buf[48];
    snprintf(buf, sizeof buf, "HP %d / %d", cur, max_h);
    float pad_x = 10.0f * scale, pad_y = 6.0f * scale;
    ImVec2 ts = ImGui::CalcTextSize(buf);
    ImVec2 pos(16.0f * scale, 110.0f * scale);
    ImVec2 p1(pos.x + ts.x + pad_x * 2.0f, pos.y + ts.y + pad_y * 2.0f);
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(pos, p1, IM_COL32(14, 18, 16, 190), 6.0f * scale);
    dl->AddRect(pos, p1, IM_COL32(75, 95, 85, 200), 6.0f * scale);
    float ratio = (float)cur / (float)max_h;
    ImU32 col = ratio > 0.5f ? IM_COL32(130, 225, 120, 255) : ratio > 0.25f ? IM_COL32(235, 200, 75, 255) : IM_COL32(235, 95, 85, 255);
    dl->AddText(ImVec2(pos.x + pad_x, pos.y + pad_y), col, buf);
}

// Fly mode started with its button (developer mode): Link leaves the ground and half the buttons stop, so say what it is
// and which button ends it (#1980).
static void fly_notice_draw(const ImGuiIO &io, float scale) {
    if (!control_fly_notice()) return;
    int kind = glyphs_icons();
    int family = kind == ICONS_XBOX ? 1 : kind == ICONS_PLAYSTATION ? 2 : kind == ICONS_STEAMDECK ? 3 : 0;
    int key = g_bind_key[BIND_FLY] ? g_bind_key[BIND_FLY] : g_bind_key2[BIND_FLY];
    int pad = g_bind_pad[BIND_FLY] >= 0 ? g_bind_pad[BIND_FLY] : g_bind_pad2[BIND_FLY];
    const char *button = key && (kind == ICONS_KEYBOARD || pad < 0) ? bind_key_label(key) : pad >= 0 ? bind_pad_label(pad, family) : NULL;
    char text[320];
    if (button) snprintf(text, sizeof text, tr("Fly mode is on. Press %s to end it."), tr(button));
    else snprintf(text, sizeof text, "%s", tr("Fly mode is on."));
    ImFont *f = ImGui::GetFont();
    float fs = 26 * scale, pad_x = 12 * scale, wrap = io.DisplaySize.x * 0.8f;
    ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, wrap, text);
    ImVec2 a(io.DisplaySize.x * 0.5f - ts.x * 0.5f - pad_x, io.DisplaySize.y - ts.y - 40 * scale);
    ImVec2 b(a.x + ts.x + 2 * pad_x, a.y + ts.y + pad_x);
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(a, b, IM_COL32(0x13, 0x14, 0x17, 200), 6 * scale);
    dl->AddText(f, fs, ImVec2(a.x + pad_x, a.y + pad_x * 0.5f), UI_TEXT, text, NULL, wrap);
}

static void inventory_durability_draw(const ImGuiIO &io) {
    DurabilityLabel labels[DURABILITY_LABELS];
    int count = inventory_durability(labels);
    if (!count) return;
    int drop = quick_drop_hint_state();
    float scale = inventory_durability_quick() ? quick_inventory_layout(io.DisplaySize.x, io.DisplaySize.y, drop >= 6).scale
                            : fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / (720.f + 2 * output_ui_extra_y()));
    ImDrawList *draw = ImGui::GetBackgroundDrawList();
    for (int i = 0; i < count; i++) {
        const DurabilityLabel &d = labels[i];
        char text[32];
        snprintf(text, sizeof text, "%d/%d", (d.current + 99) / 100, d.maximum);
        float size = 15 * scale;
        ImVec2 extent = g_menu_font->CalcTextSizeA(size, FLT_MAX, 0, text);
        ImVec2 pos(roundf(io.DisplaySize.x * .5f + d.x * scale - extent.x * .5f),
                   roundf(io.DisplaySize.y * .5f - d.y * scale));
        int alpha = (int)(255 * d.alpha + .5f);
        ImU32 color = d.current < 20 * d.maximum ? IM_COL32(255, 115, 100, alpha) :
                      d.current <= 50 * d.maximum ? IM_COL32(255, 218, 100, alpha) : IM_COL32(255, 255, 255, alpha);
        draw->AddRectFilled(ImVec2(pos.x - 3 * scale, pos.y), ImVec2(pos.x + extent.x + 3 * scale, pos.y + size),
                            IM_COL32(0, 0, 0, (int)(180 * d.alpha + .5f)), 3 * scale);
        draw->AddText(g_menu_font, size, pos, color, text);
    }
}

static bool menu_draws(bool *pointer_hover = NULL, float *pointer_box = NULL, bool *gyro_show = NULL, GyroScene *gyro = NULL) {
    // Sample even when no overlay is visible, so a held crouch on entry
    // cannot hide the numbers. menu_draws can run twice per present.
    static bool durability_held;
    bool down = input_durability_down();
    if (down && !durability_held && inventory_durability_active() && !menu_input_captured()) {
        inventory_durability_toggle();
    }
    durability_held = down;
    if (int page = g_page_open_request.exchange(-1); page >= 0) {
        extern int g_tab_request_ext;
        set_open(true);
        g_tab_request_ext = page;
    }
    float box[4];
    GyroScene gs;
    bool hover = pc_cursor_hover_box(pointer_box ? pointer_box : box);
    bool gyro_on = pc_gyro_scene_view(gyro ? gyro : &gs);
    if (pointer_hover) *pointer_hover = hover;
    if (gyro_show) *gyro_show = gyro_on;
    return g_open.load() || g_kbd.load() == 1 || g_sizes.load() || console_is_open() || gyro_on || hover ||
           g_settings.perf_overlay != PERF_OFF || g_settings.show_health || control_fly_notice() || inventory_durability_prompt() || act_log_enabled() || quick_inventory_sort_hint() || quick_drop_hint_state() ||
           collect_map_shown() || pins_draw_wanted() || ach_ui_active() || bench_hud_visible() || tilinkbeats_draws() || SDL_GetTicks() < g_notice_until.load() || codemods_left_out(NULL, 0) || textures_notice_due();
}

bool menu_render_needed(void) { return menu_draws(); }

#ifdef SW_METAL
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool kbd = g_kbd.load() == 1;
    bool sizes = g_sizes.load();
    bool con = console_is_open();
    console_collect();
    GyroScene gyro_scene;
    bool gyro_scene_show;
    float pointer_box[4];
    bool pointer_hover;
    if (!menu_draws(&pointer_hover, pointer_box, &gyro_scene_show, &gyro_scene)) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
#ifndef SW_METAL
    // ImGui records into the frame's command buffer from this thread, which is the recorder's until it has caught up.
    // The caller drains when menu_render_needed said so, but the pointer's hover box can appear (and the console and
    // the gyro drag can open) between that call and this one: draining again here is cheap when nothing is queued.
    rec_drain();
#endif
#ifdef SW_METAL
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    int text_pct = g_settings.menu_text_size >= 80 && g_settings.menu_text_size <= 150 ? g_settings.menu_text_size : 100;
    float scale = (float)(th / 1080.0) * (text_pct / 100.0f);
    if (scale < 0.45f) scale = 0.45f;
    g_hint_scale_want = hint_scale_for((float)th);
    g_font_bake_want = font_bake_for(scale);  // (fonts_follow_language makes them again at that size, #1316)

#ifdef SW_METAL
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
    fonts_follow_language();
    io.FontGlobalScale = scale / g_font_bake;  // (the fonts are made at g_font_bake times 1080 p's sizes)
#ifdef SW_METAL
    ImGui_ImplMetal_NewFrame(rp);
#else
    rec_queue_lock();  // (a new font texture is uploaded on the game's queue, which presents may be using: device.c)
    ImGui_ImplVulkan_NewFrame();
    rec_queue_unlock();
#endif
    ImGui::NewFrame();

    if (!open && !kbd && !sizes && !con) inventory_durability_draw(io);
    if(pointer_hover&&!open&&!kbd&&!sizes) {
        float s=fminf(io.DisplaySize.x/1280.f,io.DisplaySize.y/(720.f+2*output_ui_extra_y()));
        ImVec2 a(io.DisplaySize.x*.5f+pointer_box[0]*s,io.DisplaySize.y*.5f-pointer_box[3]*s);
        ImVec2 b(io.DisplaySize.x*.5f+pointer_box[2]*s,io.DisplaySize.y*.5f-pointer_box[1]*s);
        bool pressed=pc_cursor_hover_pressed();
        if(pressed)ImGui::GetForegroundDrawList()->AddRectFilled(a,b,IM_COL32(250,250,220,45),2.f*s);
        ImGui::GetForegroundDrawList()->AddRect(a,b,pressed?IM_COL32(255,235,155,255):IM_COL32(250,250,220,255),2.f*s,0,2.f*s);
    }

    if (g_settings.perf_overlay != PERF_OFF) perf_overlay_draw(io, scale);
    if (!open && !kbd && !sizes && !con) link_health_draw(io, scale), fly_notice_draw(io, scale);
    auto_quality_frame();
    if (!open && !kbd && !sizes && !con && bench_hud_visible()) bench_ui_overlay(io.DisplaySize.x, io.DisplaySize.y, scale);
    ach_ui_toasts(io.DisplaySize.x, io.DisplaySize.y, scale);
    if (!open && !kbd && !sizes && !con) tilinkbeats_ui_draw(io.DisplaySize.x, io.DisplaySize.y);
#ifndef SW_METAL
    rt_start_notice();
#endif
    code_mods_notice();
    textures_notice();
    notice_draw(io, scale);
    if (act_log_enabled()) act_overlay_draw(io, scale);
    if (!open && !kbd && !sizes && !con && (inventory_durability_prompt() || quick_inventory_sort_hint() || quick_drop_hint_state())) quick_inventory_hint_draw(io);
    if (!open && !kbd && !sizes && !con) collect_map_draw(io), pins_draw(io);
    if (!open && !kbd && !sizes && !con) photo_overlay_draw(io, scale);
    gyro_scene_draw(io, gyro_scene, gyro_scene_show && !open && !kbd && !sizes && !con && !input_tilt_active());

    if (open) {
        bool gfx_see_through = g_settings.transparent_gfx_menu && g_tab == 0;
        // dim the game behind the menu unless the player wants a live view behind Video/Colour/HDR
        if (!gfx_see_through)
            ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 110));
        // the window: Savage Wind Configuration's layout (SWMM+'s look, ui_theme.h) - a header with the name and a
        // close X (B / Esc too), the sidebar and the page, a bar of hints at the foot. ("Title screen" -
        // rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user 2026-10-11.)
        float u = scale * 2, m = 18 * scale;
        float h = io.DisplaySize.y - 2 * m, w = fminf(io.DisplaySize.x - 2 * m, h * 1.6f);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        if (gfx_see_through) {
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.09f, 0.11f, 0.54f));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.09f, 0.11f, 0.24f));
        }
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar(2);
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 wp = ImGui::GetWindowPos();
        float head = 42 * u, foot = 28 * u, r = ImGui::GetStyle().WindowRounding;
        ImU32 bar_bg = gfx_see_through ? IM_COL32(0x14, 0x16, 0x1a, 175) : UI_BASE;
        dl->AddRectFilled(wp, ImVec2(wp.x + w, wp.y + head), bar_bg, r, ImDrawFlags_RoundCornersTop);
        dl->AddRectFilled(ImVec2(wp.x, wp.y + h - foot), ImVec2(wp.x + w, wp.y + h), bar_bg, r, ImDrawFlags_RoundCornersBottom);
        {   // header: the wordmark, "Settings", the close X
            float wm_h = 20 * u;
            ui_draw_wordmark(dl, ImVec2(wp.x + 16 * u, wp.y + (head - wm_h) * 0.5f), wm_h, false);
            UiImage wm = ui_wordmark();
            float x = wp.x + 16 * u + (wm.tex ? wm_h * wm.w / wm.h : 120 * u) + 12 * u;
            float fs = ImGui::GetFontSize() * 13 / 14;
            dl->AddText(ImGui::GetFont(), fs, ImVec2(x, wp.y + (head - fs) * 0.5f + u), UI_MUTED, tr("Settings"));
            float bx = 46 * u;
            ImGui::SetCursorScreenPos(ImVec2(wp.x + w - bx, wp.y));
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ImGui::InvisibleButton("##close", ImVec2(bx, head), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible);
            ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            if (hot) dl->AddRectFilled(a, b, IM_COL32(0xC4, 0x2B, 0x1C, 255), r, ImDrawFlags_RoundCornersTopRight);
            ImVec2 xs = ImGui::CalcTextSize(ICON_XMARK);
            dl->AddText(ImVec2((a.x + b.x - xs.x) * 0.5f, (a.y + b.y - xs.y) * 0.5f), UI_TEXT, ICON_XMARK);
            if (close) set_open(false);
        }
        {   // foot: what the buttons do
            float fs = ImGui::GetFontSize() * 12 / 14, y = wp.y + h - foot + (foot - fs) * 0.5f;
            std::string hints = std::string("L / R  ") + tr("Pages") + "      A  " + tr("Choose") + "      B  " + tr("Back");
            dl->AddText(ImGui::GetFont(), fs, ImVec2(wp.x + 14 * u, y), UI_TEXT_DIM, hints.c_str());
        }
        ImGui::SetCursorScreenPos(ImVec2(wp.x, wp.y + head));
        ImGui::BeginChild("##body", ImVec2(w, h - head - foot), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
        bool any_popup = ui_popup_busy(), typing = ui_text_busy();  // (before the
        bool b_used = shell_body(scale, true);                                                                 //  pages run)
        ImGui::EndChild();
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go; nor the B that took the cursor back to the sidebar)
        if (!b_used && !any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        if (gfx_see_through) ImGui::PopStyleColor(2);
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    if (sizes) size_list_draw(io, scale);
    if (con) console_draw(io, scale, g_font_mono ? g_font_mono : g_font);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef SW_METAL
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);  // inside the window image's rendering
#endif
}
